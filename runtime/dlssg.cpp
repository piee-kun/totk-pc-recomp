#include "dlssg.h"
#include <cstring>
#include <cmath>
#include <atomic>
#include <cstdlib>

namespace {
std::atomic<unsigned> supported_intermediates{}, planned_multiplier{1};
std::atomic<int> command_line_choice{-2};
std::atomic<bool> automatic_requested{}, failure_latched{};

struct LifecycleOps {
    void *context;
    int (*drain)(void *);
    int (*destroy)(void *);
    int (*load)(void *, bool);
    int (*create)(void *);
    int (*options)(void *, unsigned);
};

struct Lifecycle {
    bool loaded{};
    bool failed{};
    unsigned multiplier{1};

    int change(bool want_loaded, unsigned ratio, bool permitted, unsigned maximum, const LifecycleOps& ops) {
        if (ratio < 1 || ratio > 6 || (!want_loaded && ratio != 1) ||
            (ratio > 1 && ratio - 1 > maximum) || (want_loaded && !permitted)) return 0;
        if (!failed && loaded == want_loaded && multiplier == ratio) return 1;
        const int drained = ops.drain(ops.context);
        if (drained != 1) {
            if (drained < 0) failed = true;
            return drained;
        }
        const bool rebuild = loaded != want_loaded || failed;
        if (loaded && (rebuild || ratio == 1) && (multiplier != 1 || failed)) {
            if (!ops.options(ops.context, 1)) { failed = true; return -1; }
            multiplier = 1;
        }
        if (rebuild) {
            if (!ops.destroy(ops.context)) { failed = true; return -1; }
            if (!ops.load(ops.context, want_loaded)) { failed = true; return -1; }
            loaded = want_loaded;
            multiplier = 1;
            if (!ops.create(ops.context)) { failed = true; return -1; }
        }
        if (loaded && multiplier != ratio) {
            if (!ops.options(ops.context, ratio)) { failed = true; return -1; }
            multiplier = ratio;
        }
        failed = false;
        return 1;
    }
};
Lifecycle lifecycle;

constexpr unsigned verified_multiplier = 2;
constexpr unsigned eligible_frames_to_resume = 12;
unsigned eligible_frames;

bool sustained_inputs(bool ready) {
    if (!ready) eligible_frames = 0;
    else if (eligible_frames < eligible_frames_to_resume) ++eligible_frames;
    return eligible_frames == eligible_frames_to_resume;
}

unsigned fixed_intermediates(unsigned multiplier, unsigned max_intermediates) {
    return multiplier >= 2 && multiplier <= 6 && multiplier - 1 <= max_intermediates ? multiplier - 1 : 0;
}

struct AutoRatio {
    double frame_seconds{};
    double stable_seconds{};
    unsigned current{1};
    unsigned candidate{1};

    unsigned update(double elapsed, double refresh, unsigned max_intermediates) {
        if (!std::isfinite(refresh) || refresh <= 0 || !max_intermediates) {
            *this = {};
            return current;
        }
        if (current > max_intermediates + 1) current = 1;
        if (!std::isfinite(elapsed) || elapsed <= 0 || elapsed > 0.25) {
            stable_seconds = 0;
            candidate = current;
            return current;
        }
        // Approximately a quarter second of real rendered-frame history.
        const double weight = 1.0 - std::exp(-elapsed / 0.25);
        frame_seconds = frame_seconds ? frame_seconds + weight * (elapsed - frame_seconds) : elapsed;
        const double budget = refresh * frame_seconds;
        unsigned next = 1;
        for (unsigned ratio = 2; fixed_intermediates(ratio, max_intermediates); ++ratio) {
            const double headroom = ratio <= current ? 1.04 : 1.01;
            if (ratio > budget * headroom) break;
            next = ratio;
        }
        if (next != candidate || next == current) {
            candidate = next;
            stable_seconds = 0;
        } else if ((stable_seconds += elapsed) >= 1.0) {
            current = next;
            stable_seconds = 0;
        }
        return current;
    }
};
}

extern "C" void dlssg_plan_frame(const char *preference, double elapsed, double refresh) {
    // The present worker owns the estimator. The menu reads only the published plan.
    static AutoRatio automatic;
    const unsigned reported = supported_intermediates.load(std::memory_order_relaxed);
    const bool auto_mode = !std::strcmp(preference, "auto");
    unsigned multiplier = 1;
    if (auto_mode) {
        multiplier = automatic.update(elapsed, refresh, reported ? verified_multiplier - 1 : 0);
    } else {
        automatic = {};
        if (preference[0] >= '2' && preference[0] <= '6' && !preference[1]) {
            const unsigned requested = static_cast<unsigned>(preference[0] - '0');
            const bool explicit_probe = command_line_choice.load(std::memory_order_relaxed) == int(requested);
            if (fixed_intermediates(requested, reported) && (requested <= verified_multiplier || explicit_probe))
                multiplier = requested;
        }
    }
    if (!std::strcmp(preference, "off")) failure_latched.store(false, std::memory_order_relaxed);
    automatic_requested.store(auto_mode && reported, std::memory_order_relaxed);
    planned_multiplier.store(multiplier, std::memory_order_relaxed);
}

extern "C" unsigned dlssg_planned_multiplier(void) {
    return planned_multiplier.load(std::memory_order_relaxed);
}

