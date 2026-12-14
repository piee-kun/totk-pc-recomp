// Vulkan surface and swapchain, present blit, 60 Hz vsync thread, focus: the window-system-free half of the window
// (the other half: gfx_window_win.c with Win32, gfx_window_sdl.c with SDL, through gfx_wsys.h).
// Swapchain set-up ported from LAS Recomp, runtime/nvn/vulkan/device.c:254-330 (https://github.com/peiikai/LASRecomp @
// da35b83a9611d046a9a681aae668d7085954d37f, MIT, Copyright (c) 2026 Peiikai). Focus and vsync behaviour from
// MacNativeGames, games/totk/runtime/frontend.m:88-97, 175-176, 350-352 (https://github.com/ly05010419/MacNativeGames @
// b75be8cfa704df3701e86130c8ced268e79d6b11, MIT, Copyright (c) 2026 MacNativeGames contributors).
//
// Threads: the window thread (the back end's) owns the window and never runs guest code. The vsync thread signals the
// bound system events. Presents come from any host thread (the back end's present worker) and take g_pl; every queue
// submission takes the recursive queue lock (vk_queue_lock). The swapchain is rebuilt lazily: a resize only marks it
// dirty (gfx_window_mark_dirty), the next present (or gfx_window_resize) rebuilds it.
//
// The in-game menu (ui/menu.h) draws over the game image in the present's command buffer, after the blit. The window's
// size and fullscreen state are the settings TOTK_WINDOW_SIZE and TOTK_FULLSCREEN, which the back end applies at start
// and whenever a cfg_set changes them (window_settings_live -> gfx_window_apply_settings).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "dlssg.h"
#include "vk_dlaa.h"
#include "flight.h"
#include "fs.h"
#include "gfx.h"
#include "gfx_wsys.h"
#include "nvn_api.h"
#include "platform/platform.h"
#include "ui/menu.h"
#include "vk.h"

#define FRAMES 2
#define MAX_IMAGES 16
#define VSYNC_NS 1000000000ull
#define VSYNC_HZ 60

// ---- queue lock
static PlatRMutex g_ql;
void vk_queue_lock(void) { plat_rmutex_lock(&g_ql); }
void vk_queue_unlock(void) { plat_rmutex_unlock(&g_ql); }

// ---- window state shared with the back end
static VkSurfaceKHR g_surface;
static volatile int32_t g_dirty;               // the window was resized; swapchain stale
static volatile int32_t g_restart;             // gfx_window_request_restart: closing the window starts the game again
static volatile int32_t g_focused = 1;
static volatile int32_t g_focus_msgs;
static PlatRMutex g_start_lock;       // gfx_window_start / vsync start
static int g_started;

void gfx_window_mark_dirty(void) { plat_xchg32(&g_dirty, 1); }

// The window gained or lost the focus: the game hears it as nn::oe's focus state and a notification message. The line
// carries the local wall time, the only one in the log: when a GPU hang takes the whole system down, the log ends
// without an error, and this time set against the driver's entry in the Windows event log (nvlddmkm 153, Display 4101)
// tells whether an alt-tab or an overlay came before the hang or followed it.
void gfx_window_focus_changed(int in) {
    plat_xchg32(&g_focused, in);
    oe_set_focus(in);                          // pinned to 1 by TOTK_ASSUME_FOCUS inside
    oe_push_message(OE_MSG_FOCUS_STATE_CHANGED);
    plat_inc32(&g_focus_msgs);
    struct tm t;
    plat_local_time(&t);
    rt_log("gfx: window %s the focus at %04d-%02d-%02d %02d:%02d:%02d local time", in ? "gained" : "lost",
           t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
}

// The window was closed: the process ends with it, as in MNG, once a save Commit still running in the background is
// done. After gfx_window_request_restart the executable then starts again with the same command line and environment
// (plat_restart), and the new process waits until this one is gone (main.c) before it moves the log and opens the
// RomFS and the saves.
void gfx_window_closed(void) {
    int restart = plat_cas32(&g_restart, 0, 0) != 0;
    rt_log("gfx: window closed; %s", restart ? "restarting" : "exiting");
    fs_save_flush();
    vk_pipeline_save();
    playtime_save();
    prof_write();   // plat_exit runs no atexit handlers
    if (restart) {
        plat_setenv("TOTK_REEXEC", NULL);   // the new process counts its own address-space retries (memory.c)
        if (!plat_restart()) rt_log("gfx: the restart could not start the game again");
    }
    // The game's threads still produce frames here, so Streamline cannot be shut down in order as after a --seconds run.
    if (dlssg_runtime_session()) plat_exit_no_unload(0);
    plat_exit(0);
}

void gfx_window_request_restart(void) {
    plat_xchg32(&g_restart, 1);
    gfx_window_request_close();
}

// TOTK_FULLSCREEN=1: borderless window over the monitor. TOTK_WINDOW_SIZE=<w>x<h>: client area of the window (the
// swapchain follows the window; the game image is scaled to it).
int gfx_cfg_fullscreen(void) { return cfg_bool("TOTK_FULLSCREEN"); }

void gfx_cfg_window_size(int *w, int *h) {
    int x = 0, y = 0;
    if (sscanf(cfg_value("TOTK_WINDOW_SIZE"), "%dx%d", &x, &y) != 2 || x < 640 || y < 360 || x > 7680 || y > 4320)
        sscanf(cfg_meta("WINDOW_SIZE")->def, "%dx%d", &x, &y);   // unparsable or out of range: the default
    *w = x;
    *h = y;
}

// The refresh rate of the window's monitor (TOTK_FPS_LIMIT=display), measured by the back end's window thread when the
// window opens, lands on another monitor or the display mode changes; readers take the stored value.
static volatile int32_t g_rate_mhz;   // millihertz, 0 unknown

void gfx_window_set_refresh(double hz) {
    int32_t mhz = (int32_t)(hz * 1000 + 0.5);
    if (plat_xchg32(&g_rate_mhz, mhz) != mhz) rt_log("gfx: monitor refresh rate %.3f Hz", hz);
}

double gfx_window_refresh_hz(void) { return plat_cas32(&g_rate_mhz, 0, 0) / 1000.0; }

// ---- swapchain and present state (g_pl)
static PlatRMutex g_pl;
static VkSwapchainKHR g_sc;
static VkFormat g_sc_fmt;
static int g_sc_hdr;                        // HDR10 (TOTK_HDR, vk_hdr.c): PQ code values in Rec. 2020
static VkExtent2D g_sc_ext;
static int g_scaler;                        // the last present: 0 the game image 1:1, 1 scaled by the blit, 2 by FSR
static uint32_t g_sc_n;
static VkImage g_sc_img[MAX_IMAGES];
static VkImageView g_sc_view[MAX_IMAGES];   // colour attachment views for the menu overlay
static VkSemaphore g_render_done[MAX_IMAGES];
static VkCommandPool g_pool;
static VkCommandBuffer g_cb[FRAMES];
static VkFence g_fence[FRAMES];
static VkSemaphore g_acquire[FRAMES];
static unsigned g_frame;
static int g_capture;
static VkBuffer g_cap_buf;
static VmaAllocation g_cap_alloc;
static uint8_t *g_cap_ptr;
static VkDeviceSize g_cap_size;
static int g_cap_w, g_cap_h, g_cap_valid;
static uint64_t g_flip_frame;
static void *g_flip_token;
static int g_flip_on;            // vk_present_blit submitted the blit of swapchain image g_flip_idx; vk_present_flip presents it
static uint32_t g_flip_idx;

// ---- TOTK_FLIGHT thumbnails (flight.c; g_pl): each present also blits the swapchain image down into slot frame % g_th_n
// of a host-visible ring. A slot's tag names the frame it holds complete; recording a new frame clears the tag first,
// and the tag is set once the fence of that present has signalled.
#define TH_BYTES ((VkDeviceSize)FLIGHT_THUMB_W * FLIGHT_THUMB_H * 4)
static int g_th_n, g_th_failed;
static uint64_t g_th_frame;                // frame of the next vk_present_image call (vk_thumbs_frame)
static uint64_t *g_th_tag;                 // per ring slot
static uint64_t g_th_pending[FRAMES];      // per fence slot: the frame whose thumbnail its submission writes
static VkImage g_th_img;
static VmaAllocation g_th_img_alloc;
static VkFormat g_th_fmt;
static VkBuffer g_th_buf;
static VmaAllocation g_th_alloc;
static uint8_t *g_th_ptr;

// ---- vsync
static PlatMutex g_vs_lock = PLAT_MUTEX_INIT;
static uint64_t g_vs_ev[16];
static int g_vs_nev;
static volatile int32_t *g_vs_ctr[4];
static int g_vs_nctr;
static volatile int64_t g_ticks;
static volatile int64_t g_vs_start_ns;
static int g_vs_started;

static void vsync_main(void *arg) {
    (void)arg;
    plat_thread_priority(PLAT_PRIO_HIGHEST);
    uint64_t n = 0;
    for (;;) {
        uint64_t start = (uint64_t)g_vs_start_ns;
        uint64_t due = start + (n + 1) * VSYNC_NS / VSYNC_HZ;
        uint64_t now = kern_now_ns();
        if (now > due + 100000000ull) {                  // the process stalled: restart the schedule, no catch-up burst
            g_vs_start_ns = (int64_t)(now - (n + 1) * VSYNC_NS / VSYNC_HZ);
        } else if (due > now) {
            plat_wait_ns(due - now);
        }
        n++;
        plat_xchg64(&g_ticks, (int64_t)n);
        uint64_t ev[16];
        volatile int32_t *ctr[4];
        int ne, nc;
        plat_mutex_lock_shared(&g_vs_lock);
        ne = g_vs_nev;
        nc = g_vs_nctr;
        memcpy(ev, g_vs_ev, sizeof ev);
        memcpy(ctr, g_vs_ctr, sizeof ctr);
        plat_mutex_unlock_shared(&g_vs_lock);
        for (int i = 0; i < nc; i++) plat_inc32(ctr[i]);
        for (int i = 0; i < ne; i++) kern_signal_system_event(ev[i]);
    }
    return;
}

static void vsync_ensure(void) {
    plat_rmutex_lock(&g_start_lock);
    if (!g_vs_started) {
        g_vs_started = 1;
        g_vs_start_ns = (int64_t)kern_now_ns();
        if (!plat_thread_spawn(vsync_main, NULL, "vsync", 0)) rt_fatal("gfx: cannot start the vsync thread");
    }
    plat_rmutex_unlock(&g_start_lock);
}

void gfx_vsync_bind(uint64_t system_event) {
    plat_mutex_lock(&g_vs_lock);
    int have = 0;
    for (int i = 0; i < g_vs_nev; i++) have |= g_vs_ev[i] == system_event;
    if (!have) {
        if (g_vs_nev == 16) rt_fatal("gfx: more than 16 vsync events");
        g_vs_ev[g_vs_nev++] = system_event;
    }
    plat_mutex_unlock(&g_vs_lock);
    vsync_ensure();
}

void gfx_vsync_bind_counter(volatile int32_t *counter) {
    plat_mutex_lock(&g_vs_lock);
    if (g_vs_nctr == 4) rt_fatal("gfx: more than 4 vsync counters");
    g_vs_ctr[g_vs_nctr++] = counter;
    plat_mutex_unlock(&g_vs_lock);
    vsync_ensure();
}

uint64_t gfx_vsync_ticks(void) { return (uint64_t)plat_cas64(&g_ticks, 0, 0); }
uint64_t gfx_vsync_time_ns(uint64_t tick) { return (uint64_t)g_vs_start_ns + tick * VSYNC_NS / VSYNC_HZ; }

// ---- focus
int gfx_window_focused(void) { return g_focused; }
unsigned gfx_window_focus_messages(void) { return (unsigned)g_focus_msgs; }

// Present path (g_pl held): a settings change (cfg_version) reaches the window thread, which applies a changed size or
// fullscreen; a changed TOTK_VK_PRESENT rebuilds the swapchain at this present.
static void reflex_apply_locked(void);

static void window_settings_live(void) {
    static unsigned seen;
    static int started;
    static char present[16];   // the TOTK_VK_PRESENT the swapchain was made with
    unsigned v = cfg_version();
    if (started && v == seen) return;
    seen = v;
    res_fov_live();
    const char *e = cfg_value("TOTK_VK_PRESENT");
    if (!started || strncmp(e, present, sizeof present - 1)) {
        snprintf(present, sizeof present, "%s", e);
        if (started) plat_xchg32(&g_dirty, 1);
    }
    if (started) gfx_window_apply_settings();
    reflex_apply_locked();
    started = 1;
}

// ---- swapchain
static const char *g_present_got = "";   // the TOTK_VK_PRESENT value of the mode the swapchain got; "" before one

// ---- NVIDIA Reflex Low Latency (VK_NV_low_latency2)
static PFN_vkSetLatencySleepModeNV g_reflex_set_mode;
static PFN_vkLatencySleepNV g_reflex_sleep;
static PFN_vkSetLatencyMarkerNV g_reflex_marker;
// Serialize host use of a swapchain handle independently of render recording and queue submission.
static PlatRMutex g_swapchain_calls;
static PlatMutex g_reflex_wait = PLAT_MUTEX_INIT;
static VkSemaphore g_reflex_sem;
static uint64_t g_reflex_val;
static uint64_t g_reflex_present_id = 1;
static int g_reflex_mode = -1;   // 0=off, 1=on, 2=boost
static uint32_t g_reflex_min_us = 1;

static void reflex_apply_impl(void) {
    if (dlssg_runtime_session()) {
        if (!dlssg_reflex_preference(cfg_value("TOTK_REFLEX")))
            rt_fatal("DLSS-G: Streamline Reflex configuration failed");
        return;
    }
    VkCtx *c = vk_ctx();
    if (!c || !c->has_nv_reflex || !g_sc) return;
    if (!g_reflex_set_mode) {
        g_reflex_set_mode = (PFN_vkSetLatencySleepModeNV)vkGetDeviceProcAddr(c->device, "vkSetLatencySleepModeNV");
        g_reflex_sleep = (PFN_vkLatencySleepNV)vkGetDeviceProcAddr(c->device, "vkLatencySleepNV");
        g_reflex_marker = (PFN_vkSetLatencyMarkerNV)vkGetDeviceProcAddr(c->device, "vkSetLatencyMarkerNV");
    }
    if (!g_reflex_set_mode) return;
    if (!g_reflex_sem) {
        VkSemaphoreTypeCreateInfo st = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                        .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE, .initialValue = 0};
        VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &st};
        vkCreateSemaphore(c->device, &si, NULL, &g_reflex_sem);
        g_reflex_val = 0;
    }
    const char *m = cfg_value("TOTK_REFLEX");
    int mode = dlssg_tag_diagnostics() ? 0 : !strcmp(m, "boost") ? 2 : !strcmp(m, "on") ? 1 : 0;
    double hz = frame_step_limit_hz();
    uint32_t min_us = hz > 0 ? (uint32_t)(1000000.0 / hz + 0.5) : 0;
    if (mode == g_reflex_mode && min_us == g_reflex_min_us) return;
    g_reflex_mode = mode;
    g_reflex_min_us = min_us;
    VkLatencySleepModeInfoNV mi = {.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV, .lowLatencyMode = mode > 0 ? VK_TRUE : VK_FALSE,
                           .lowLatencyBoost = mode == 2 ? VK_TRUE : VK_FALSE, .minimumIntervalUs = min_us};
    VkResult r = g_reflex_set_mode(c->device, g_sc, &mi);
    vk_upscaler_log("REFLEX: NVIDIA Reflex Low Latency -> %s (minInterval=%u us, VK_NV_low_latency2=%s)",
                    mode == 2 ? "ON + BOOST" : mode == 1 ? "ON" : "OFF", min_us, r == VK_SUCCESS ? "OK" : "ERR");
}

