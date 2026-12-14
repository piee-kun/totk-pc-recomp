#include <vulkan/vk_layer.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {
constexpr char pacer_semaphore_name[] = "nv.sl.dlss_g.cmdCtx.pacer.present-semaphore";

struct Instance {
    PFN_vkGetInstanceProcAddr proc;
    PFN_GetPhysicalDeviceProcAddr physical_proc;
};

struct PendingPresent {
    VkSwapchainKHR swapchain;
    VkFence fence;
    std::vector<VkSemaphore> semaphores;
};

// An image whose barriers in DLSS-G evaluation omit the clears and copies recorded beside its shader work.
struct EvaluateImage {
    VkAccessFlags transfer{};
    bool clone{}, transitioned{};
};

struct Device {
    VkDevice handle{};
    PFN_vkGetDeviceProcAddr proc{};
    std::mutex names_mutex;
    std::unordered_set<VkSemaphore> pacer_semaphores;
    std::unordered_map<VkImage, EvaluateImage> evaluate_images;
    std::unordered_set<VkBuffer> scratch_buffers;
    unsigned first_uses{}, widened{}, fills{};
    std::mutex present_mutex;
    // Held only around a native present or latency sleep call. Always taken after present_mutex.
    std::mutex swapchain_mutex;
    std::vector<PendingPresent> pending;
    unsigned presents{}, reuse_waits{}, teardown_waits{};
    bool enabled{};

    template<class Function> Function next(const char* name) const {
        return reinterpret_cast<Function>(proc(handle, name));
    }

    bool is_pacer(VkSemaphore semaphore) {
        std::lock_guard lock(names_mutex);
        return pacer_semaphores.contains(semaphore);
    }

    template<class Match> VkResult drain(Match match, unsigned& count) {
        auto wait = next<PFN_vkWaitForFences>("vkWaitForFences");
        auto destroy = next<PFN_vkDestroyFence>("vkDestroyFence");
        VkResult status = VK_SUCCESS;
        for (auto item = pending.begin(); item != pending.end();) {
            if (!match(*item)) {
                ++item;
                continue;
            }
            const VkResult result = wait(handle, 1, &item->fence, VK_TRUE, UINT64_MAX);
            if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST) return result;
            if (result == VK_ERROR_DEVICE_LOST) status = result;
            destroy(handle, item->fence, nullptr);
            item = pending.erase(item);
            ++count;
        }
        return status;
    }

    VkResult drain_semaphore(VkSemaphore semaphore, unsigned& count) {
        return drain([&](const PendingPresent& item) {
            return std::find(item.semaphores.begin(), item.semaphores.end(), semaphore) != item.semaphores.end();
        }, count);
    }
};

std::mutex dispatch_mutex;
std::unordered_map<void*, Instance> instances;
std::unordered_map<void*, std::unique_ptr<Device>> devices;

template<class Handle> void* key(Handle handle) {
    return *reinterpret_cast<void* const*>(handle);
}

template<class Handle> Instance instance_for(Handle handle) {
    std::lock_guard lock(dispatch_mutex);
    return instances.at(key(handle));
}

template<class Handle> Device& device_for(Handle handle) {
    std::lock_guard lock(dispatch_mutex);
    return *devices.at(key(handle));
}

template<class Link, class Info> Link* layer_link(const Info* info, VkStructureType type) {
    for (auto node = static_cast<const VkBaseInStructure*>(info->pNext); node; node = node->pNext) {
        if (node->sType != type) continue;
        auto link = reinterpret_cast<const Link*>(node);
        if (link->function == VK_LAYER_LINK_INFO) return const_cast<Link*>(link);
    }
    return nullptr;
}