extern "C" int dlssg_policy_selftest(void) {
    for (unsigned ratio = 2; ratio <= 6; ++ratio) {
        if (fixed_intermediates(ratio, ratio - 1) != ratio - 1 ||
            fixed_intermediates(ratio, ratio - 2) != 0) return 0;
        AutoRatio automatic;
        for (unsigned i = 0; i < 120; ++i) automatic.update(1.0 / 60.0, ratio * 60.0, 5);
        if (automatic.current != ratio) return 0;
    }
    AutoRatio limited;
    for (unsigned i = 0; i < 120; ++i) limited.update(1.0 / 60.0, 360, 1);
    if (limited.current != 2 || limited.update(1.0 / 60.0, 60, 1) != 2) return 0;
    if (limited.update(0.5, 360, 1) != 2) return 0;
    for (unsigned i = 0; i < 120; ++i) limited.update(1.0 / 60.0, 60, 1);
    if (limited.current != 1 || limited.update(1.0 / 60.0, 0, 1) != 1) return 0;
    supported_intermediates.store(5, std::memory_order_relaxed);
    dlssg_plan_frame("6", 1.0 / 60.0, 360);
    int ok = dlssg_planned_multiplier() == 1;
    command_line_choice.store(6, std::memory_order_relaxed);
    dlssg_plan_frame("6", 1.0 / 60.0, 360);
    ok = ok && dlssg_planned_multiplier() == 6;
    command_line_choice.store(-2, std::memory_order_relaxed);
    for (unsigned i = 0; i < 120; ++i) dlssg_plan_frame("auto", 1.0 / 60.0, 240);
    ok = ok && dlssg_planned_multiplier() == 2;
    supported_intermediates.store(1, std::memory_order_relaxed);
    dlssg_plan_frame("6", 1.0 / 60.0, 360);
    ok = ok && dlssg_planned_multiplier() == 1;
    dlssg_plan_frame("off", 1.0 / 60.0, 360);
    supported_intermediates.store(0, std::memory_order_relaxed);
    ok = ok && dlssg_planned_multiplier() == 1 && !sustained_inputs(false);
    for (unsigned frame = 1; frame < eligible_frames_to_resume; ++frame) ok = !sustained_inputs(true) && ok;
    return sustained_inputs(true) && sustained_inputs(true) && !sustained_inputs(false) && !sustained_inputs(true) && ok;
}

extern "C" int dlssg_experimental_pacer_fences(void) {
#if defined(_WIN32) && defined(TOTK_WITH_STREAMLINE)
    const char *flag = std::getenv("TOTK_EXPERIMENTAL_DLSSG_FENCES");
    return flag && !std::strcmp(flag, "1");
#else
    return 0;
#endif
}

extern "C" int dlssg_activation_available(void) { return dlssg_experimental_pacer_fences(); }
extern "C" unsigned dlssg_max_multiplier(void) {
    const unsigned maximum = supported_intermediates.load(std::memory_order_relaxed);
    return maximum ? verified_multiplier : 1;
}

extern "C" int dlssg_lifecycle_selftest(void) {
    struct Fake {
        unsigned events[64]{}, count{};
        int pending{}, fail_options{}, fail_create{}, drain_error{};
        static int drain(void *p) {
            auto& f = *static_cast<Fake*>(p);
            f.events[f.count++] = 1;
            return f.drain_error ? -1 : f.pending ? 0 : 1;
        }
        static int destroy(void *p) {
            auto& f = *static_cast<Fake*>(p);
            f.events[f.count++] = 2;
            return 1;
        }
        static int load(void *p, bool on) {
            auto& f = *static_cast<Fake*>(p);
            f.events[f.count++] = on ? 3 : 4;
            return 1;
        }
        static int create(void *p) {
            auto& f = *static_cast<Fake*>(p);
            f.events[f.count++] = 5;
            return !f.fail_create;
        }
        static int options(void *p, unsigned ratio) {
            auto& f = *static_cast<Fake*>(p);
            f.events[f.count++] = 10 + ratio;
            return !f.fail_options;
        }
    } fake;
    const LifecycleOps ops{&fake, Fake::drain, Fake::destroy, Fake::load, Fake::create, Fake::options};
    Lifecycle state;
    if (state.change(true, 2, false, 5, ops) != 0 || fake.count) return 0;
    fake.pending = 1;
    if (state.change(true, 2, true, 5, ops) != 0 || state.loaded || state.multiplier != 1) return 0;
    fake.pending = 0;
    fake.count = 0;
    if (state.change(true, 2, true, 5, ops) != 1 || state.multiplier != 2) return 0;
    const unsigned activation[] = {1, 2, 3, 5, 12};
    if (fake.count != 5 || std::memcmp(fake.events, activation, sizeof activation)) return 0;
    fake.pending = 1;
    fake.count = 0;
    if (state.change(false, 1, true, 5, ops) != 0 || !state.loaded || state.multiplier != 2 ||
        fake.count != 1 || fake.events[0] != 1) return 0;
    fake.pending = 0;
    fake.count = 0;
    if (state.change(true, 6, true, 5, ops) != 1 || state.multiplier != 6 ||
        fake.count != 2 || fake.events[1] != 16) return 0;
    if (state.change(true, 6, true, 1, ops) != 0 || state.multiplier != 6) return 0;
    fake.fail_options = 1;
    if (state.change(true, 2, true, 5, ops) != -1 || !state.failed || !state.loaded) return 0;
    fake.fail_options = 0;
    fake.count = 0;
    if (state.change(false, 1, true, 5, ops) != 1 || state.loaded || state.failed) return 0;
    const unsigned shutdown[] = {1, 11, 2, 4, 5};
    if (fake.count != 5 || std::memcmp(fake.events, shutdown, sizeof shutdown)) return 0;
    fake.count = 0;
    if (state.change(false, 1, true, 5, ops) != 1 || fake.count) return 0;
    fake.fail_create = 1;
    if (state.change(true, 2, true, 5, ops) != -1 || !state.failed || !state.loaded) return 0;
    fake.fail_create = 0;
    fake.drain_error = 1;
    fake.count = 0;
    if (state.change(false, 1, true, 5, ops) != -1 || fake.count != 1 || !state.loaded) return 0;
    fake.drain_error = 0;
    if (state.change(false, 1, true, 5, ops) != 1 || state.loaded || state.failed) return 0;
    fake.count = 0;
    AutoRatio automatic;
    for (unsigned i = 0; i < 120; ++i) {
        const unsigned ratio = automatic.update(1.0 / 60.0, 180, 5);
        if (state.change(ratio > 1, ratio, true, 5, ops) != 1) return 0;
    }
    if (state.multiplier != 3 || fake.count != 5 || fake.events[4] != 13) return 0;
    fake.count = 0;
    for (unsigned i = 0; i < 120; ++i) {
        const unsigned ratio = automatic.update(1.0 / 60.0, 240, 5);
        if (state.change(true, ratio, true, 5, ops) != 1) return 0;
    }
    return state.multiplier == 4 && fake.count == 2 && fake.events[1] == 14;
}