static void reflex_apply_locked(void) {
    plat_rmutex_lock(&g_swapchain_calls);
    reflex_apply_impl();
    plat_rmutex_unlock(&g_swapchain_calls);
}

void vk_reflex_marker(int marker) {
    plat_rmutex_lock(&g_swapchain_calls);
    VkCtx *c = vk_ctx();
    if (c && c->has_nv_reflex && g_reflex_marker && g_reflex_mode > 0 && g_sc) {
        uint64_t pid = __atomic_load_n(&g_reflex_present_id, __ATOMIC_RELAXED);
        VkSetLatencyMarkerInfoNV mi = {.sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV,
                                       .presentID = pid, .marker = marker};
        g_reflex_marker(c->device, g_sc, &mi);
    }
    plat_rmutex_unlock(&g_swapchain_calls);
}

void vk_reflex_sleep(void) {
    // Keep the semaphore and device alive across the wait without holding the swapchain lock.
    plat_mutex_lock(&g_reflex_wait);
    plat_rmutex_lock(&g_swapchain_calls);
    VkCtx *c = vk_ctx();
    VkDevice device = VK_NULL_HANDLE;
    VkSemaphore semaphore = VK_NULL_HANDLE;
    uint64_t value = 0;
    if (c && c->has_nv_reflex && g_reflex_sleep && g_reflex_sem && g_reflex_mode > 0 && g_sc) {
        value = ++g_reflex_val;
        VkLatencySleepInfoNV si = {.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV,
                                   .signalSemaphore = g_reflex_sem, .value = value};
        if (g_reflex_sleep(c->device, g_sc, &si) == VK_SUCCESS) {
            device = c->device;
            semaphore = g_reflex_sem;
        }
    }
    plat_rmutex_unlock(&g_swapchain_calls);
    if (semaphore) {
        VkSemaphoreWaitInfo wi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                                  .pSemaphores = &semaphore, .pValues = &value};
        vkWaitSemaphores(device, &wi, 50000000ull);
    }
    plat_mutex_unlock(&g_reflex_wait);
}

static VkResult acquire_swapchain_image(VkDevice device, VkSemaphore semaphore, uint32_t *index) {
    plat_rmutex_lock(&g_swapchain_calls);
    VkResult r = dlssg_present_dispatch()->acquire_next_image(device, g_sc, 1000000000ull,
                                                             semaphore, VK_NULL_HANDLE, index);
    plat_rmutex_unlock(&g_swapchain_calls);
    return r;
}

static VkPresentModeKHR pick_present_mode(VkPhysicalDevice pd) {
    const char *e = cfg_value("TOTK_VK_PRESENT");
    VkPresentModeKHR want = !strcmp(e, "mailbox") ? VK_PRESENT_MODE_MAILBOX_KHR
                          : !strcmp(e, "immediate") ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    uint32_t n = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(pd, g_surface, &n, NULL);
    VkPresentModeKHR m[16];
    if (n > 16) n = 16;
    vkGetPhysicalDeviceSurfacePresentModesKHR(pd, g_surface, &n, m);
    VkPresentModeKHR got = VK_PRESENT_MODE_FIFO_KHR;
    for (uint32_t i = 0; i < n; i++) if (m[i] == want) got = want;
    const char *name = got == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" : got == VK_PRESENT_MODE_IMMEDIATE_KHR ? "immediate" : "fifo";
    __atomic_store_n(&g_present_got, name, __ATOMIC_RELEASE);
    static int logged = -1;   // the mode last logged: a change from the menu shows in the log
    if ((int)got != logged) {
        logged = (int)got;
        rt_log("gfx: present mode %s (TOTK_VK_PRESENT=%s)", name, e);
    }
    return got;
}