VKAPI_ATTR VkResult VKAPI_CALL create_instance(const VkInstanceCreateInfo* info,
    const VkAllocationCallbacks* allocator, VkInstance* instance) {
    auto link = layer_link<VkLayerInstanceCreateInfo>(info, VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO);
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    const Instance dispatch{link->u.pLayerInfo->pfnNextGetInstanceProcAddr,
        link->u.pLayerInfo->pfnNextGetPhysicalDeviceProcAddr};
    auto create = reinterpret_cast<PFN_vkCreateInstance>(dispatch.proc(nullptr, "vkCreateInstance"));
    link->u.pLayerInfo = link->u.pLayerInfo->pNext;
    const VkResult result = create(info, allocator, instance);
    if (result == VK_SUCCESS) {
        std::lock_guard lock(dispatch_mutex);
        instances.emplace(key(*instance), dispatch);
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL destroy_instance(VkInstance instance, const VkAllocationCallbacks* allocator) {
    auto dispatch = instance_for(instance);
    {
        std::lock_guard lock(dispatch_mutex);
        instances.erase(key(instance));
    }
    reinterpret_cast<PFN_vkDestroyInstance>(dispatch.proc(instance, "vkDestroyInstance"))(instance, allocator);
}

VKAPI_ATTR VkResult VKAPI_CALL create_device(VkPhysicalDevice physical, const VkDeviceCreateInfo* info,
    const VkAllocationCallbacks* allocator, VkDevice* device) {
    auto link = layer_link<VkLayerDeviceCreateInfo>(info, VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO);
    if (!link || !link->u.pLayerInfo) return VK_ERROR_INITIALIZATION_FAILED;
    auto next = link->u.pLayerInfo;
    auto create = reinterpret_cast<PFN_vkCreateDevice>(next->pfnNextGetInstanceProcAddr(nullptr, "vkCreateDevice"));
    auto state = std::make_unique<Device>();
    state->proc = next->pfnNextGetDeviceProcAddr;
    bool extension = false;
    for (uint32_t index = 0; index < info->enabledExtensionCount; ++index) {
        const char* name = info->ppEnabledExtensionNames[index];
        extension |= std::strcmp(name, VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) == 0 ||
            std::strcmp(name, VK_EXT_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME) == 0;
    }
    for (auto node = static_cast<const VkBaseInStructure*>(info->pNext); node; node = node->pNext) {
        if (node->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR)
            state->enabled = extension &&
                reinterpret_cast<const VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR*>(node)->swapchainMaintenance1;
    }
    link->u.pLayerInfo = next->pNext;
    const VkResult result = create(physical, info, allocator, device);
    if (result == VK_SUCCESS) {
        state->handle = *device;
        std::fprintf(stderr, "pacer fences: maintenance1 %s\n", state->enabled ? "enabled" : "disabled");
        std::lock_guard lock(dispatch_mutex);
        devices.emplace(key(*device), std::move(state));
    }
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL set_name(VkDevice device, const VkDebugUtilsObjectNameInfoEXT* info) {
    auto& state = device_for(device);
    const auto result = state.next<PFN_vkSetDebugUtilsObjectNameEXT>("vkSetDebugUtilsObjectNameEXT")(device, info);
    if (result == VK_SUCCESS && state.enabled && info->objectType == VK_OBJECT_TYPE_SEMAPHORE &&
        info->pObjectName && std::strcmp(info->pObjectName, pacer_semaphore_name) == 0) {
        std::lock_guard lock(state.names_mutex);
        state.pacer_semaphores.insert(reinterpret_cast<VkSemaphore>(info->objectHandle));
    }
    if (result == VK_SUCCESS && state.enabled && info->pObjectName) {
        const char* name = info->pObjectName;
        const auto starts = [&](const char* prefix) { return std::strncmp(name, prefix, std::strlen(prefix)) == 0; };
        const bool scratch = std::strcmp(name, "nv.ngx.dlssg.resource") == 0;
        std::lock_guard lock(state.names_mutex);
        if (info->objectType == VK_OBJECT_TYPE_BUFFER) {
            const auto buffer = reinterpret_cast<VkBuffer>(info->objectHandle);
            if (scratch) state.scratch_buffers.insert(buffer);
            else state.scratch_buffers.erase(buffer);
        } else if (info->objectType == VK_OBJECT_TYPE_IMAGE) {
            EvaluateImage image{};
            if (scratch) image.transfer = VK_ACCESS_TRANSFER_WRITE_BIT;
            else if (starts("nv.sl.dlss_g.tex2d.fake-swapchain-buffer")) image.transfer = VK_ACCESS_TRANSFER_READ_BIT;
            else if (starts("nv.sl.dlss_g.clone.dlfg-output_"))
                image = {VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, true, false};
            // Naming a live image again keeps its first-use state.
            if (image.transfer) state.evaluate_images.try_emplace(reinterpret_cast<VkImage>(info->objectHandle), image);
        }
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL destroy_image(VkDevice device, VkImage image, const VkAllocationCallbacks* allocator) {
    auto& state = device_for(device);
    {
        std::lock_guard lock(state.names_mutex);
        state.evaluate_images.erase(image);
    }
    state.next<PFN_vkDestroyImage>("vkDestroyImage")(device, image, allocator);
}

VKAPI_ATTR void VKAPI_CALL destroy_buffer(VkDevice device, VkBuffer buffer, const VkAllocationCallbacks* allocator) {
    auto& state = device_for(device);
    {
        std::lock_guard lock(state.names_mutex);
        state.scratch_buffers.erase(buffer);
    }
    state.next<PFN_vkDestroyBuffer>("vkDestroyBuffer")(device, buffer, allocator);
}

// Corrects two faults in the barriers DLSS-G records around an evaluation:
// - A clone is created UNDEFINED, but its first barrier names TRANSFER_SRC_OPTIMAL as the old layout. Nothing has been
//   written by then and the evaluation writes the whole clone before it is copied out, so discarding is exact.
// - Barriers with shader access only also have to order the clears and copies of the same image.
VKAPI_ATTR void VKAPI_CALL pipeline_barrier(VkCommandBuffer command, VkPipelineStageFlags source,
    VkPipelineStageFlags destination, VkDependencyFlags dependencies, uint32_t memory_count,
    const VkMemoryBarrier* memory, uint32_t buffer_count, const VkBufferMemoryBarrier* buffers,
    uint32_t image_count, const VkImageMemoryBarrier* images) {
    auto& state = device_for(command);
    std::vector<VkImageMemoryBarrier> barriers;
    if (image_count) {
        constexpr VkAccessFlags shader = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
        std::lock_guard lock(state.names_mutex);
        for (uint32_t index = 0; index < image_count; ++index) {
            const auto found = state.evaluate_images.find(images[index].image);
            if (found == state.evaluate_images.end()) continue;
            auto& image = found->second;
            auto barrier = images[index];
            bool changed = false;
            if (image.clone && !image.transitioned && barrier.oldLayout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
                barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
                ++state.first_uses;
                changed = true;
            }
            image.transitioned = true;
            // Only GENERAL permits both the shader access and the clear or copy. Ownership transfers are left alone.
            if (barrier.srcQueueFamilyIndex == barrier.dstQueueFamilyIndex &&
                (barrier.oldLayout == VK_IMAGE_LAYOUT_GENERAL || barrier.newLayout == VK_IMAGE_LAYOUT_GENERAL) &&
                ((barrier.srcAccessMask | barrier.dstAccessMask) & shader)) {
                if (barrier.srcAccessMask & shader) {
                    source |= VK_PIPELINE_STAGE_TRANSFER_BIT;
                    barrier.srcAccessMask |= image.transfer;
                }
                if (barrier.dstAccessMask & shader) {
                    destination |= VK_PIPELINE_STAGE_TRANSFER_BIT;
                    barrier.dstAccessMask |= image.transfer;
                }
                ++state.widened;
                changed = true;
            }
            if (!changed) continue;
            if (barriers.empty()) barriers.assign(images, images + image_count);
            barriers[index] = barrier;
        }
    }
    state.next<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(command, source, destination, dependencies,
        memory_count, memory, buffer_count, buffers, image_count, barriers.empty() ? images : barriers.data());
}

// DLSS-G fills a scratch buffer again without ordering the fill after its earlier use. This adds the dependency.
VKAPI_ATTR void VKAPI_CALL fill_buffer(VkCommandBuffer command, VkBuffer buffer, VkDeviceSize offset,
    VkDeviceSize size, uint32_t data) {
    auto& state = device_for(command);
    bool scratch;
    {
        std::lock_guard lock(state.names_mutex);
        scratch = state.scratch_buffers.contains(buffer);
        if (scratch) ++state.fills;
    }
    if (scratch) {
        const VkBufferMemoryBarrier barrier{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr,
            VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, buffer, 0, VK_WHOLE_SIZE};
        state.next<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(command,
            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            0, 0, nullptr, 1, &barrier, 0, nullptr);
    }
    state.next<PFN_vkCmdFillBuffer>("vkCmdFillBuffer")(command, buffer, offset, size, data);
}

VKAPI_ATTR VkResult VKAPI_CALL present(VkQueue queue, const VkPresentInfoKHR* info) {
    auto& state = device_for(queue);
    auto next = state.next<PFN_vkQueuePresentKHR>("vkQueuePresentKHR");
    PendingPresent item{};
    if (state.enabled) {
        for (uint32_t index = 0; index < info->waitSemaphoreCount; ++index) {
            if (state.is_pacer(info->pWaitSemaphores[index])) item.semaphores.push_back(info->pWaitSemaphores[index]);
        }
    }
    if (item.semaphores.empty()) {
        std::lock_guard swapchain_lock(state.swapchain_mutex);
        return next(queue, info);
    }
    if (info->swapchainCount != 1) return VK_ERROR_INITIALIZATION_FAILED;
    for (auto node = static_cast<const VkBaseInStructure*>(info->pNext); node; node = node->pNext) {
        if (node->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_KHR) return VK_ERROR_INITIALIZATION_FAILED;
    }
    item.swapchain = info->pSwapchains[0];
    const VkFenceCreateInfo create_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    const VkResult allocated = state.next<PFN_vkCreateFence>("vkCreateFence")(state.handle, &create_info, nullptr, &item.fence);
    if (allocated != VK_SUCCESS) return allocated;

    std::lock_guard lock(state.present_mutex);
    VkSwapchainPresentFenceInfoKHR fence_info{VK_STRUCTURE_TYPE_SWAPCHAIN_PRESENT_FENCE_INFO_KHR, info->pNext, 1, &item.fence};
    VkPresentInfoKHR fenced = *info;
    fenced.pNext = &fence_info;
    const VkResult result = [&] {
        std::lock_guard swapchain_lock(state.swapchain_mutex);
        return next(queue, &fenced);
    }();
    switch (result) {
        case VK_SUCCESS:
        case VK_SUBOPTIMAL_KHR:
        case VK_ERROR_OUT_OF_DATE_KHR:
        case VK_ERROR_SURFACE_LOST_KHR:
        case VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT:
        case VK_ERROR_PRESENT_TIMING_QUEUE_FULL_EXT:
            state.pending.push_back(std::move(item));
            ++state.presents;
            break;
        default:
            state.next<PFN_vkDestroyFence>("vkDestroyFence")(state.handle, item.fence, nullptr);
    }
    return result;
}

// Streamline's Reflex code issues this on the host's thread while its pacer thread presents the same swapchain. The
// two use unrelated locks. The call only queues a semaphore signal, so the host waits for it outside this lock.
VKAPI_ATTR VkResult VKAPI_CALL latency_sleep(VkDevice device, VkSwapchainKHR swapchain, const VkLatencySleepInfoNV* info) {
    auto& state = device_for(device);
    const auto next = state.next<PFN_vkLatencySleepNV>("vkLatencySleepNV");
    std::lock_guard lock(state.swapchain_mutex);
    return next(device, swapchain, info);
}

template<class Submit, class Signals, class Call>
VkResult submit_guarded(VkQueue queue, uint32_t count, const Submit* submits, Signals signals, Call call) {
    auto& state = device_for(queue);
    std::vector<VkSemaphore> targets;
    if (state.enabled) {
        for (uint32_t index = 0; index < count; ++index) signals(submits[index], [&](VkSemaphore signal) {
            if (state.is_pacer(signal)) targets.push_back(signal);
        });
    }
    if (targets.empty()) return call(state);
    std::lock_guard lock(state.present_mutex);
    for (auto signal : targets) {
        const VkResult result = state.drain_semaphore(signal, state.reuse_waits);
        if (result != VK_SUCCESS) return result;
    }
    return call(state);
}

VKAPI_ATTR VkResult VKAPI_CALL submit(VkQueue queue, uint32_t count, const VkSubmitInfo* submits, VkFence fence) {
    return submit_guarded(queue, count, submits, [](const VkSubmitInfo& info, auto signal) {
        for (uint32_t index = 0; index < info.signalSemaphoreCount; ++index) signal(info.pSignalSemaphores[index]);
    }, [&](Device& state) { return state.next<PFN_vkQueueSubmit>("vkQueueSubmit")(queue, count, submits, fence); });
}

template<bool Khr>
VKAPI_ATTR VkResult VKAPI_CALL submit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* submits, VkFence fence) {
    return submit_guarded(queue, count, submits, [](const VkSubmitInfo2& info, auto signal) {
        for (uint32_t index = 0; index < info.signalSemaphoreInfoCount; ++index) signal(info.pSignalSemaphoreInfos[index].semaphore);
    }, [&](Device& state) {
        return state.next<PFN_vkQueueSubmit2>(Khr ? "vkQueueSubmit2KHR" : "vkQueueSubmit2")(queue, count, submits, fence);
    });
}

VKAPI_ATTR void VKAPI_CALL destroy_semaphore(VkDevice device, VkSemaphore semaphore, const VkAllocationCallbacks* allocator) {
    auto& state = device_for(device);
    if (state.is_pacer(semaphore)) {
        std::lock_guard lock(state.present_mutex);
        const auto result = state.drain_semaphore(semaphore, state.teardown_waits);
        if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST) std::abort();
        std::lock_guard names_lock(state.names_mutex);
        state.pacer_semaphores.erase(semaphore);
    }
    state.next<PFN_vkDestroySemaphore>("vkDestroySemaphore")(device, semaphore, allocator);
}

VKAPI_ATTR void VKAPI_CALL destroy_swapchain(VkDevice device, VkSwapchainKHR swapchain, const VkAllocationCallbacks* allocator) {
    auto& state = device_for(device);
    {
        std::lock_guard lock(state.present_mutex);
        const auto result = state.drain([&](const PendingPresent& item) { return item.swapchain == swapchain; },
            state.teardown_waits);
        if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST) std::abort();
        if (state.presents) std::fprintf(stderr, "pacer fences: swapchain destroyed, cumulative presents=%u reuse=%u teardown=%u\n",
            state.presents, state.reuse_waits, state.teardown_waits);
        std::lock_guard names_lock(state.names_mutex);
        if (state.widened) std::fprintf(stderr, "pacer fences: evaluation corrected, first uses=%u barriers=%u fills=%u\n",
            state.first_uses, state.widened, state.fills);
    }
    state.next<PFN_vkDestroySwapchainKHR>("vkDestroySwapchainKHR")(device, swapchain, allocator);
}

VKAPI_ATTR void VKAPI_CALL destroy_device(VkDevice device, const VkAllocationCallbacks* allocator) {
    auto& state = device_for(device);
    while (!state.pending.empty()) {
        const auto result = state.drain([](const PendingPresent&) { return true; }, state.teardown_waits);
        if (result != VK_SUCCESS && result != VK_ERROR_DEVICE_LOST) std::abort();
    }
    if (state.enabled) std::fprintf(stderr, "pacer fences: presents=%u reuse=%u teardown=%u\n",
        state.presents, state.reuse_waits, state.teardown_waits);
    const auto destroy = state.next<PFN_vkDestroyDevice>("vkDestroyDevice");
    {
        std::lock_guard lock(dispatch_mutex);
        devices.erase(key(device));
    }
    destroy(device, allocator);
}

PFN_vkVoidFunction device_hook(const char* name) {
#define HOOK(vulkan, local) if (!std::strcmp(name, #vulkan)) return reinterpret_cast<PFN_vkVoidFunction>(local)
    HOOK(vkDestroyDevice, destroy_device);
    HOOK(vkQueuePresentKHR, present);
    HOOK(vkLatencySleepNV, latency_sleep);
    HOOK(vkQueueSubmit, submit);
    HOOK(vkQueueSubmit2, submit2<false>);
    HOOK(vkQueueSubmit2KHR, submit2<true>);
    HOOK(vkDestroySwapchainKHR, destroy_swapchain);
    HOOK(vkDestroySemaphore, destroy_semaphore);
    HOOK(vkDestroyImage, destroy_image);
    HOOK(vkDestroyBuffer, destroy_buffer);
    HOOK(vkCmdPipelineBarrier, pipeline_barrier);
    HOOK(vkCmdFillBuffer, fill_buffer);
    HOOK(vkSetDebugUtilsObjectNameEXT, set_name);
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL device_proc(VkDevice device, const char* name) {
    HOOK(vkGetDeviceProcAddr, device_proc);
    if (!device) return nullptr;
    const auto next = device_for(device).proc(device, name);
    if (!next) return nullptr;
    const auto hook = device_hook(name);
    return hook ? hook : next;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL instance_proc(VkInstance instance, const char* name) {
    HOOK(vkGetInstanceProcAddr, instance_proc);
    HOOK(vkCreateInstance, create_instance);
    if (!instance) return nullptr;
    HOOK(vkGetDeviceProcAddr, device_proc);
    HOOK(vkDestroyInstance, destroy_instance);
    HOOK(vkCreateDevice, create_device);
#undef HOOK
    const auto next = instance_for(instance).proc(instance, name);
    const auto hook = device_hook(name);
    return next && hook ? hook : next;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL physical_proc(VkInstance instance, const char* name) {
    const auto next = instance_for(instance).physical_proc;
    return next ? next(instance, name) : nullptr;
}
}

extern "C" __declspec(dllexport) VKAPI_ATTR VkResult VKAPI_CALL
totkNegotiateLayer(VkNegotiateLayerInterface* info) {
    if (info->loaderLayerInterfaceVersion < 2) return VK_ERROR_INITIALIZATION_FAILED;
    info->loaderLayerInterfaceVersion = 2;
    info->pfnGetInstanceProcAddr = instance_proc;
    info->pfnGetDeviceProcAddr = device_proc;
    info->pfnGetPhysicalDeviceProcAddr = physical_proc;
    return VK_SUCCESS;
}