extern "C" int dlssg_valid_mode(const char *mode) {
    return !std::strcmp(mode, "off") || !std::strcmp(mode, "auto") ||
           (mode[0] >= '2' && mode[0] <= '6' && mode[1] == 0);
}

extern "C" const char *dlssg_unavailable_reason(void) {
    if (!dlssg_activation_available())
        return "Auto and 2x–6x are unavailable because the NVIDIA Vulkan frame pacing path is blocked.";
    if (failure_latched.load(std::memory_order_relaxed))
        return "Frame Generation stopped after a runtime failure. Select Off before trying again.";
    return "";
}

namespace {
const DlssgPresentDispatch native_present = {vkCreateSwapchainKHR, vkDestroySwapchainKHR,
    vkGetSwapchainImagesKHR, vkAcquireNextImageKHR, vkQueuePresentKHR, vkDeviceWaitIdle};
DlssgPresentDispatch present = native_present;
bool proxy_images;
}

extern "C" const DlssgPresentDispatch *dlssg_present_dispatch(void) { return &present; }
extern "C" int dlssg_uses_proxy_swapchain(void) { return proxy_images; }

#if defined(_WIN32) && defined(TOTK_WITH_STREAMLINE)
#ifndef NTDDI_VERSION
#define NTDDI_VERSION 0x0A000000
#endif
#include <windows.h>
#include <cstdio>
#include <cmath>
#include <atomic>
#include <string>
#include <sl.h>
#include <sl_dlss_g.h>
#include <sl_pcl.h>
#include <sl_reflex.h>
#include <sl_security.h>

namespace {
HMODULE module;
PFN_vkGetInstanceProcAddr instance_proc;
PFN_vkGetDeviceProcAddr device_proc;
PFun_slShutdown *shutdown_sdk;
PFun_slIsFeatureSupported *is_supported;
PFun_slGetFeatureFunction *get_feature;
PFun_slGetNewFrameToken *get_token;
PFun_slSetTagForFrame *set_tags;
PFun_slSetConstants *set_constants;
PFun_slPCLSetMarker *set_marker;
PFun_slReflexSleep *reflex_sleep;
PFun_slReflexSetOptions *reflex_options;
sl::ReflexMode requested_reflex = sl::ReflexMode::eOff;
int applied_reflex = -1;

bool apply_reflex(bool generation) {
    const sl::ReflexMode mode = generation && requested_reflex == sl::ReflexMode::eOff
        ? sl::ReflexMode::eLowLatency : requested_reflex;
    if (applied_reflex == static_cast<int>(mode)) return true;
    if (!reflex_options) return false;
    sl::ReflexOptions options{};
    options.mode = mode;
    if (reflex_options(options) != sl::Result::eOk) return false;
    applied_reflex = static_cast<int>(mode);
    return true;
}
bool tag_diagnostics, runtime_session, adapter_supported;
uint64_t runtime_presents, runtime_active_presents, sdk_presents;
uint32_t frames_presented;  // from the latest state query
uint32_t sdk_status;
// Lifecycle changes run on the presentation thread while the host swapchain lock is held.

bool make_options(unsigned multiplier, unsigned max_intermediates, sl::DLSSGOptions& options) {
    options = {};
    // A pause, such as a menu, keeps the feature's memory. Making it again on resume stalled the game for about 150 ms.
    options.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;
    if (multiplier == 1) return true;  // eOff
    const unsigned count = fixed_intermediates(multiplier, max_intermediates);
    if (!count) return false;
    options.mode = sl::DLSSGMode::eOn;
    options.numFramesToGenerate = count;
    return true;
}
uint64_t last_constants_frame;
bool has_constants_history;
unsigned logged_gameplay_inputs, logged_gameplay_rejections, logged_hudless_inputs;
}

extern "C" int dlssg_probe_start(void) {
    wchar_t executable[32768];
    const DWORD length = GetModuleFileNameW(nullptr, executable, sizeof executable / sizeof *executable);
    if (!length || length == sizeof executable / sizeof *executable) return 0;
    std::wstring library(executable, length);
    library.resize(library.find_last_of(L"\\/") + 1);
    const std::wstring plugin_dir = library + L"streamline";
    library = plugin_dir + L"/sl.interposer.dll";
    if (!sl::security::verifyEmbeddedSignature(library.c_str())) {
        std::fprintf(stderr, "DLSS-G: missing or untrusted Streamline interposer\n");
        return 0;
    }
    module = LoadLibraryExW(library.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) return 0;
    const auto init = reinterpret_cast<PFun_slInit*>(GetProcAddress(module, "slInit"));
    shutdown_sdk = reinterpret_cast<PFun_slShutdown*>(GetProcAddress(module, "slShutdown"));
    is_supported = reinterpret_cast<PFun_slIsFeatureSupported*>(GetProcAddress(module, "slIsFeatureSupported"));
    get_feature = reinterpret_cast<PFun_slGetFeatureFunction*>(GetProcAddress(module, "slGetFeatureFunction"));
    instance_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(module, "vkGetInstanceProcAddr"));
    device_proc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetProcAddress(module, "vkGetDeviceProcAddr"));
    if (init && shutdown_sdk && is_supported && get_feature && instance_proc && device_proc) {
        const sl::Feature features[] = {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
        sl::Preferences preferences{};
        const wchar_t *plugin_paths[] = {plugin_dir.c_str()};
        preferences.pathsToPlugins = plugin_paths;
        preferences.numPathsToPlugins = 1;
        preferences.logMessageCallback = [](sl::LogType, const char *message) { std::fputs(message, stderr); };
        preferences.renderAPI = sl::RenderAPI::eVulkan;
        preferences.featuresToLoad = features;
        preferences.numFeaturesToLoad = sizeof features / sizeof *features;
        preferences.projectId = "4408d57f-8cd9-43b6-a19f-401532c5cd11";
        preferences.engineVersion = "0.3.4";
        preferences.flags = sl::PreferenceFlags::eDisableCLStateTracking |
                            sl::PreferenceFlags::eUseManualHooking |
                            sl::PreferenceFlags::eUseFrameBasedResourceTagging;
        const auto result = init(preferences, sl::kSDKVersion);
        if (result == sl::Result::eOk) return 1;
        std::fprintf(stderr, "DLSS-G: Streamline initialization failed (%d)\n", static_cast<int>(result));
    }
    shutdown_sdk = nullptr;
    dlssg_shutdown();
    return 0;
}