const char *gfx_window_present_mode(void) { return __atomic_load_n(&g_present_got, __ATOMIC_ACQUIRE); }

typedef struct {
    VkTemporalFrame frame;  // frame_id is the verified token index. Streamline owns and recycles the token object.
    uint64_t gpu_value;
    DlssgCompletion completion;
} InputRetirement;

#define INPUT_RETIRE_CAP 16
// Guarded by g_pl, which also protects the swapchain and the borrowed completion semaphore.
static InputRetirement input_retire[INPUT_RETIRE_CAP];
static unsigned input_head, input_count;
static unsigned input_drains;

static int new_input_completion(DlssgCompletion before, DlssgCompletion after) {
    // A semaphore replacement during a single present cannot establish a baseline.
    return after.semaphore && (!before.semaphore || before.semaphore == after.semaphore) &&
           after.value > before.value;
}

static VkResult input_ready(const InputRetirement *pending, int wait) {
    VkCtx *c = vk_ctx();
    const VkSemaphore semaphores[] = {c->timeline, pending->completion.semaphore};
    const uint64_t values[] = {pending->gpu_value, pending->completion.value};
    const VkSemaphoreWaitInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                                      .semaphoreCount = 2, .pSemaphores = semaphores, .pValues = values};
    return vkWaitSemaphores(c->device, &info, wait ? 5000000000ull : 0);
}

// A frame presented while interpolation was suspended has no milestone (value 0). Streamline signals its timeline in
// present order, so the next milestone on the same timeline also covers that frame. A replaced timeline proves nothing.
static int adopt_completion(DlssgCompletion *pending, DlssgCompletion later) {
    if (pending->value || !later.value || (pending->semaphore && pending->semaphore != later.semaphore)) return 0;
    *pending = later;
    return 1;
}

static void drain_device_inputs(void) {
    vk_queue_lock();
    plat_rmutex_lock(&g_swapchain_calls);
    const VkResult result = dlssg_present_dispatch()->device_wait_idle(vk_ctx()->device);
    plat_rmutex_unlock(&g_swapchain_calls);
    vk_queue_unlock();
    if (result != VK_SUCCESS)
        rt_fatal("DLSS-G: could not drain %u retained inputs (%d)", input_count, (int)result);
    if (++input_drains <= 4 || input_drains % 120 == 0)
        rt_log("DLSS-G retirement: device drained %u inputs, the oldest without a milestone (batch %u)",
               input_count, input_drains);
    while (input_count) {
        vk_dlaa_release_temporal(&input_retire[input_head].frame);
        input_head = (input_head + 1) % INPUT_RETIRE_CAP;
        input_count--;
    }
}

static void collect_inputs(int drain) {
    while (input_count) {
        InputRetirement *pending = &input_retire[input_head];
        const int wait = drain || input_count == INPUT_RETIRE_CAP;
        if (!pending->completion.value) {
            // Streamline suspends interpolation for the next present after a drain, so drain only without an alternative.
            if (wait) drain_device_inputs();
            return;
        }
        const VkResult result = input_ready(pending, wait);
        if (result == VK_TIMEOUT && !wait) return;
        if (result != VK_SUCCESS)
            rt_fatal("DLSS-G: input retirement failed for frame %llu (%d)",
                     (unsigned long long)pending->frame.frame_id, (int)result);
        if (pending->frame.diagnostic_id)
            rt_log("DLSS-G retirement: frame %llu reached app %llu and Streamline %llu",
                   (unsigned long long)pending->frame.frame_id, (unsigned long long)pending->gpu_value,
                   (unsigned long long)pending->completion.value);
        vk_dlaa_release_temporal(&pending->frame);
        input_head = (input_head + 1) % INPUT_RETIRE_CAP;
        input_count--;
    }
}

static void retain_inputs(VkTemporalFrame *frame, uint64_t gpu_value, DlssgCompletion completion) {
    for (unsigned i = 0; i < input_count; ++i)
        adopt_completion(&input_retire[(input_head + i) % INPUT_RETIRE_CAP].completion, completion);
    const unsigned tail = (input_head + input_count) % INPUT_RETIRE_CAP;
    input_retire[tail] = (InputRetirement){*frame, gpu_value, completion};
    input_count++;
    *frame = (VkTemporalFrame){0};
}

void vk_present_drain_inputs(void) {
    plat_rmutex_lock(&g_pl);
    collect_inputs(1);
    plat_rmutex_unlock(&g_pl);
}

int vk_present_retirement_selftest(void) {
    const VkSemaphore a = (VkSemaphore)(uintptr_t)1, b = (VkSemaphore)(uintptr_t)2;
    DlssgCompletion unseen = {0}, waiting = {a, 0}, replaced = {a, 0}, known = {a, 3};
    const int adopted = adopt_completion(&unseen, (DlssgCompletion){a, 4}) && unseen.semaphore == a && unseen.value == 4 &&
                        adopt_completion(&waiting, (DlssgCompletion){a, 4}) && waiting.value == 4 &&
                        !adopt_completion(&replaced, (DlssgCompletion){b, 4}) && !replaced.value &&
                        !adopt_completion(&replaced, (DlssgCompletion){a, 0}) &&
                        !adopt_completion(&known, (DlssgCompletion){a, 4}) && known.value == 3;
    return adopted && new_input_completion((DlssgCompletion){0}, (DlssgCompletion){a, 3}) &&
           new_input_completion((DlssgCompletion){a, 3}, (DlssgCompletion){a, 4}) &&
           !new_input_completion((DlssgCompletion){a, 3}, (DlssgCompletion){a, 3}) &&
           !new_input_completion((DlssgCompletion){a, 3}, (DlssgCompletion){a, 2}) &&
           !new_input_completion((DlssgCompletion){a, 3}, (DlssgCompletion){b, 4}) &&
           !new_input_completion((DlssgCompletion){a, 3}, (DlssgCompletion){0});
}

int vk_present_retirement_probe(void) {
    VkCtx *c = vk_ctx();
    VkSemaphoreTypeCreateInfo type = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO,
                                      .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
    const VkSemaphoreCreateInfo info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
    VkSemaphore sdk;
    if (vkCreateSemaphore(c->device, &info, NULL, &sdk) != VK_SUCCESS) return 0;
    VkTemporalFrame first = {.frame_id = 1}, second = {.frame_id = 2};
    retain_inputs(&first, 1, (DlssgCompletion){sdk, 1});
    retain_inputs(&second, 2, (DlssgCompletion){sdk, 2});
    collect_inputs(0);
    int ok = !first.frame_id && !second.frame_id && input_count == 2;
    VkSemaphoreSignalInfo signal = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO,
                                    .semaphore = sdk, .value = 2};
    if (vkSignalSemaphore(c->device, &signal) == VK_SUCCESS) {
        collect_inputs(0);
        ok = ok && input_count == 1 && input_retire[input_head].frame.frame_id == 2;
        signal.semaphore = c->timeline;
        if (vkSignalSemaphore(c->device, &signal) == VK_SUCCESS) {
            vk_present_drain_inputs();
            ok = ok && !input_count;
        } else ok = 0;
    } else ok = 0;
    // These entries have no resources and no submitted work. Discard them if a host signal failed.
    if (!ok) {
        memset(input_retire, 0, sizeof input_retire);
        input_head = input_count = 0;
    }
    vkDestroySemaphore(c->device, sdk, NULL);
    return ok;
}

static int create_swapchain(void);
static int lifecycle_destroy_swapchain(void);
static int lifecycle_drain(void) { collect_inputs(1); return 1; }
static int lifecycle_no_create(void) { return 1; }
static int lifecycle_create(void) {
    int width = 0, height = 0;
    wsys_client_size(&width, &height);
    return wsys_minimized() || width <= 0 || height <= 0 ? 1 : create_swapchain();
}
static const DlssgHostLifecycle host_lifecycle = {lifecycle_drain, lifecycle_destroy_swapchain, lifecycle_create};
static const DlssgHostLifecycle shutdown_lifecycle = {lifecycle_drain, lifecycle_destroy_swapchain, lifecycle_no_create};

// Says why interpolation pauses, once per pause.
static void log_pause(const VkTemporalFrame *f, int loaded_gameplay) {
    static unsigned logged;
    if (logged >= 200) return;
    logged++;
    char shader[64] = "";
    const char *why = menu_is_open() ? "settings menu open" : !loaded_gameplay ? "no loaded gameplay" :
                      !f || !f->depth.image ? "no scene this frame" : !f->pre_hud.image ? "no picture before the HUD" :
                      f->pre_hud_reject_shader ? shader : !f->final_copy_seen ? "final copy not seen" :
                      !f->pre_hud_eligible ? "other write to the picture before the HUD" :
                      !f->hudless_eligible ? "no final picture without the HUD" : "camera or tags";
    if (f && f->pre_hud_reject_shader)
        snprintf(shader, sizeof shader, "unknown draw over the scene, shader %016llx", (unsigned long long)f->pre_hud_reject_shader);
    rt_log("DLSS-G pause %u at frame %llu: %s", logged, (unsigned long long)g_flip_frame, why);
}

