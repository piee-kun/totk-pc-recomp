#pragma once
#include <vulkan/vulkan.h>

#ifdef __cplusplus
extern "C" {
#endif

int dlssg_probe_start(void);
int dlssg_valid_mode(const char *mode);
int dlssg_policy_selftest(void);
int dlssg_lifecycle_selftest(void);
int dlssg_activation_available(void);
int dlssg_experimental_pacer_fences(void);
int dlssg_start_runtime(const char *command_line_mode);
int dlssg_runtime_session(void);
unsigned dlssg_max_multiplier(void);
typedef struct {
    int (*drain)(void);
    int (*destroy_swapchain)(void);
    int (*create_swapchain)(void);
} DlssgHostLifecycle;
int dlssg_sync_feature(const DlssgHostLifecycle *host, int shutdown);
int dlssg_sync_ratio(const DlssgHostLifecycle *host, int inputs_ready);
void dlssg_sleep_frame(void *token);
int dlssg_reflex_preference(const char *mode);
void dlssg_plan_frame(const char *preference, double frame_seconds, double refresh_hz);
unsigned dlssg_planned_multiplier(void);
const char *dlssg_unavailable_reason(void);
int dlssg_start_tag_diagnostics(void);
int dlssg_tag_diagnostics(void);

typedef struct {
    VkImage image;
    VkImageView view;
    VkFormat format;
    VkImageLayout layout;
    VkImageUsageFlags usage;
} DlssgTagImage;

typedef struct {
    uint64_t frame_id;
    uint32_t width, height;
    DlssgTagImage depth, motion, hudless;
    uint32_t hudless_width, hudless_height;
    unsigned diagnostic_id;
    const float (*camera_rows)[16][4];  // borrowed for the synchronous SDK call
    float jitter[2], motion_scale[2], depth_range[2];
    int depth_minus_w, reset, loaded_gameplay;
} DlssgTagFrame;

// The SDK owns the token. The caller uses it only around this one present.
void *dlssg_frame_token(uint64_t frame_id);
// Zero means no tags, one means accepted, minus one means a failed call may have published a subset.
int dlssg_tag_present(const DlssgTagFrame *frame, void *token);
void dlssg_reset_history(void);
int dlssg_generation_active(void);
typedef struct {
    VkSemaphore semaphore;  // borrowed from Streamline for the lifetime of the swapchain
    uint64_t value;
} DlssgCompletion;
int dlssg_query_completion(DlssgCompletion *completion);
int dlssg_note_present(void *token, int result, DlssgCompletion *completion);
void dlssg_render_submit_marker(void *token, int end);
void dlssg_present_marker(void *token, int end);
void dlssg_shutdown(void);
int dlssg_supported(VkPhysicalDevice physical);
int dlssg_report(void);
typedef struct {
    PFN_vkCreateSwapchainKHR create_swapchain;
    PFN_vkDestroySwapchainKHR destroy_swapchain;
    PFN_vkGetSwapchainImagesKHR get_swapchain_images;
    PFN_vkAcquireNextImageKHR acquire_next_image;
    PFN_vkQueuePresentKHR queue_present;
    PFN_vkDeviceWaitIdle device_wait_idle;
} DlssgPresentDispatch;

// One table for the lifetime of the device. A swapchain uses either native or proxy calls throughout.
const DlssgPresentDispatch *dlssg_present_dispatch(void);
int dlssg_bind_present(VkDevice device);
int dlssg_uses_proxy_swapchain(void);
PFN_vkVoidFunction dlssg_instance_proc(VkInstance instance, const char *name);

#ifdef __cplusplus
}
#endif