extern "C" int dlssg_start_tag_diagnostics(void) {
    if (!dlssg_probe_start()) return 0;
    get_token = reinterpret_cast<PFun_slGetNewFrameToken*>(GetProcAddress(module, "slGetNewFrameToken"));
    set_tags = reinterpret_cast<PFun_slSetTagForFrame*>(GetProcAddress(module, "slSetTagForFrame"));
    set_constants = reinterpret_cast<PFun_slSetConstants*>(GetProcAddress(module, "slSetConstants"));
    if (get_token && set_tags && set_constants) {
        tag_diagnostics = true;
        return 1;
    }
    dlssg_shutdown();
    return 0;
}

extern "C" int dlssg_tag_diagnostics(void) { return tag_diagnostics; }

extern "C" int dlssg_start_runtime(const char *command_line_mode) {
    if (!dlssg_activation_available()) return 0;
    if (command_line_mode && !dlssg_valid_mode(command_line_mode)) return 0;
    if (!dlssg_start_tag_diagnostics()) return 0;
    if (command_line_mode) {
        const int choice = !std::strcmp(command_line_mode, "auto") ? -1 :
                           !std::strcmp(command_line_mode, "off") ? 1 : command_line_mode[0] - '0';
        command_line_choice.store(choice, std::memory_order_relaxed);
    }
    runtime_session = true;
    return 1;
}

extern "C" int dlssg_runtime_session(void) { return runtime_session; }

namespace {
int host_drain(void *p) { return static_cast<const DlssgHostLifecycle*>(p)->drain(); }
int host_destroy(void *p) { return static_cast<const DlssgHostLifecycle*>(p)->destroy_swapchain(); }
int host_create(void *p) { return static_cast<const DlssgHostLifecycle*>(p)->create_swapchain(); }

int feature_load(void *, bool enabled) {
    const auto fn = reinterpret_cast<PFun_slSetFeatureLoaded*>(GetProcAddress(module, "slSetFeatureLoaded"));
    if (!enabled && lifecycle.loaded) {
        // The player turned generation off, or the swapchain goes away: give back what pauses retain.
        const auto free_resources = reinterpret_cast<PFun_slFreeResources*>(GetProcAddress(module, "slFreeResources"));
        const auto freed = free_resources ? free_resources(sl::kFeatureDLSS_G, sl::ViewportHandle{0})
                                          : sl::Result::eErrorMissingOrInvalidAPI;
        if (freed != sl::Result::eOk)
            std::fprintf(stderr, "DLSS-G: retained resources were not freed (%d)\n", static_cast<int>(freed));
    }
    if (!fn || fn(sl::kFeatureDLSS_G, enabled) != sl::Result::eOk) return 0;
    proxy_images = enabled;
    return 1;
}

int feature_options(void *, unsigned multiplier) {
    if (multiplier > 1 && !apply_reflex(true)) return 0;
    void *entry = nullptr;
    sl::DLSSGOptions options{};
    if (!make_options(multiplier, supported_intermediates.load(std::memory_order_relaxed), options) ||
        get_feature(sl::kFeatureDLSS_G, "slDLSSGSetOptions", entry) != sl::Result::eOk || !entry)
        return 0;
    const auto result = reinterpret_cast<PFun_slDLSSGSetOptions*>(entry)(sl::ViewportHandle{0}, options);
    if (result != sl::Result::eOk) return 0;
    if (multiplier == 1 && !apply_reflex(false)) return 0;
    has_constants_history = false;
    std::fprintf(stderr, "DLSS-G mode: %ux, %u NVIDIA intermediate frames requested\n",
                 multiplier, multiplier == 1 ? 0 : multiplier - 1);
    return 1;
}

int transition(const DlssgHostLifecycle *host, bool loaded, unsigned multiplier) {
    const LifecycleOps ops{const_cast<DlssgHostLifecycle*>(host), host_drain, host_destroy,
                           feature_load, host_create, feature_options};
    const int result = lifecycle.change(loaded, multiplier, dlssg_activation_available(),
                                        supported_intermediates.load(std::memory_order_relaxed), ops);
    if (result < 0) failure_latched.store(true, std::memory_order_relaxed);
    return result;
}
}

extern "C" int dlssg_sync_feature(const DlssgHostLifecycle *host, int shutdown) {
    if (!runtime_session) return 1;
    const bool loaded = !shutdown && !failure_latched.load(std::memory_order_relaxed) &&
                        dlssg_activation_available() &&
                        (dlssg_planned_multiplier() > 1 || automatic_requested.load(std::memory_order_relaxed));
    return transition(host, loaded, loaded && lifecycle.loaded ? lifecycle.multiplier : 1);
}

extern "C" int dlssg_sync_ratio(const DlssgHostLifecycle *host, int inputs_ready) {
    const bool eligible = sustained_inputs(runtime_session && lifecycle.loaded && inputs_ready);
    if (!runtime_session || !lifecycle.loaded) return 1;
    const unsigned multiplier = eligible ? dlssg_planned_multiplier() : 1;
    return transition(host, true, multiplier);
}

extern "C" int dlssg_reflex_preference(const char *mode) {
    if (!runtime_session) return 1;
    requested_reflex = !std::strcmp(mode, "boost") ? sl::ReflexMode::eLowLatencyWithBoost :
                       !std::strcmp(mode, "on") ? sl::ReflexMode::eLowLatency : sl::ReflexMode::eOff;
    return apply_reflex(dlssg_generation_active());
}