// Queues the present of a blit vk_present_blit left waiting (g_pl held). A swapchain rebuild and the next blit flush it
// first; the device release drops it.
static void flip_locked(VkTemporalFrame *frame, uint64_t gpu_value) {
    if (!g_flip_on) return;
    g_flip_on = 0;
    if (!g_sc) return;
    void *token = g_flip_token;
    g_flip_token = NULL;
    int tags_sent = 0;
    const int loaded_gameplay = frame_step_world_us() >= 0;
    if (frame && frame->frame_id == g_flip_frame && frame->depth.image && token &&
        (!dlssg_runtime_session() || (loaded_gameplay && !menu_is_open()))) {
        const VkTemporalImage *d = &frame->depth, *m = &frame->motion;
        const DlssgTagFrame input = {
            .frame_id = frame->frame_id, .width = frame->width, .height = frame->height,
            .depth = {d->image, d->view, d->format, d->layout, d->usage},
            .motion = {m->image, m->view, m->format, m->layout, m->usage},
            .hudless = {frame->hudless_eligible ? frame->hudless.image : VK_NULL_HANDLE,
                        frame->hudless.view, frame->hudless.format,
                        frame->hudless.layout, frame->hudless.usage},
            .hudless_width = frame->hudless_width, .hudless_height = frame->hudless_height,
            .diagnostic_id = frame->diagnostic_id, .camera_rows = frame->camera_rows,
            .jitter = {frame->jitter[0], frame->jitter[1]},
            .motion_scale = {frame->motion_scale[0], frame->motion_scale[1]},
            .depth_range = {frame->depth_range[0], frame->depth_range[1]},
            .depth_minus_w = frame->depth_minus_w, .reset = frame->reset,
            .loaded_gameplay = loaded_gameplay};
        tags_sent = dlssg_tag_present(&input, token);
    }
    if (tags_sent != 1 && dlssg_generation_active()) log_pause(frame, loaded_gameplay);
    if (dlssg_sync_ratio(&host_lifecycle, tags_sent == 1) != 1) {
        if (dlssg_sync_feature(&host_lifecycle, 1) != 1)
            rt_fatal("DLSS-G: could not recover from a mode change failure");
        // Recovery replaced the swapchain. Its old acquired index and semaphore belong to the discarded frame.
        dlssg_reset_history();
        return;
    }
    const int external_use = tags_sent != 0 && dlssg_generation_active();
    DlssgCompletion previous = {0};
    if (external_use && !dlssg_query_completion(&previous))
        rt_fatal("DLSS-G: could not establish input completion baseline for frame %llu",
                 (unsigned long long)g_flip_frame);
    dlssg_present_marker(token, 0);
    vk_reflex_marker(4);   //VK_LATENCY_MARKER_PRESENT_START_NV
    const uint64_t id = token ? g_flip_frame : __atomic_load_n(&g_reflex_present_id, __ATOMIC_RELAXED);
    const VkPresentIdKHR present_id = {.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR,
                                       .swapchainCount = 1, .pPresentIds = &id};
    VkPresentInfoKHR pi = {.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
                           .pNext = vk_ctx()->has_nv_reflex && (!dlssg_tag_diagnostics() || token) ? &present_id : NULL,
                           .waitSemaphoreCount = 1,
                           .pWaitSemaphores = &g_render_done[g_flip_idx], .swapchainCount = 1, .pSwapchains = &g_sc,
                           .pImageIndices = &g_flip_idx};
    vk_queue_lock();
    plat_rmutex_lock(&g_swapchain_calls);
    VkResult r = dlssg_present_dispatch()->queue_present(vk_ctx()->gfx_queue, &pi);
    plat_rmutex_unlock(&g_swapchain_calls);
    vk_queue_unlock();
    vk_reflex_marker(5);   //VK_LATENCY_MARKER_PRESENT_END_NV
    dlssg_present_marker(token, 1);
    if (dlssg_runtime_session() && dlssg_uses_proxy_swapchain() && vk_validation_errors_total())
        rt_fatal("DLSS-G: proxy presentation stopped after a Vulkan validation error");
    DlssgCompletion completion = {0};
    const int state_ok = dlssg_note_present(token, (int)r, &completion);
    if (external_use) {
        if (!state_ok)
            rt_fatal("DLSS-G: frame %llu present result %d did not provide a new input completion",
                     (unsigned long long)g_flip_frame, (int)r);
        if (new_input_completion(previous, completion)) {
            retain_inputs(frame, gpu_value, completion);
        } else {
            // Keep the timeline seen before this present, so only a later milestone on it can release the frame.
            retain_inputs(frame, gpu_value, (DlssgCompletion){previous.semaphore, 0});
        }
    }
    static unsigned logged_lifecycle;
    if (token && logged_lifecycle < 12 && frame_step_world_us() >= 0) {
        logged_lifecycle++;
        rt_log("DLSS-G lifecycle: frame %llu render-submit and present markers issued with the same token, present result %d",
               (unsigned long long)g_flip_frame, (int)r);
    }
    __atomic_add_fetch(&g_reflex_present_id, 1, __ATOMIC_RELAXED);
    vk_device_fault_report(r);
    if (r != VK_SUCCESS) dlssg_reset_history();
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) plat_xchg32(&g_dirty, 1);
}

static void free_capture(void) {
    VkCtx *c = vk_ctx();
    if (g_cap_buf && c) vmaDestroyBuffer(c->vma, g_cap_buf, g_cap_alloc);
    g_cap_buf = VK_NULL_HANDLE;
    g_cap_ptr = NULL;
    g_cap_size = 0;
    g_cap_valid = 0;
}

static int lifecycle_destroy_swapchain(void) {
    VkCtx *c = vk_ctx();
    vk_queue_lock();
    plat_rmutex_lock(&g_swapchain_calls);
    const VkResult result = dlssg_present_dispatch()->device_wait_idle(c->device);
    if (result == VK_SUCCESS) {
        if (dlssg_runtime_session() && dlssg_uses_proxy_swapchain()) {
            DlssgCompletion completed = {0};
            if (!dlssg_query_completion(&completed))
                rt_log("DLSS-G: final presentation statistics were unavailable after the GPU drain");
        }
        g_flip_token = NULL;
        g_flip_on = 0;
        for (uint32_t i = 0; i < g_sc_n; ++i) {
            if (g_sc_view[i]) vkDestroyImageView(c->device, g_sc_view[i], NULL);
            if (g_render_done[i]) vkDestroySemaphore(c->device, g_render_done[i], NULL);
            g_sc_view[i] = VK_NULL_HANDLE;
            g_render_done[i] = VK_NULL_HANDLE;
        }
        if (g_sc) dlssg_present_dispatch()->destroy_swapchain(c->device, g_sc, NULL);
        g_sc = VK_NULL_HANDLE;
        g_sc_n = 0;
        dlssg_reset_history();
    }
    plat_rmutex_unlock(&g_swapchain_calls);
    vk_queue_unlock();
    return result == VK_SUCCESS;
}

// Returns 1 with a usable swapchain, 0 when the window has no area (minimised). Called with g_pl held.
static int build_swapchain(void) {
    flip_locked(NULL, 0);   // the acquired image goes out before its swapchain is replaced
    collect_inputs(1);      // the borrowed SDK semaphore must outlive every pending snapshot
    if (dlssg_generation_active() && dlssg_sync_ratio(&host_lifecycle, 0) != 1) return 0;
    dlssg_reset_history();
    VkCtx *c = vk_ctx();
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(c->phys, g_surface, &caps) != VK_SUCCESS) return 0;
    int cw = 0, ch = 0;
    wsys_client_size(&cw, &ch);
    VkExtent2D ext = caps.currentExtent.width != UINT32_MAX ? caps.currentExtent
                                                            : (VkExtent2D){(uint32_t)cw, (uint32_t)ch};
    if (!ext.width || !ext.height) return 0;
    uint32_t nf = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(c->phys, g_surface, &nf, NULL);
    VkSurfaceFormatKHR fmts[64];
    if (nf > 64) nf = 64;
    vkGetPhysicalDeviceSurfaceFormatsKHR(c->phys, g_surface, &nf, fmts);
    if (!nf) return 0;
    // UNORM: the blit writes the bytes the game wrote (no sRGB encode). TOTK_HDR: HDR10 when the surface offers it.
    VkSurfaceFormatKHR sf = fmts[0];
    int hdr = vk_hdr_surface_format(fmts, nf, &sf), found = hdr;
    for (uint32_t i = 0; i < nf && !found; i++)
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; found = 1; }
    for (uint32_t i = 0; i < nf && !found; i++)
        if (fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { sf = fmts[i]; found = 1; }
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > 8) count = 8;

    vk_queue_lock();
    plat_rmutex_lock(&g_swapchain_calls);
    const DlssgPresentDispatch *dispatch = dlssg_present_dispatch();
    VkResult r = dispatch->device_wait_idle(c->device);
    if (r != VK_SUCCESS) {
        rt_log("gfx: swapchain drain failed (%d)", (int)r);
        plat_rmutex_unlock(&g_swapchain_calls);
        vk_queue_unlock();
        return 0;
    }
    VkSwapchainKHR old = g_sc;
    VkSwapchainCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = g_surface, .minImageCount = count,
        .imageFormat = sf.format, .imageColorSpace = sf.colorSpace, .imageExtent = ext, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,   // every surface supports it (the menu overlay draws into it)
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = pick_present_mode(c->phys), .clipped = VK_TRUE,
        .oldSwapchain = old};
    VkSwapchainKHR next = VK_NULL_HANDLE;
    r = dispatch->create_swapchain(c->device, &ci, NULL, &next);
    // Vulkan retires oldSwapchain even if replacement creation fails.
    for (uint32_t i = 0; i < g_sc_n; i++) {
        vkDestroySemaphore(c->device, g_render_done[i], NULL);
        if (g_sc_view[i]) vkDestroyImageView(c->device, g_sc_view[i], NULL);
        g_sc_view[i] = VK_NULL_HANDLE;
    }
    if (old) dispatch->destroy_swapchain(c->device, old, NULL);
    g_sc_n = 0;
    g_sc = r == VK_SUCCESS ? next : VK_NULL_HANDLE;
    if (r != VK_SUCCESS) {
        rt_log("gfx: vkCreateSwapchainKHR failed (%d)", (int)r);
        plat_rmutex_unlock(&g_swapchain_calls);
        vk_queue_unlock();
        return 0;
    }
    g_sc_fmt = sf.format;
    g_sc_hdr = hdr;
    vk_hdr_set_active(hdr);
    if (hdr) vk_hdr_metadata(g_sc, 1);
    g_sc_ext = ext;
    r = dispatch->get_swapchain_images(c->device, g_sc, &g_sc_n, NULL);
    if (r == VK_SUCCESS && g_sc_n && g_sc_n <= MAX_IMAGES)
        r = dispatch->get_swapchain_images(c->device, g_sc, &g_sc_n, g_sc_img);
    else if (r == VK_SUCCESS)
        r = VK_ERROR_INITIALIZATION_FAILED;
    if (r != VK_SUCCESS) {
        rt_log("gfx: vkGetSwapchainImagesKHR failed (%d)", (int)r);
        dispatch->destroy_swapchain(c->device, g_sc, NULL);
        g_sc = VK_NULL_HANDLE;
        g_sc_n = 0;
        plat_rmutex_unlock(&g_swapchain_calls);
        vk_queue_unlock();
        return 0;
    }
    VkSemaphoreCreateInfo semi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < g_sc_n; i++) {
        vkCreateSemaphore(c->device, &semi, NULL, &g_render_done[i]);
        VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = g_sc_img[i],
                                    .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = sf.format,
                                    .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        if (vkCreateImageView(c->device, &vi, NULL, &g_sc_view[i]) != VK_SUCCESS) g_sc_view[i] = VK_NULL_HANDLE;
    }
    free_capture();
    g_reflex_mode = -1;
    reflex_apply_locked();
    plat_rmutex_unlock(&g_swapchain_calls);
    vk_queue_unlock();
    return 1;
}

// Returns 1 with a usable swapchain, 0 when the window has no area (minimised). Called with g_pl held. The stale mark
// goes before the surface is read: a resize during the build keeps it. The switch to fullscreen at start lands there
// on the window thread, and the driver does not report the swapchain as out of date.
static int create_swapchain(void) {
    plat_xchg32(&g_dirty, 0);
    if (build_swapchain()) return 1;
    plat_xchg32(&g_dirty, 1);
    return 0;
}

static void sync_barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 s0,
                         VkAccessFlags2 a0, VkPipelineStageFlags2 s1, VkAccessFlags2 a1) {
    VkImageMemoryBarrier2 b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = s0, .srcAccessMask = a0,
                               .dstStageMask = s1, .dstAccessMask = a1, .oldLayout = from, .newLayout = to,
                               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                               .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vkCmdPipelineBarrier2(cb, &d);
}

static int ensure_capture_buffer(void) {
    VkCtx *c = vk_ctx();
    VkDeviceSize need = (VkDeviceSize)g_sc_ext.width * g_sc_ext.height * 4;
    if (g_cap_buf && g_cap_size == need) return 1;
    free_capture();
    VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = need, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                  .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
    VmaAllocationInfo info;
    if (vmaCreateBuffer(c->vma, &bi, &ai, &g_cap_buf, &g_cap_alloc, &info) != VK_SUCCESS) { g_cap_buf = VK_NULL_HANDLE; return 0; }
    g_cap_ptr = info.pMappedData;
    g_cap_size = need;
    return g_cap_ptr != NULL;
}

void vk_thumbs_enable(int n) {
    plat_rmutex_lock(&g_pl);
    if (!g_th_n && n > 0 && (g_th_tag = calloc((size_t)n, sizeof *g_th_tag))) g_th_n = n;
    plat_rmutex_unlock(&g_pl);
}

void vk_thumbs_frame(uint64_t frame) {
    plat_rmutex_lock(&g_pl);
    g_th_frame = frame;
    plat_rmutex_unlock(&g_pl);
}

static void free_thumbs(void) {
    VkCtx *c = vk_ctx();
    if (g_th_img && c) vmaDestroyImage(c->vma, g_th_img, g_th_img_alloc);
    if (g_th_buf && c) vmaDestroyBuffer(c->vma, g_th_buf, g_th_alloc);
    g_th_img = VK_NULL_HANDLE, g_th_buf = VK_NULL_HANDLE, g_th_ptr = NULL;
    if (g_th_tag) memset(g_th_tag, 0, sizeof *g_th_tag * (size_t)g_th_n);
    memset(g_th_pending, 0, sizeof g_th_pending);
}

// The ring and the blit target in the swapchain's format; allocated on the first present, the image again when the
// swapchain format changes. A failure turns the thumbnails off for the session.
static int ensure_thumbs(void) {
    if (!g_th_n || g_th_failed || !g_th_frame) return 0;
    VkCtx *c = vk_ctx();
    if (!g_th_buf) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = TH_BYTES * (VkDeviceSize)g_th_n,
                                 .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
                                      .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        VmaAllocationInfo info;
        if (vmaCreateBuffer(c->vma, &bi, &ai, &g_th_buf, &g_th_alloc, &info) != VK_SUCCESS || !info.pMappedData) {
            if (g_th_buf) vmaDestroyBuffer(c->vma, g_th_buf, g_th_alloc);
            g_th_buf = VK_NULL_HANDLE;
            g_th_failed = 1;
            rt_log("gfx: flight thumbnails off: no host-visible ring of %llu MB", (unsigned long long)(bi.size >> 20));
            return 0;
        }
        g_th_ptr = info.pMappedData;
    }
    // an HDR10 swapchain blits into RGBA8: its PQ codes, flat-looking but readable as bytes
    VkFormat tf = g_sc_hdr ? VK_FORMAT_R8G8B8A8_UNORM : g_sc_fmt;
    if (g_th_img && g_th_fmt != tf) {
        vmaDestroyImage(c->vma, g_th_img, g_th_img_alloc);   // the previous present's fence was waited for: idle
        g_th_img = VK_NULL_HANDLE;
    }
    if (!g_th_img) {
        VkImageCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = tf,
                                .extent = {FLIGHT_THUMB_W, FLIGHT_THUMB_H, 1}, .mipLevels = 1, .arrayLayers = 1,
                                .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
                                .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
        if (vmaCreateImage(c->vma, &ci, &ai, &g_th_img, &g_th_img_alloc, NULL) != VK_SUCCESS) {
            g_th_img = VK_NULL_HANDLE;
            g_th_failed = 1;
            rt_log("gfx: flight thumbnails off: no %ux%u image", FLIGHT_THUMB_W, FLIGHT_THUMB_H);
            return 0;
        }
        g_th_fmt = tf;
    }
    return 1;
}