extern "C" void dlssg_sleep_frame(void *token) {
    if (!runtime_session || !reflex_sleep || !token) return;
    if (reflex_sleep(*static_cast<sl::FrameToken*>(token)) != sl::Result::eOk)
        std::fprintf(stderr, "DLSS-G: Streamline Reflex sleep failed\n");
}

extern "C" void dlssg_shutdown(void) {
    supported_intermediates.store(0, std::memory_order_relaxed);
    planned_multiplier.store(1, std::memory_order_relaxed);
    automatic_requested.store(false, std::memory_order_relaxed);
    tag_diagnostics = false;
    lifecycle = {};
    runtime_session = false;
    adapter_supported = false;
    command_line_choice.store(-2, std::memory_order_relaxed);
    has_constants_history = false;
    eligible_frames = 0;
    logged_gameplay_inputs = logged_gameplay_rejections = logged_hudless_inputs = 0;
    set_marker = nullptr;
    reflex_sleep = nullptr;
    reflex_options = nullptr;
    requested_reflex = sl::ReflexMode::eOff;
    applied_reflex = -1;
    if (runtime_presents)
        std::fprintf(stderr, "DLSS-G totals: app presents %llu, active app presents %llu, SDK reported presents %llu\n",
                     static_cast<unsigned long long>(runtime_presents),
                     static_cast<unsigned long long>(runtime_active_presents),
                     static_cast<unsigned long long>(sdk_presents));
    runtime_presents = runtime_active_presents = sdk_presents = 0;
    sdk_status = 0;
    if (!module) return;
    if (shutdown_sdk) shutdown_sdk();
    FreeLibrary(module);
    module = nullptr;
    instance_proc = nullptr;
    device_proc = nullptr;
    present = native_present;
    proxy_images = false;
}

extern "C" int dlssg_supported(VkPhysicalDevice physical) {
    sl::AdapterInfo adapter{};
    adapter.vkPhysicalDevice = physical;
    const auto result = is_supported(sl::kFeatureDLSS_G, adapter);
    adapter_supported = result == sl::Result::eOk;
    if (adapter_supported) return 1;
    std::fprintf(stderr, "DLSS-G: adapter support query failed (%d)\n", static_cast<int>(result));
    if (runtime_session && command_line_choice.load(std::memory_order_relaxed) <= 1) {
        // An initialized Off session must still present on an unsupported adapter.
        const auto set_loaded = reinterpret_cast<PFun_slSetFeatureLoaded*>(GetProcAddress(module, "slSetFeatureLoaded"));
        if (set_loaded && set_loaded(sl::kFeatureDLSS_G, false) == sl::Result::eOk) return 1;
    }
    return 0;
}

extern "C" int dlssg_bind_present(VkDevice device) {
    if (!device_proc) return 1;
    const DlssgPresentDispatch proxies = {
        reinterpret_cast<PFN_vkCreateSwapchainKHR>(device_proc(device, "vkCreateSwapchainKHR")),
        reinterpret_cast<PFN_vkDestroySwapchainKHR>(device_proc(device, "vkDestroySwapchainKHR")),
        reinterpret_cast<PFN_vkGetSwapchainImagesKHR>(device_proc(device, "vkGetSwapchainImagesKHR")),
        reinterpret_cast<PFN_vkAcquireNextImageKHR>(device_proc(device, "vkAcquireNextImageKHR")),
        reinterpret_cast<PFN_vkQueuePresentKHR>(device_proc(device, "vkQueuePresentKHR")),
        reinterpret_cast<PFN_vkDeviceWaitIdle>(device_proc(device, "vkDeviceWaitIdle"))
    };
    if (!proxies.create_swapchain || !proxies.destroy_swapchain || !proxies.get_swapchain_images ||
        !proxies.acquire_next_image || !proxies.queue_present || !proxies.device_wait_idle) {
        std::fprintf(stderr, "DLSS-G: incomplete Vulkan presentation dispatch\n");
        return 0;
    }
    if (runtime_session && !adapter_supported) {
        present = proxies;
        proxy_images = false;
        lifecycle = {};
        return 1;
    }
    if (tag_diagnostics) {
        void *entry = nullptr;
        if (get_feature(sl::kFeatureDLSS_G, "slDLSSGGetState", entry) != sl::Result::eOk || !entry) return 0;
        sl::DLSSGState state{};
        if (reinterpret_cast<PFun_slDLSSGGetState*>(entry)(sl::ViewportHandle{0}, state, nullptr) != sl::Result::eOk)
            return 0;
        supported_intermediates.store(state.numFramesToGenerateMax, std::memory_order_relaxed);
        const int requested = command_line_choice.load(std::memory_order_relaxed);
        if (runtime_session && requested > 1 &&
            !fixed_intermediates(static_cast<unsigned>(requested), state.numFramesToGenerateMax)) {
            std::fprintf(stderr, "DLSS-G: requested %dx exceeds the runtime capability\n", requested);
            return 0;
        }
        if (get_feature(sl::kFeatureDLSS_G, "slDLSSGSetOptions", entry) != sl::Result::eOk || !entry) return 0;
        sl::DLSSGOptions options{};
        if (!make_options(1, 0, options)) return 0;
        if (reinterpret_cast<PFun_slDLSSGSetOptions*>(entry)(sl::ViewportHandle{0}, options) != sl::Result::eOk)
            return 0;
        lifecycle = {};
        // Streamline's off-state guidance unloads DLSS-G hooks before creating the swapchain.
        // Keep the interposer dispatch for common present bookkeeping and PCL, but render to native images.
        const auto set_loaded = reinterpret_cast<PFun_slSetFeatureLoaded*>(
            GetProcAddress(module, "slSetFeatureLoaded"));
        if (!set_loaded || set_loaded(sl::kFeatureDLSS_G, false) != sl::Result::eOk) {
            std::fprintf(stderr, "DLSS-G: could not unload the off-state pacer\n");
            return 0;
        }
        std::fprintf(stderr, "DLSS-G diagnostics: pacer hooks unloaded before swapchain creation\n");
        if (get_feature(sl::kFeaturePCL, "slPCLSetMarker", entry) != sl::Result::eOk || !entry) return 0;
        set_marker = reinterpret_cast<PFun_slPCLSetMarker*>(entry);
        if (runtime_session) {
            if (get_feature(sl::kFeatureReflex, "slReflexSleep", entry) != sl::Result::eOk || !entry) return 0;
            reflex_sleep = reinterpret_cast<PFun_slReflexSleep*>(entry);
            if (get_feature(sl::kFeatureReflex, "slReflexSetOptions", entry) != sl::Result::eOk || !entry) return 0;
            reflex_options = reinterpret_cast<PFun_slReflexSetOptions*>(entry);
            if (!apply_reflex(false)) return 0;
        }
    }
    present = proxies;
    proxy_images = !tag_diagnostics;
    return 1;
}