// dst (TRANSFER_SRC, the swapchain image just written) -> thumbnail image -> ring slot of g_th_frame.
static void record_thumb(VkCommandBuffer cb, VkImage dst, unsigned fence_slot) {
    uint64_t f = g_th_frame;
    unsigned ring = (unsigned)(f % (uint64_t)g_th_n);
    g_th_tag[ring] = 0;   // under g_pl: vk_thumbs_read no longer hands this slot out
    sync_barrier(cb, g_th_img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageBlit region = {
        .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffsets = {{0, 0, 0}, {(int)g_sc_ext.width, (int)g_sc_ext.height, 1}},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{0, 0, 0}, {FLIGHT_THUMB_W, FLIGHT_THUMB_H, 1}}};
    vkCmdBlitImage(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_th_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region,
                   VK_FILTER_LINEAR);
    sync_barrier(cb, g_th_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                 VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy bc = {.bufferOffset = TH_BYTES * ring, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                            .imageExtent = {FLIGHT_THUMB_W, FLIGHT_THUMB_H, 1}};
    vkCmdCopyImageToBuffer(cb, g_th_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_th_buf, 1, &bc);
    VkMemoryBarrier2 mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                           .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
                           .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
    VkDependencyInfo d = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vkCmdPipelineBarrier2(cb, &d);
    g_th_pending[fence_slot] = f;
    g_th_frame = 0;
}

int vk_thumbs_read(uint64_t frame, uint8_t *rgba) {
    int ok = 0;
    plat_rmutex_lock(&g_pl);
    if (g_th_n && g_th_ptr && frame) {
        unsigned ring = (unsigned)(frame % (uint64_t)g_th_n);
        if (g_th_tag[ring] == frame) {
            VkCtx *c = vk_ctx();
            vmaInvalidateAllocation(c->vma, g_th_alloc, TH_BYTES * ring, TH_BYTES);
            memcpy(rgba, g_th_ptr + TH_BYTES * ring, TH_BYTES);
            ok = g_th_fmt == VK_FORMAT_B8G8R8A8_UNORM || g_th_fmt == VK_FORMAT_B8G8R8A8_SRGB ? 2 : 1;
        }
    }
    plat_rmutex_unlock(&g_pl);
    if (ok == 2)
        for (size_t i = 0; i < TH_BYTES; i += 4) {
            uint8_t t = rgba[i];
            rgba[i] = rgba[i + 2], rgba[i + 2] = t;
        }
    return ok != 0;
}

void vk_present_capture(int on) {
    plat_rmutex_lock(&g_pl);
    g_capture = on;
    if (!on) g_cap_valid = 0;
    plat_rmutex_unlock(&g_pl);
}

int vk_present_captured(const uint8_t **px, int *w, int *h, VkFormat *fmt) {
    plat_rmutex_lock(&g_pl);
    int ok = g_cap_valid;
    if (ok) { *px = g_cap_ptr; *w = g_cap_w; *h = g_cap_h; *fmt = g_sc_fmt; }
    plat_rmutex_unlock(&g_pl);
    return ok;
}

// The captured swapchain image as a PNG (the menu's test hook), RGBA with opaque alpha.
static void save_capture(const char *path) {
    size_t n = (size_t)g_cap_w * (size_t)g_cap_h * 4;
    uint8_t *px = malloc(n);
    if (!px) return;
    int bgra = g_sc_fmt == VK_FORMAT_B8G8R8A8_UNORM || g_sc_fmt == VK_FORMAT_B8G8R8A8_SRGB;
    if (g_sc_hdr) vk_hdr_to_srgb8(g_cap_ptr, px, n / 4, g_sc_fmt == VK_FORMAT_A2R10G10B10_UNORM_PACK32);
    else for (size_t i = 0; i < n; i += 4) {
        px[i] = g_cap_ptr[i + (bgra ? 2 : 0)];
        px[i + 1] = g_cap_ptr[i + 1];
        px[i + 2] = g_cap_ptr[i + (bgra ? 0 : 2)];
        px[i + 3] = 255;
    }
    rt_write_png(path, px, (uint32_t)g_cap_w, (uint32_t)g_cap_h);
    free(px);
    rt_log("gfx: menu test shot %s (%dx%d)", path, g_cap_w, g_cap_h);
}

// The rectangle {x, y, w, h} of a dw x dh swapchain image the cw x ch picture goes into: the whole image with
// TOTK_ASPECT=stretch, else (fit, the default) the largest one of the picture's own aspect ratio, centred (a 16:9 picture
// on the Steam Deck's 1280x800 screen gets bars of 40 rows above and below; a 16:9 picture in a 21:9 window, bars at the
// sides).
void gfx_fit_rect(int cw, int ch, int dw, int dh, int out[4]) {
    out[0] = out[1] = 0, out[2] = dw, out[3] = dh;
    if (cw <= 0 || ch <= 0 || !strcmp(cfg_value("TOTK_ASPECT"), "stretch")) return;
    if ((int64_t)dw * ch > (int64_t)dh * cw) out[2] = (int)(((int64_t)dh * cw + ch / 2) / ch);   // window wider: pillarbox
    else out[3] = (int)(((int64_t)dw * ch + cw / 2) / cw);                                        // taller: letterbox
    // A side of the window's parity keeps the two bars equal; a picture one pixel short of the window fills it
    out[2] += (dw - out[2]) & 1, out[3] += (dh - out[3]) & 1;
    out[0] = (dw - out[2]) / 2, out[1] = (dh - out[3]) / 2;
}

// Where the last present put the picture, as fractions of the swapchain (x, y, w, h): menu_cursor.c's pointer
static float g_pic[4];
static volatile int32_t g_pic_ok;
int gfx_picture_rect(float out[4]) {
    if (!__atomic_load_n(&g_pic_ok, __ATOMIC_ACQUIRE)) return 0;
    memcpy(out, g_pic, sizeof g_pic);
    return 1;
}

static const VkTemporalImage *convert_guest_color(VkCommandBuffer cb, VkTemporalFrame *frame) {
    // The verified guest shader e366346812b0b6a7 copies a single float texture to an sRGB view.
    // Its underlying UNORM image is then presented as encoded bytes.
    const uint32_t w = frame->pre_hud_width, h = frame->pre_hud_height;
    VkFormatProperties source, destination;
    vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, frame->pre_hud.format, &source);
    vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, frame->final_view_format, &destination);
    if (!(source.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_SRC_BIT) ||
        !(destination.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT) ||
        !vk_temporal_color_create(&frame->guest_srgb, frame->final_view_format, w, h) ||
        !vk_temporal_color_create(&frame->guest_backing, VK_FORMAT_R8G8B8A8_UNORM, w, h)) return NULL;
    sync_barrier(cb, frame->guest_srgb.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                 VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const VkImageBlit blit = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .srcOffsets = {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}},
        .dstOffsets = {{0, 0, 0}, {(int32_t)w, (int32_t)h, 1}}};
    vkCmdBlitImage(cb, frame->pre_hud.image, frame->pre_hud.layout, frame->guest_srgb.image,
                   VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_NEAREST);
    sync_barrier(cb, frame->guest_srgb.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                 VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    sync_barrier(cb, frame->guest_backing.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                 VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const VkImageCopy copy = {.srcSubresource = blit.srcSubresource, .dstSubresource = blit.dstSubresource,
                              .extent = {w, h, 1}};
    vkCmdCopyImage(cb, frame->guest_srgb.image, VK_IMAGE_LAYOUT_GENERAL, frame->guest_backing.image,
                   VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
    sync_barrier(cb, frame->guest_backing.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                 VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    return &frame->guest_backing;
}

static void convert_hudless(VkCommandBuffer cb, VkTemporalFrame *frame, const VkTemporalImage *source_image,
                            const VkImageBlit *region) {
    if (!source_image->image) return;
    VkFormatProperties from, to;
    vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, source_image->format, &from);
    vkGetPhysicalDeviceFormatProperties(vk_ctx()->phys, g_sc_fmt, &to);
    const VkFormatFeatureFlags source = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if ((from.optimalTilingFeatures & source) != source ||
        !(to.optimalTilingFeatures & VK_FORMAT_FEATURE_BLIT_DST_BIT)) return;
    if (!vk_temporal_color_create(&frame->hudless, g_sc_fmt, g_sc_ext.width, g_sc_ext.height)) return;
    frame->hudless_width = g_sc_ext.width;
    frame->hudless_height = g_sc_ext.height;
    sync_barrier(cb, frame->hudless.image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                 VK_PIPELINE_STAGE_2_NONE, 0, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    if (region->dstOffsets[0].x || region->dstOffsets[0].y ||
        region->dstOffsets[1].x != (int)g_sc_ext.width || region->dstOffsets[1].y != (int)g_sc_ext.height) {
        const VkClearColorValue black = {.float32 = {0, 0, 0, 1}};
        const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, frame->hudless.image, frame->hudless.layout, &black, 1, &all);
        sync_barrier(cb, frame->hudless.image, frame->hudless.layout, frame->hudless.layout,
                     VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    }
    vkCmdBlitImage(cb, source_image->image, source_image->layout, frame->hudless.image, frame->hudless.layout,
                   1, region, VK_FILTER_LINEAR);
    sync_barrier(cb, frame->hudless.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                 VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT);
}

static void present_image(VkImage src, VkImageLayout layout, VkFormat fmt, int w, int h, const int crop[4], int defer, VkTemporalFrame *frame) {
    int general = layout == VK_IMAGE_LAYOUT_GENERAL;
    gfx_window_start();
    VkCtx *c = vk_ctx();
    plat_rmutex_lock(&g_pl);
    flip_locked(NULL, 0);
    if (dlssg_runtime_session() && dlssg_planned_multiplier() > 1 && vk_validation_errors_total())
        rt_fatal("DLSS-G: activation stopped because Vulkan validation reported an error");
    if (dlssg_sync_feature(&host_lifecycle, 0) != 1 &&
        dlssg_sync_feature(&host_lifecycle, 1) != 1)
        rt_fatal("DLSS-G: could not restore safe presentation after a feature transition");
    if (!g_sc || plat_cas32(&g_dirty, 0, 0)) {
        if (!wsys_minimized() && !create_swapchain()) goto out;
    }
    if (wsys_minimized() || !g_sc) goto out;

    unsigned slot = g_frame % FRAMES;
    if (vkWaitForFences(c->device, 1, &g_fence[slot], VK_TRUE, 5000000000ull) != VK_SUCCESS) {
        rt_log("gfx: present fence wait timed out");
        goto out;
    }
    uint32_t idx = 0;
    VkResult r = acquire_swapchain_image(c->device, g_acquire[slot], &idx);
    if (r == VK_ERROR_OUT_OF_DATE_KHR) {
        plat_xchg32(&g_dirty, 1);
        if (!create_swapchain()) goto out;
        r = acquire_swapchain_image(c->device, g_acquire[slot], &idx);
    }
    vk_device_fault_report(r);
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) goto out;     // lost, not ready: skip the frame
    if (r == VK_SUBOPTIMAL_KHR) plat_xchg32(&g_dirty, 1);
    vkResetFences(c->device, 1, &g_fence[slot]);
    if (g_sc_hdr) vk_hdr_metadata(g_sc, 0);   // a changed peak or white goes to the display
    if (g_th_pending[slot]) {   // that fence has signalled: the thumbnail its submission wrote is complete
        g_th_tag[g_th_pending[slot] % (uint64_t)g_th_n] = g_th_pending[slot];
        g_th_pending[slot] = 0;
    }

    int cx = 0, cy = 0, cw = w, ch = h;
    if (crop && crop[2] > 0 && crop[3] > 0) { cx = crop[0]; cy = crop[1]; cw = crop[2]; ch = crop[3]; }
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    if (cx + cw > w) cw = w - cx;
    if (cy + ch > h) ch = h - cy;
    window_settings_live();
    // The menu overlay: laid out before recording (its first frame starts the ImGui back end and uploads the font)
    const char *menu_shot = NULL;
    MenuTarget mt = {c->instance, c->phys, c->device, c->gfx_family, c->gfx_queue,
                     g_sc_hdr ? VK_FORMAT_R8G8B8A8_UNORM : g_sc_fmt, g_sc_ext.width,
                     g_sc_ext.height, cw, ch, g_scaler};
    int overlay = g_sc_view[idx] &&
                  menu_overlay_frame(__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), &mt, &menu_shot);
    static int audited;
    const int audit_enabled = rt_knob("DLSSG_HUD_AUDIT", "0");
    const uint64_t audit_frame = audit_enabled ? vk_dump_frame() : 0;
    const int audit_hud = audit_enabled && !audited && frame && frame->pre_hud.image && !overlay &&
                          (audit_frame ? frame->frame_id == audit_frame : frame_step_world_us() >= 1500000);
    if (audit_hud && !frame->pre_hud_eligible)
        rt_log("DLSS-G HUD audit: ineligible frame %llu, final-copy=%d, scene modifier=%016llx",
               (unsigned long long)frame->frame_id, frame->final_copy_seen,
               (unsigned long long)frame->pre_hud_reject_shader);
    int cap = (g_capture || menu_shot) && ensure_capture_buffer();
    int thumb = g_th_n && ensure_thumbs();

    VkCommandBuffer cb = g_cb[slot];
    vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(cb, &bi);
    uint64_t crumb = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    vk_crumb(cb, VK_CRUMB_PRESENT, crumb);
    VkImage dst = g_sc_img[idx];
    sync_barrier(cb, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                 VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    const int rect[4] = {cx, cy, cw, ch};
    int to[4];   // where the picture goes in the swapchain image: {x, y, w, h}
    gfx_fit_rect(cw, ch, (int)g_sc_ext.width, (int)g_sc_ext.height, to);
    if (g_sc_ext.width && g_sc_ext.height) {
        for (int i = 0; i < 4; i++) g_pic[i] = (float)to[i] / (float)(i & 1 ? g_sc_ext.height : g_sc_ext.width);
        __atomic_store_n(&g_pic_ok, 1, __ATOMIC_RELEASE);
    }
    if (to[2] != (int)g_sc_ext.width || to[3] != (int)g_sc_ext.height) {   // black bars beside or above and below it
        VkClearColorValue black = {.float32 = {0, 0, 0, 1}};
        VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &all);
        sync_barrier(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                     VK_ACCESS_2_TRANSFER_WRITE_BIT);
    }
    // Colour adjustment (TOTK_COLOR_*, vk_color.c), or on an HDR10 swapchain the PQ encode (vk_hdr.c; the adjustment is
    // for SDR): a copy of the crop takes the game image's place below
    VkImage graded = !general ? VK_NULL_HANDLE : g_sc_hdr ? vk_hdr_encode(cb, slot, src, fmt, rect)
                                                         : vk_color_record(cb, slot, src, fmt, rect);
    const int grect[4] = {0, 0, cw, ch};
    VkImage psrc = graded ? graded : src;
    VkFormat pfmt = graded ? VK_FORMAT_R16G16B16A16_SFLOAT : fmt;
    const int *prect = graded ? grect : rect;
    // FSR (TOTK_UPSCALER) when the picture's rectangle is larger than the crop; else the bilinear blit
    int fsr = general && vk_fsr_record(cb, slot, psrc, pfmt, graded ? cw : w, graded ? ch : h, prect, dst, to);
    g_scaler = fsr ? 2 : cw != to[2] || ch != to[3];
    if (!fsr) {
        if (general)   // a GENERAL source (vk_texture.c images): earlier submissions' writes become visible to the blit here
            sync_barrier(cb, psrc, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                         VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        VkImageBlit region = {
            .srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .srcOffsets = {{prect[0], prect[1], 0}, {prect[0] + cw, prect[1] + ch, 1}},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .dstOffsets = {{to[0], to[1], 0}, {to[0] + to[2], to[1] + to[3], 1}}};
        vkCmdBlitImage(cb, psrc, general ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst,
                       VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_LINEAR);
        static int logged_hud_conversion;
        if (!logged_hud_conversion && frame && frame->pre_hud.image && frame_step_world_us() >= 0 &&
            rt_knob("DLSSG_HUD_AUDIT", "0")) {
            logged_hud_conversion = 1;
            rt_log("DLSS-G HUD conversion: guest format %d, swapchain format %d, graded=%d, HDR=%d, source %dx%d, crop %dx%d, destination %dx%d of %ux%u",
                   (int)fmt, (int)g_sc_fmt, graded != VK_NULL_HANDLE, g_sc_hdr, w, h, cw, ch, to[2], to[3],
                   g_sc_ext.width, g_sc_ext.height);
        }
        if (audit_hud && g_sc_hdr && src != frame->pre_hud_source)
            rt_log("DLSS-G HUD audit: frame %llu has a different pre-HUD and presented scene target",
                   (unsigned long long)frame->frame_id);
        // Reuse the same final blit, including the source image format the guest actually presents.
        if (frame && (frame->pre_hud_eligible || audit_hud) && frame->final_copy_seen && !g_sc_hdr &&
            src == frame->final_color_image && fmt == VK_FORMAT_R8G8B8A8_UNORM &&
            (g_sc_fmt == VK_FORMAT_B8G8R8A8_UNORM || g_sc_fmt == VK_FORMAT_R8G8B8A8_UNORM) &&
            frame->pre_hud_width == (uint32_t)w && frame->pre_hud_height == (uint32_t)h) {
            const VkTemporalImage *guest = convert_guest_color(cb, frame);
            if (guest) {
                if (graded) {
                    VkImage adjusted = vk_color_record_view(cb, guest->image, guest->view, guest->format, rect);
                    const VkTemporalImage color = {.image = adjusted, .format = pfmt, .layout = VK_IMAGE_LAYOUT_GENERAL};
                    convert_hudless(cb, frame, &color, &region);
                } else convert_hudless(cb, frame, guest, &region);
            }
            frame->hudless_eligible = frame->pre_hud_eligible && frame->hudless.image != VK_NULL_HANDLE;
        }
        if (frame && (frame->pre_hud_eligible || audit_hud) && frame->final_copy_seen && graded && g_sc_hdr && src == frame->pre_hud_source &&
            fmt == frame->pre_hud.format &&
            (g_sc_fmt == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || g_sc_fmt == VK_FORMAT_A2R10G10B10_UNORM_PACK32) &&
            frame->pre_hud_width == (uint32_t)w && frame->pre_hud_height == (uint32_t)h) {
            VkImage encoded = vk_hdr_encode_view(cb, frame->pre_hud.image, frame->pre_hud.view, fmt, rect);
            const VkTemporalImage pq = {.image = encoded, .format = pfmt, .layout = VK_IMAGE_LAYOUT_GENERAL};
            convert_hudless(cb, frame, &pq, &region);
            frame->hudless_eligible = frame->pre_hud_eligible && frame->hudless.image != VK_NULL_HANDLE;
        }
        if (general)   // later submissions that write the source wait for the blit's read
            sync_barrier(cb, psrc, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT, 0,
                         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0);
    }
    // last: the image's layout, and the stage and access of its last write, as each step leaves it
    VkImageLayout last = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    VkPipelineStageFlags2 last_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    VkAccessFlags2 last_write = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    // HDR10: the menu goes into vk_hdr.c's RGBA8 image, which is then blended onto the swapchain image at the HUD's white
    VkImageView menu_view = overlay && g_sc_hdr ? vk_hdr_ui_target(cb, g_sc_ext.width, g_sc_ext.height) : VK_NULL_HANDLE;
    if (overlay && g_sc_hdr && !menu_view) overlay = 0;
    if (overlay) {
        sync_barrier(cb, dst, last, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, last_stage, last_write,
                     VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                     VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfo ca = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                        .imageView = menu_view ? menu_view : g_sc_view[idx],
                                        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                        .loadOp = menu_view ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD,
                                        .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, g_sc_ext}, .layerCount = 1,
                              .colorAttachmentCount = 1, .pColorAttachments = &ca};
        vkCmdBeginRendering(cb, &ri);
        menu_overlay_draw(cb);
        vkCmdEndRendering(cb);
        if (menu_view) vk_hdr_ui_compose(cb, g_sc_view[idx], g_sc_fmt, g_sc_ext.width, g_sc_ext.height);
        last = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        last_stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        last_write = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    }
    VkBuffer audit_buffer = VK_NULL_HANDLE;
    VmaAllocation audit_alloc = NULL;
    VmaAllocationInfo audit_info = {0};
    const VkDeviceSize audit_bytes = (VkDeviceSize)g_sc_ext.width * g_sc_ext.height * 4;
    if (audit_hud && frame->hudless.image) {
        const VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 2 * audit_bytes,
                                       .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        const VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
            .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT};
        if (vmaCreateBuffer(c->vma, &bi, &ai, &audit_buffer, &audit_alloc, &audit_info) == VK_SUCCESS) {
            sync_barrier(cb, dst, last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, last_stage, last_write,
                         VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            VkBufferImageCopy bc = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                    .imageExtent = {g_sc_ext.width, g_sc_ext.height, 1}};
            vkCmdCopyImageToBuffer(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, audit_buffer, 1, &bc);
            bc.bufferOffset = audit_bytes;
            vkCmdCopyImageToBuffer(cb, frame->hudless.image, frame->hudless.layout, audit_buffer, 1, &bc);
            last = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            last_stage = VK_PIPELINE_STAGE_2_COPY_BIT;
            last_write = 0;
            audited = 1;
        } else audit_buffer = VK_NULL_HANDLE;
    }
    if (cap) {
        sync_barrier(cb, dst, last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, last_stage, last_write,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        VkBufferImageCopy bc = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                                .imageExtent = {g_sc_ext.width, g_sc_ext.height, 1}};
        vkCmdCopyImageToBuffer(cb, dst, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_cap_buf, 1, &bc);
        last = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        last_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        last_write = 0;
    }
    if (thumb) {
        if (last != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
            sync_barrier(cb, dst, last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, last_stage, last_write,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        last = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        last_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        last_write = 0;
        record_thumb(cb, dst, slot);
    }
    // Streamline's proxy images are regular images read by its pacer, not native presentable images.
    if (dlssg_uses_proxy_swapchain()) {
        if (last != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL)
            sync_barrier(cb, dst, last, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, last_stage, last_write,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    } else {
        sync_barrier(cb, dst, last, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, last_stage, last_write, VK_PIPELINE_STAGE_2_NONE, 0);
    }
    vk_crumb(cb, VK_CRUMB_PRESENT_END, crumb);
    vkEndCommandBuffer(cb);

    VkSemaphoreSubmitInfo wait = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_acquire[slot],
                                  .stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT};
    VkSemaphoreSubmitInfo sig = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_render_done[idx],
                                 .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    VkCommandBufferSubmitInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb};
    VkSubmitInfo2 si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .waitSemaphoreInfoCount = 1, .pWaitSemaphoreInfos = &wait,
                        .commandBufferInfoCount = 1, .pCommandBufferInfos = &cbi, .signalSemaphoreInfoCount = 1,
                        .pSignalSemaphoreInfos = &sig};
    const uint64_t frame_id = frame ? frame->frame_id : 0;
    void *token = dlssg_frame_token(frame_id);
    dlssg_sleep_frame(token);
    vk_queue_lock();
    dlssg_render_submit_marker(token, 0);
    r = vkQueueSubmit2(c->gfx_queue, 1, &si, g_fence[slot]);
    dlssg_render_submit_marker(token, 1);
    vk_queue_unlock();
    if (r == VK_SUCCESS) {
        g_flip_token = token;
        g_flip_frame = frame_id;
        g_flip_on = 1;
        g_flip_idx = idx;
        if (!defer) flip_locked(NULL, 0);
    } else {
        vk_device_fault_report(r);
        rt_log("gfx: present submit failed (%d)", (int)r);
    }
    g_frame++;
    if (audit_buffer) {
        if (r == VK_SUCCESS &&
            vkWaitForFences(c->device, 1, &g_fence[slot], VK_TRUE, 5000000000ull) != VK_SUCCESS)
            rt_fatal("DLSS-G HUD audit: readback fence did not complete");
        if (r == VK_SUCCESS &&
            vmaInvalidateAllocation(c->vma, audit_alloc, 0, VK_WHOLE_SIZE) == VK_SUCCESS && audit_info.pMappedData) {
            const uint8_t *pixels = audit_info.pMappedData;
            uint64_t count = 0, sum = 0, within_one = 0, present_sum = 0, hudless_sum = 0;
            unsigned maximum = 0;
            // The center of the scripted gameplay view excludes the hearts, map and location banner.
            for (uint32_t y = g_sc_ext.height / 4; y < g_sc_ext.height * 5 / 8; y++)
                for (uint32_t x = g_sc_ext.width / 4; x < g_sc_ext.width * 3 / 4; x++)
                    for (unsigned channel = 0; channel < 3; channel++) {
                        const size_t i = ((size_t)y * g_sc_ext.width + x) * 4;
                        unsigned present_code = pixels[i + channel], hudless_code = pixels[audit_bytes + i + channel];
                        if (g_sc_hdr) {
                            uint32_t a, b;
                            memcpy(&a, pixels + i, sizeof a);
                            memcpy(&b, pixels + audit_bytes + i, sizeof b);
                            present_code = (a >> (10 * channel)) & 1023;
                            hudless_code = (b >> (10 * channel)) & 1023;
                        }
                        const unsigned delta = (unsigned)abs((int)present_code - (int)hudless_code);
                        sum += delta;
                        present_sum += present_code;
                        hudless_sum += hudless_code;
                        count++;
                        within_one += delta <= 1;
                        if (delta > maximum) maximum = delta;
                    }
            if (count && maximum > 1) frame->hudless_eligible = 0;
            if (count)
                rt_log("DLSS-G HUD audit: frame %llu, %llu scene RGB samples, mean error %.4f, max %u, within one code %.2f%%, present mean %.2f, HUD-less mean %.2f",
                       (unsigned long long)frame_id, (unsigned long long)count,
                       (double)sum / count, maximum, 100.0 * within_one / count,
                       (double)present_sum / count, (double)hudless_sum / count);
        }
        vmaDestroyBuffer(c->vma, audit_buffer, audit_alloc);
    }
    if (cap) {
        vkWaitForFences(c->device, 1, &g_fence[slot], VK_TRUE, 5000000000ull);
        vmaInvalidateAllocation(c->vma, g_cap_alloc, 0, VK_WHOLE_SIZE);
        g_cap_w = (int)g_sc_ext.width;
        g_cap_h = (int)g_sc_ext.height;
        g_cap_valid = 1;
        if (menu_shot) save_capture(menu_shot);
    }
out:
    plat_rmutex_unlock(&g_pl);
}

void vk_present_image(VkImage src, VkImageLayout layout, VkFormat fmt, int w, int h, const int crop[4]) {
    present_image(src, layout, fmt, w, h, crop, 0, 0);
}

void vk_present_blit(VkImage src, VkImageLayout layout, VkFormat fmt, int w, int h, const int crop[4], VkTemporalFrame *frame) {
    present_image(src, layout, fmt, w, h, crop, 1, frame);
}

void vk_present_flip(VkTemporalFrame *frame, uint64_t gpu_value) {
    plat_rmutex_lock(&g_pl);
    collect_inputs(0);
    flip_locked(frame, gpu_value);
    plat_rmutex_unlock(&g_pl);
}

void gfx_window_resize(int cw, int chh) {
    gfx_window_start();
    wsys_resize(cw, chh);
    plat_rmutex_lock(&g_pl);
    create_swapchain();
    plat_rmutex_unlock(&g_pl);
}

// Called by vk_shutdown before the device goes away; the window and its thread stay.
void gfx_window_release_vk(void) {
    VkCtx *c = vk_ctx();
    plat_mutex_lock(&g_reflex_wait);
    plat_rmutex_lock(&g_pl);
    if (c && g_started) {
        if (dlssg_sync_feature(&shutdown_lifecycle, 1) != 1)
            rt_fatal("DLSS-G: feature shutdown could not complete safely");
        collect_inputs(1);
        vk_queue_lock();
        plat_rmutex_lock(&g_swapchain_calls);
        dlssg_present_dispatch()->device_wait_idle(c->device);

        g_flip_token = NULL;
        g_flip_on = 0;   // its blit is done (device idle); the swapchain goes away unpresented
        menu_vk_release();
        vk_fsr_release();
        vk_color_release();
        vk_hdr_release();
        vk_contact_release();
        free_capture();
        free_thumbs();
        for (int i = 0; i < FRAMES; i++) {
            vkDestroySemaphore(c->device, g_acquire[i], NULL);
            vkDestroyFence(c->device, g_fence[i], NULL);
        }
        for (uint32_t i = 0; i < g_sc_n; i++) {
            vkDestroySemaphore(c->device, g_render_done[i], NULL);
            if (g_sc_view[i]) vkDestroyImageView(c->device, g_sc_view[i], NULL);
            g_sc_view[i] = VK_NULL_HANDLE;
        }
        if (g_pool) vkDestroyCommandPool(c->device, g_pool, NULL);
        if (g_reflex_sem) vkDestroySemaphore(c->device, g_reflex_sem, NULL);
        if (g_sc) dlssg_present_dispatch()->destroy_swapchain(c->device, g_sc, NULL);
        if (g_surface) {
            PFN_vkDestroySurfaceKHR destroy =
                (PFN_vkDestroySurfaceKHR)dlssg_instance_proc(c->instance, "vkDestroySurfaceKHR");
            (destroy ? destroy : vkDestroySurfaceKHR)(c->instance, g_surface, NULL);
        }
        g_sc = VK_NULL_HANDLE; g_surface = VK_NULL_HANDLE; g_pool = VK_NULL_HANDLE; g_reflex_sem = VK_NULL_HANDLE; g_sc_n = 0;
        g_reflex_mode = -1;
        plat_rmutex_unlock(&g_swapchain_calls);
        vk_queue_unlock();
        g_started = 0;     // the window and its thread stay; the next gfx_window_start makes a new surface
    }
    plat_rmutex_unlock(&g_pl);
    plat_mutex_unlock(&g_reflex_wait);
}