namespace {
struct Matrix { double m[4][4]; };

Matrix multiply(const Matrix& a, const Matrix& b) {
    Matrix result{};
    for (unsigned row = 0; row < 4; ++row)
        for (unsigned col = 0; col < 4; ++col)
            for (unsigned k = 0; k < 4; ++k)
                result.m[row][col] += a.m[row][k] * b.m[k][col];
    return result;
}

sl::float4x4 sdk_matrix(const Matrix& matrix) {
    // The guest multiplies column vectors. Streamline's camera helpers multiply row vectors.
    sl::float4x4 result;
    for (unsigned i = 0; i < 4; ++i)
        result[i] = {float(matrix.m[0][i]), float(matrix.m[1][i]), float(matrix.m[2][i]), float(matrix.m[3][i])};
    return result;
}

struct Camera {
    Matrix inverse_view, projection, inverse_projection, view_projection, inverse_view_projection;
    float near_plane, far_plane;
};

bool decode_camera(const float (&rows)[16][4], Camera& camera) {
    Matrix view{}, guest_projection{};
    camera.inverse_view.m[3][3] = view.m[3][3] = 1;
    for (unsigned i = 0; i < 16; ++i)
        for (unsigned j = 0; j < 4; ++j)
            if (!std::isfinite(rows[i][j])) return false;
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned j = 0; j < 4; ++j) {
            if (i < 3) {
                view.m[i][j] = rows[i][j];
                camera.inverse_view.m[i][j] = rows[11 + i][j];
            }
            guest_projection.m[i][j] = rows[7 + i][j];
        }
    const Matrix product = multiply(guest_projection, view);
    const Matrix inverse_check = multiply(view, camera.inverse_view);
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned j = 0; j < 4; ++j) {
            if (std::abs(product.m[i][j] - rows[3 + i][j]) > 0.001 * (1 + std::abs(rows[3 + i][j])) ||
                std::abs(inverse_check.m[i][j] - (i == j ? 1.0 : 0.0)) > 0.002) return false;
        }
    const auto& p = guest_projection.m;
    // Accept the measured symmetric perspective form only. Check the clip endpoints
    // against the guest's explicit planes rather than deriving far from rounded coefficients.
    if (!(p[0][0] > 0 && p[1][1] > 0) || p[3][2] != -1 || p[3][3] != 0) return false;
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned j = 0; j < 4; ++j)
            if (!((i == j && i < 3) || (i == 2 && j == 3) || (i == 3 && j == 2)) && p[i][j] != 0)
                return false;
    camera.near_plane = rows[14][0];
    camera.far_plane = rows[14][1];
    if (!(camera.near_plane > 0 && camera.far_plane > camera.near_plane)) return false;
    auto ndc_z = [&p](double distance) { return (-p[2][2] * distance + p[2][3]) / distance; };
    if (std::abs(ndc_z(camera.near_plane) + 1) > 0.0001 ||
        std::abs(ndc_z(camera.far_plane) - 1) > 0.0001) return false;

    camera.projection = guest_projection;
    for (unsigned j = 0; j < 4; ++j)
        camera.projection.m[2][j] = (p[2][j] + p[3][j]) * 0.5; // guest -W..W to depth 0..1
    const double a = camera.projection.m[2][2], b = camera.projection.m[2][3];
    camera.inverse_projection = {{{1 / p[0][0], 0, 0, 0}, {0, 1 / p[1][1], 0, 0},
                                   {0, 0, 0, -1}, {0, 0, 1 / b, a / b}}};
    camera.view_projection = multiply(camera.projection, view);
    camera.inverse_view_projection = multiply(camera.inverse_view, camera.inverse_projection);
    return true;
}

bool make_constants(const DlssgTagFrame& frame, sl::Constants& constants) {
    if (!frame.camera_rows || !frame.depth_minus_w || frame.depth_range[0] != 0 || frame.depth_range[1] != 1 ||
        !std::isfinite(frame.jitter[0]) || !std::isfinite(frame.jitter[1])) return false;
    Camera current{}, previous{};
    if (!decode_camera(frame.camera_rows[0], current) || !decode_camera(frame.camera_rows[1], previous)) return false;
    constants.cameraViewToClip = sdk_matrix(current.projection);
    constants.clipToCameraView = sdk_matrix(current.inverse_projection);
    constants.clipToPrevClip = sdk_matrix(multiply(previous.view_projection, current.inverse_view_projection));
    constants.prevClipToClip = sdk_matrix(multiply(current.view_projection, previous.inverse_view_projection));
    const auto& inv = current.inverse_view.m;
    constants.cameraPos = {float(inv[0][3]), float(inv[1][3]), float(inv[2][3])};
    constants.cameraRight = {float(inv[0][0]), float(inv[1][0]), float(inv[2][0])};
    constants.cameraUp = {float(inv[0][1]), float(inv[1][1]), float(inv[2][1])};
    constants.cameraFwd = {-float(inv[0][2]), -float(inv[1][2]), -float(inv[2][2])};
    constants.cameraNear = current.near_plane;
    constants.cameraFar = current.far_plane;
    constants.cameraFOV = float(2 * std::atan(1 / current.projection.m[1][1]));
    constants.cameraAspectRatio = float(current.projection.m[1][1] / current.projection.m[0][0]);
    constants.jitterOffset = {frame.jitter[0], frame.jitter[1]};
    constants.cameraPinholeOffset = {0.0f, 0.0f};
    constants.mvecScale = {frame.motion_scale[0], frame.motion_scale[1]};
    constants.depthInverted = sl::Boolean::eFalse;
    constants.cameraMotionIncluded = sl::Boolean::eTrue;
    constants.motionVectors3D = sl::Boolean::eFalse;
    constants.reset = frame.reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    return true;
}
}