void gfx_window_start(void) {
    plat_rmutex_lock(&g_start_lock);
    if (!g_started) {
        if (!vk_init()) rt_fatal("gfx: no usable Vulkan device (see the vk: lines above)");
        VkCtx *c = vk_ctx();
        static int opened;
        if (!opened && !(opened = wsys_open())) rt_fatal("gfx: window creation failed");
        g_surface = wsys_surface(c->instance);
        if (!g_surface) rt_fatal("gfx: no Vulkan surface for the window");

        VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                       .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = c->gfx_family};
        vkCreateCommandPool(c->device, &pci, NULL, &g_pool);
        VkCommandBufferAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = FRAMES};
        vkAllocateCommandBuffers(c->device, &ai, g_cb);
        VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
        VkSemaphoreCreateInfo semi = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (int i = 0; i < FRAMES; i++) {
            vkCreateFence(c->device, &fi, NULL, &g_fence[i]);
            vkCreateSemaphore(c->device, &semi, NULL, &g_acquire[i]);
        }
        g_frame = 0;
        g_started = 1;
        plat_rmutex_lock(&g_pl);
        create_swapchain();
        plat_rmutex_unlock(&g_pl);
        int cw = 0, ch = 0;
        wsys_client_size(&cw, &ch);
        rt_log("gfx: window %dx%d at DPI %u, swapchain %ux%u format %d", cw, ch, gfx_window_dpi(), g_sc_ext.width,
               g_sc_ext.height, (int)g_sc_fmt);
    }
    plat_rmutex_unlock(&g_start_lock);
    vsync_ensure();
}