extern "C" void *dlssg_frame_token(uint64_t frame_id) {
    if (!tag_diagnostics || !frame_id || frame_id > UINT32_MAX) return nullptr;
    const auto index = static_cast<uint32_t>(frame_id);
    sl::FrameToken *token = nullptr;
    auto result = get_token(token, &index);
    if (result != sl::Result::eOk || !token) {
        std::fprintf(stderr, "DLSS-G: frame token %u failed (%d)\n", index, static_cast<int>(result));
        return nullptr;
    }
    const uint32_t token_index = static_cast<uint32_t>(*token);
    if (token_index != index) {
        std::fprintf(stderr, "DLSS-G: frame %u does not match token %u\n", index, token_index);
        return nullptr;
    }
    return token;
}

extern "C" int dlssg_tag_present(const DlssgTagFrame *frame, void *handle) {
    if (!handle || !frame ||
        !frame->width || !frame->height || !frame->depth.image || !frame->depth.view ||
        !frame->motion.image || !frame->motion.view || frame->depth.format != VK_FORMAT_D32_SFLOAT ||
        frame->motion.format != VK_FORMAT_R16G16_SFLOAT || frame->depth.layout != VK_IMAGE_LAYOUT_GENERAL ||
        frame->motion.layout != VK_IMAGE_LAYOUT_GENERAL ||
        !(frame->depth.usage & VK_IMAGE_USAGE_SAMPLED_BIT) ||
        !(frame->motion.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) return 0;
    const bool has_hudless = frame->hudless.image && frame->hudless.view &&
        frame->hudless_width && frame->hudless_height && frame->hudless.layout == VK_IMAGE_LAYOUT_GENERAL &&
        (frame->hudless.usage & VK_IMAGE_USAGE_SAMPLED_BIT);
    if (runtime_session && !has_hudless) {
        dlssg_reset_history();
        return 0;
    }
    const auto *token = static_cast<sl::FrameToken*>(handle);
    const uint32_t token_index = static_cast<uint32_t>(*token);
    if (token_index != frame->frame_id) return 0;
    const uint32_t index = token_index;
    sl::Constants constants{};
    if (!make_constants(*frame, constants)) {
        has_constants_history = false;
        if (frame->diagnostic_id || (frame->loaded_gameplay && logged_gameplay_rejections++ < 16))
            std::fprintf(stderr, "DLSS-G inputs: frame %u skipped, unsupported camera or depth convention (%d, %.6g..%.6g)\n",
                         index, frame->depth_minus_w, frame->depth_range[0], frame->depth_range[1]);
        return 0;
    }
    const bool reset = frame->reset || !has_constants_history || last_constants_frame + 1 != frame->frame_id;
    constants.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
    auto result = set_constants(constants, *token, sl::ViewportHandle{0});
    if (result != sl::Result::eOk) {
        has_constants_history = false;
        std::fprintf(stderr, "DLSS-G constants: frame %u failed (%d)\n", index, static_cast<int>(result));
        return 0;
    }
    const sl::Extent extent{0, 0, frame->width, frame->height};
    auto resource = [](const DlssgTagImage& image, uint32_t width, uint32_t height) {
        sl::Resource r{sl::ResourceType::eTex2d, reinterpret_cast<void*>(image.image), nullptr,
                       reinterpret_cast<void*>(image.view), static_cast<uint32_t>(image.layout)};
        r.width = width;
        r.height = height;
        r.nativeFormat = image.format;
        r.mipLevels = 1;
        r.arrayLayers = 1;
        r.flags = 0;
        r.usage = image.usage;
        return r;
    };
    auto depth = resource(frame->depth, frame->width, frame->height);
    auto motion = resource(frame->motion, frame->width, frame->height);
    auto hudless = resource(frame->hudless, frame->hudless_width, frame->hudless_height);
    const sl::Extent hudless_extent{0, 0, frame->hudless_width, frame->hudless_height};
    const sl::ResourceTag tags[] = {
        {&depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &extent},
        {&motion, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &extent},
        {&hudless, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &hudless_extent}
    };
    result = set_tags(*token, sl::ViewportHandle{0}, tags, has_hudless ? 3 : 2, nullptr);
    has_constants_history = result == sl::Result::eOk;
    last_constants_frame = frame->frame_id;
    if (result != sl::Result::eOk) {
        std::fprintf(stderr, "DLSS-G tags: frame %u failed (%d)\n", index, static_cast<int>(result));
    } else if (frame->loaded_gameplay && ((has_hudless && logged_hudless_inputs < 12) || logged_gameplay_inputs < 12)) {
        if (has_hudless) ++logged_hudless_inputs;
        if (logged_gameplay_inputs < 12) ++logged_gameplay_inputs;
        std::fprintf(stderr, "DLSS-G inputs: frame %u token %u constants+depth+motion%s accepted near=%.6g far=%.6g reset=%d\n",
                     index, token_index, has_hudless ? "+hudless" : "", constants.cameraNear, constants.cameraFar, reset);
    }
    return result == sl::Result::eOk ? 1 : -1;
}

extern "C" void dlssg_reset_history(void) { has_constants_history = false; }

extern "C" int dlssg_generation_active(void) {
    return lifecycle.loaded && lifecycle.multiplier > 1;
}

extern "C" int dlssg_query_completion(DlssgCompletion *completion) {
    void *entry = nullptr;
    if (get_feature(sl::kFeatureDLSS_G, "slDLSSGGetState", entry) != sl::Result::eOk || !entry) return 0;
    sl::DLSSGState state{};
    if (reinterpret_cast<PFun_slDLSSGGetState*>(entry)(sl::ViewportHandle{0}, state, nullptr) != sl::Result::eOk)
        return 0;
    frames_presented = state.numFramesActuallyPresented;
    sdk_status = static_cast<uint32_t>(state.status);
    *completion = {reinterpret_cast<VkSemaphore>(state.inputsProcessingCompletionFence),
                   state.lastPresentInputsProcessingCompletionFenceValue};
    return 1;
}

extern "C" int dlssg_note_present(void *token, int result, DlssgCompletion *completion) {
    if (!runtime_session) return 1;
    if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
        ++runtime_presents;
        if (dlssg_generation_active()) ++runtime_active_presents;
    }
    if (!dlssg_generation_active()) return 1;
    if (!dlssg_query_completion(completion)) return 0;
    // The state repeats its count until the next present, so add it only in the query after each present.
    if (dlssg_uses_proxy_swapchain()) sdk_presents += frames_presented;
    if (runtime_active_presents <= 12 || runtime_active_presents % 120 == 0)
        std::fprintf(stderr, "DLSS-G active: frame %u, ratio %ux, app presents %llu, active app presents %llu, SDK presents %llu, input milestone %llu, SDK status %#x\n",
                     token ? static_cast<uint32_t>(*static_cast<sl::FrameToken*>(token)) : 0,
                     lifecycle.multiplier, static_cast<unsigned long long>(runtime_presents),
                     static_cast<unsigned long long>(runtime_active_presents), static_cast<unsigned long long>(sdk_presents),
                     static_cast<unsigned long long>(completion->value), sdk_status);
    if (sdk_status)
        std::fprintf(stderr, "DLSS-G: runtime status %#x after active presentation\n", sdk_status);
    return sdk_status == 0;
}

static void pcl_marker(void *token, sl::PCLMarker marker) {
    if (!set_marker || !token) return;
    const auto& frame = *static_cast<sl::FrameToken*>(token);
    const auto result = set_marker(marker, frame);
    if (result != sl::Result::eOk)
        std::fprintf(stderr, "DLSS-G: frame %u PCL marker failed (%d)\n",
                     static_cast<uint32_t>(frame), static_cast<int>(result));
}

extern "C" void dlssg_render_submit_marker(void *token, int end) {
    pcl_marker(token, end ? sl::PCLMarker::eRenderSubmitEnd : sl::PCLMarker::eRenderSubmitStart);
}

extern "C" void dlssg_present_marker(void *token, int end) {
    pcl_marker(token, end ? sl::PCLMarker::ePresentEnd : sl::PCLMarker::ePresentStart);
}

extern "C" int dlssg_report(void) {
    void *entry = nullptr;
    if (get_feature(sl::kFeatureDLSS_G, "slDLSSGGetState", entry) != sl::Result::eOk || !entry) {
        std::fprintf(stderr, "DLSS-G: feature unavailable after device creation\n");
        return 0;
    }
    const auto state_fn = reinterpret_cast<PFun_slDLSSGGetState*>(entry);
    sl::DLSSGState state{};
    const auto result = state_fn(sl::ViewportHandle{0}, state, nullptr);
    if (result != sl::Result::eOk || !state.numFramesToGenerateMax) {
        std::fprintf(stderr, "DLSS-G: state query failed (%d)\n", static_cast<int>(result));
        return 0;
    }
    supported_intermediates.store(state.numFramesToGenerateMax, std::memory_order_relaxed);
    // Validate the actual SDK option fields against the runtime limit without activating the pacer.
    for (unsigned ratio = 2; ratio <= 6; ++ratio) {
        sl::DLSSGOptions options{};
        const bool supported = ratio - 1 <= state.numFramesToGenerateMax;
        if (make_options(ratio, state.numFramesToGenerateMax, options) != supported ||
            (supported && (options.mode != sl::DLSSGMode::eOn || options.numFramesToGenerate != ratio - 1)))
            return 0;
    }
    std::printf("DLSS-G device probe: fixed up to %ux, native dynamic %s\n",
                state.numFramesToGenerateMax + 1,
                state.bIsDynamicMFGSupported == sl::Boolean::eTrue ? "supported" : "unavailable");
    return 1;
}

extern "C" PFN_vkVoidFunction dlssg_instance_proc(VkInstance instance, const char *name) {
    return instance_proc ? instance_proc(instance, name) : nullptr;
}
#else
extern "C" int dlssg_probe_start(void) {
    return 0;
}
extern "C" int dlssg_start_tag_diagnostics(void) { return 0; }
extern "C" int dlssg_start_runtime(const char *) { return 0; }
extern "C" int dlssg_runtime_session(void) { return 0; }
extern "C" int dlssg_sync_feature(const DlssgHostLifecycle *, int) { return 1; }
extern "C" int dlssg_sync_ratio(const DlssgHostLifecycle *, int) { return 1; }
extern "C" void dlssg_sleep_frame(void *) {}
extern "C" int dlssg_reflex_preference(const char *) { return 1; }
extern "C" int dlssg_note_present(void *, int, DlssgCompletion *) { return 1; }
extern "C" int dlssg_tag_diagnostics(void) { return 0; }
extern "C" void *dlssg_frame_token(uint64_t) { return nullptr; }
extern "C" int dlssg_tag_present(const DlssgTagFrame *, void *) { return 0; }
extern "C" void dlssg_reset_history(void) {}
extern "C" int dlssg_generation_active(void) { return 0; }
extern "C" int dlssg_query_completion(DlssgCompletion *) { return 0; }
extern "C" void dlssg_render_submit_marker(void *, int) {}
extern "C" void dlssg_present_marker(void *, int) {}
extern "C" void dlssg_shutdown(void) {}
extern "C" int dlssg_supported(VkPhysicalDevice) { return 0; }
extern "C" int dlssg_report(void) { return 0; }
extern "C" int dlssg_bind_present(VkDevice) { return 1; }
extern "C" PFN_vkVoidFunction dlssg_instance_proc(VkInstance, const char *) { return nullptr; }
#endif
