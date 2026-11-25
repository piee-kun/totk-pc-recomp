// Standalone reduction of runtime/gfx_window_probe.c and runtime/dlssg.cpp.
// The test submits clear colors, keeps DLSS-G Off, and never loads game content.
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <vulkan/vulkan.h>
#include <sl.h>
#include <sl_dlss_g.h>
#include <sl_security.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

static std::atomic<unsigned> errors{};

static void require(bool condition, const char* operation) {
    if (!condition) throw std::runtime_error(operation);
}

static void check(VkResult result, const char* operation) {
    if (result != VK_SUCCESS) {
        std::fprintf(stderr, "%s returned %d\n", operation, result);
        throw std::runtime_error(operation);
    }
}

static VKAPI_ATTR VkBool32 VKAPI_CALL validation(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT, const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) ++errors;
    std::fprintf(stderr, "validation: %s\n", data->pMessage);
    return VK_FALSE;
}

static LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM w, LPARAM l) {
    return DefWindowProcW(window, message, w, l);
}

struct Probe {
    HMODULE module{};
    PFun_slShutdown* shutdown{};
    PFN_vkGetInstanceProcAddr instance_proc = vkGetInstanceProcAddr;
    PFN_vkGetDeviceProcAddr device_proc = vkGetDeviceProcAddr;
    PFN_vkCreateSwapchainKHR create_swapchain{};
    PFN_vkDestroySwapchainKHR destroy_swapchain{};
    PFN_vkGetSwapchainImagesKHR get_images{};
    PFN_vkAcquireNextImageKHR acquire{};
    PFN_vkQueuePresentKHR present{};
    PFN_vkDeviceWaitIdle idle{};
    VkInstance instance{};
    VkDebugUtilsMessengerEXT messenger{};
    VkPhysicalDevice physical{};
    VkDevice device{};
    VkQueue queue{};
    uint32_t family{};
    HWND window{};
    VkSurfaceKHR surface{};
    VkSwapchainKHR swapchain{};
    VkExtent2D extent{};
    VkFormat format{};
    std::vector<VkImage> images;
    std::vector<VkSemaphore> finished;
    VkSemaphore available{};
    VkFence fence{};
    VkCommandPool pool{};
    VkCommandBuffer command{};
    VkBuffer readback{};
    VkDeviceMemory memory{};
    void* pixels{};
    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    bool proxy{}, initialized{}, present_ids{}, stress{};
    bool pacer_fences{};

    ~Probe() {
        if (device && idle) idle(device);
        release_swapchain();
        if (device) {
            if (pool) vkDestroyCommandPool(device, pool, nullptr);
            if (fence) vkDestroyFence(device, fence, nullptr);
            if (available) vkDestroySemaphore(device, available, nullptr);
        }
        if (surface) {
            auto destroy = reinterpret_cast<PFN_vkDestroySurfaceKHR>(instance_proc(instance, "vkDestroySurfaceKHR"));
            destroy(instance, surface, nullptr);
        }
        if (initialized) shutdown();
        if (device) vkDestroyDevice(device, nullptr);
        if (messenger) {
            auto destroy = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(
                vkGetInstanceProcAddr(instance, "vkDestroyDebugUtilsMessengerEXT"));
            destroy(instance, messenger, nullptr);
        }
        if (instance) vkDestroyInstance(instance, nullptr);
        if (window) DestroyWindow(window);
        if (module) FreeLibrary(module);
    }

    void initialize_streamline(bool native) {
        if (native) return;
        wchar_t executable[32768];
        const DWORD length = GetModuleFileNameW(nullptr, executable, 32768);
        require(length && length < 32768, "executable path");
        std::wstring directory(executable, length);
        directory.resize(directory.find_last_of(L"\\/") + 1);
        directory += L"streamline";
        const auto library = directory + L"/sl.interposer.dll";
        require(sl::security::verifyEmbeddedSignature(library.c_str()), "signed NVIDIA interposer");
        module = LoadLibraryExW(library.c_str(), nullptr,
            LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        require(module != nullptr, "load Streamline");
        auto init = reinterpret_cast<PFun_slInit*>(GetProcAddress(module, "slInit"));
        shutdown = reinterpret_cast<PFun_slShutdown*>(GetProcAddress(module, "slShutdown"));
        instance_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(GetProcAddress(module, "vkGetInstanceProcAddr"));
        device_proc = reinterpret_cast<PFN_vkGetDeviceProcAddr>(GetProcAddress(module, "vkGetDeviceProcAddr"));
        require(init && shutdown && instance_proc && device_proc, "Streamline exports");
        const sl::Feature features[] = {sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL};
        const wchar_t* paths[] = {directory.c_str()};
        sl::Preferences preferences{};
        preferences.pathsToPlugins = paths;
        preferences.numPathsToPlugins = 1;
        preferences.featuresToLoad = features;
        preferences.numFeaturesToLoad = 3;
        preferences.renderAPI = sl::RenderAPI::eVulkan;
        preferences.projectId = "4408d57f-8cd9-43b6-a19f-401532c5cd11";
        preferences.engineVersion = "0.3.4";
        preferences.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
        preferences.logMessageCallback = [](sl::LogType, const char* text) { std::fputs(text, stderr); };
        require(init(preferences, sl::kSDKVersion) == sl::Result::eOk, "slInit");
        initialized = true;
    }

    void initialize_device() {
        const char* layers[] = {"VK_LAYER_TOTK_pacer_fences", "VK_LAYER_KHRONOS_validation"};
        const char* extensions[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME,
                                    VK_EXT_DEBUG_UTILS_EXTENSION_NAME, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME,
                                    VK_KHR_SURFACE_MAINTENANCE_1_EXTENSION_NAME};
        VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
        app.pApplicationName = "Streamline pacer reproduction";
        app.apiVersion = VK_API_VERSION_1_3;
        VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
        info.pApplicationInfo = &app;
        info.enabledLayerCount = pacer_fences ? 2 : 1;
        info.ppEnabledLayerNames = layers + (pacer_fences ? 0 : 1);
        info.enabledExtensionCount = pacer_fences ? 5 : 3;
        info.ppEnabledExtensionNames = extensions;
        auto create = reinterpret_cast<PFN_vkCreateInstance>(instance_proc(nullptr, "vkCreateInstance"));
        check(create(&info, nullptr, &instance), "vkCreateInstance with validation");
        VkDebugUtilsMessengerCreateInfoEXT debug{VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT};
        debug.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                                VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
        debug.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                            VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        debug.pfnUserCallback = validation;
        auto create_debug = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(
            vkGetInstanceProcAddr(instance, "vkCreateDebugUtilsMessengerEXT"));
        check(create_debug(instance, &debug, nullptr, &messenger), "debug messenger");

        WNDCLASSW cls{};
        cls.lpfnWndProc = window_proc;
        cls.hInstance = GetModuleHandleW(nullptr);
        cls.lpszClassName = L"StreamlinePacerRepro";
        require(RegisterClassW(&cls) != 0, "window class");
        window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, cls.lpszClassName,
            L"Streamline Vulkan pacer reproduction", WS_OVERLAPPEDWINDOW,
            40, 40, 1936, 1119, nullptr, nullptr, cls.hInstance, nullptr);
        require(window != nullptr, "window");
        ShowWindow(window, SW_SHOWNOACTIVATE);
        VkWin32SurfaceCreateInfoKHR surface_info{VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR};
        surface_info.hinstance = cls.hInstance;
        surface_info.hwnd = window;
        auto create_surface = reinterpret_cast<PFN_vkCreateWin32SurfaceKHR>(
            instance_proc(instance, "vkCreateWin32SurfaceKHR"));
        check(create_surface(instance, &surface_info, nullptr, &surface), "surface");
        uint32_t count = 0;
        auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(
            instance_proc(instance, "vkEnumeratePhysicalDevices"));
        check(enumerate(instance, &count, nullptr), "enumerate adapters");
        std::vector<VkPhysicalDevice> adapters(count);
        check(enumerate(instance, &count, adapters.data()), "enumerate adapters");
        for (auto adapter : adapters) {
            VkPhysicalDeviceProperties properties{};
            vkGetPhysicalDeviceProperties(adapter, &properties);
            if (properties.vendorID != 0x10de) continue;
            uint32_t n = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(adapter, &n, nullptr);
            std::vector<VkQueueFamilyProperties> queues(n);
            vkGetPhysicalDeviceQueueFamilyProperties(adapter, &n, queues.data());
            for (uint32_t i = 0; i < n; ++i) {
                VkBool32 can_present = VK_FALSE;
                check(vkGetPhysicalDeviceSurfaceSupportKHR(adapter, i, surface, &can_present), "present support");
                if ((queues[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && can_present) {
                    physical = adapter;
                    family = i;
                    break;
                }
            }
            if (physical) break;
        }
        require(physical != VK_NULL_HANDLE, "NVIDIA adapter with presentation support");
        if (initialized) {
            auto supported = reinterpret_cast<PFun_slIsFeatureSupported*>(GetProcAddress(module, "slIsFeatureSupported"));
            sl::AdapterInfo adapter{};
            adapter.vkPhysicalDevice = physical;
            require(supported && supported(sl::kFeatureDLSS_G, adapter) == sl::Result::eOk, "DLSS-G adapter support");
        }
        VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 properties{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
        vkGetPhysicalDeviceProperties2(physical, &properties);
        std::printf("GPU %s, driver %s, Vulkan %u.%u.%u\n", properties.properties.deviceName, driver.driverInfo,
            VK_API_VERSION_MAJOR(properties.properties.apiVersion), VK_API_VERSION_MINOR(properties.properties.apiVersion),
            VK_API_VERSION_PATCH(properties.properties.apiVersion));
        VkPhysicalDeviceSwapchainMaintenance1FeaturesKHR maintenance{
            VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SWAPCHAIN_MAINTENANCE_1_FEATURES_KHR};
        VkPhysicalDevicePresentIdFeaturesKHR ids{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR,
            pacer_fences ? &maintenance : nullptr};
        VkPhysicalDeviceVulkan13Features v13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &ids};
        VkPhysicalDeviceVulkan12Features v12{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13};
        VkPhysicalDeviceFeatures2 supported{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v12};
        vkGetPhysicalDeviceFeatures2(physical, &supported);
        require(v13.synchronization2 && v13.privateData && v12.timelineSemaphore, "Vulkan features");
        // Enable only the features used by the test and Streamline, rather than the entire supported chain.
        const VkBool32 address = v12.bufferDeviceAddress;
        const VkBool32 rendering = v13.dynamicRendering;
        v12 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, &v13};
        v12.timelineSemaphore = VK_TRUE;
        v12.bufferDeviceAddress = address;
        v13 = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, &ids};
        v13.synchronization2 = VK_TRUE;
        v13.privateData = VK_TRUE;
        v13.dynamicRendering = rendering;
        uint32_t n = 0;
        check(vkEnumerateDeviceExtensionProperties(physical, nullptr, &n, nullptr), "device extensions");
        std::vector<VkExtensionProperties> available_extensions(n);
        check(vkEnumerateDeviceExtensionProperties(physical, nullptr, &n, available_extensions.data()), "device extensions");
        auto has = [&](const char* name) {
            for (const auto& extension : available_extensions)
                if (!std::strcmp(extension.extensionName, name)) return true;
            return false;
        };
        std::vector<const char*> device_extensions{VK_KHR_SWAPCHAIN_EXTENSION_NAME};
        if (ids.presentId && has(VK_KHR_PRESENT_ID_EXTENSION_NAME)) {
            device_extensions.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
            present_ids = true;
            if (has(VK_NV_LOW_LATENCY_2_EXTENSION_NAME)) device_extensions.push_back(VK_NV_LOW_LATENCY_2_EXTENSION_NAME);
        } else v13.pNext = pacer_fences ? &maintenance : nullptr;
        if (pacer_fences) {
            require(maintenance.swapchainMaintenance1 && has(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME),
                "VK_KHR_swapchain_maintenance1 present fences");
            device_extensions.push_back(VK_KHR_SWAPCHAIN_MAINTENANCE_1_EXTENSION_NAME);
        }
        float priority = 1;
        VkDeviceQueueCreateInfo queue_info{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        queue_info.queueFamilyIndex = family;
        queue_info.queueCount = 1;
        queue_info.pQueuePriorities = &priority;
        VkPhysicalDeviceFeatures2 enabled{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &v12};
        VkDeviceCreateInfo device_info{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, &enabled};
        device_info.queueCreateInfoCount = 1;
        device_info.pQueueCreateInfos = &queue_info;
        device_info.enabledExtensionCount = static_cast<uint32_t>(device_extensions.size());
        device_info.ppEnabledExtensionNames = device_extensions.data();
        auto create_device = reinterpret_cast<PFN_vkCreateDevice>(instance_proc(instance, "vkCreateDevice"));
        check(create_device(physical, &device_info, nullptr, &device), "vkCreateDevice");
        vkGetDeviceQueue(device, family, 0, &queue);
#define PROC(field, type, name) field = reinterpret_cast<type>(device_proc(device, name)); require(field != nullptr, name)
        PROC(create_swapchain, PFN_vkCreateSwapchainKHR, "vkCreateSwapchainKHR");
        PROC(destroy_swapchain, PFN_vkDestroySwapchainKHR, "vkDestroySwapchainKHR");
        PROC(get_images, PFN_vkGetSwapchainImagesKHR, "vkGetSwapchainImagesKHR");
        PROC(acquire, PFN_vkAcquireNextImageKHR, "vkAcquireNextImageKHR");
        PROC(present, PFN_vkQueuePresentKHR, "vkQueuePresentKHR");
        PROC(idle, PFN_vkDeviceWaitIdle, "vkDeviceWaitIdle");
#undef PROC
        VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
        pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pool_info.queueFamilyIndex = family;
        check(vkCreateCommandPool(device, &pool_info, nullptr, &pool), "command pool");
        VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocate.commandPool = pool;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = 1;
        check(vkAllocateCommandBuffers(device, &allocate, &command), "command buffer");
        VkFenceCreateInfo fence_info{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        check(vkCreateFence(device, &fence_info, nullptr, &fence), "submission fence");
        VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        check(vkCreateSemaphore(device, &semaphore, nullptr, &available), "acquire semaphore");
    }

    void configure(bool native, bool unloaded) {
        if (native) return;
        auto get = reinterpret_cast<PFun_slGetFeatureFunction*>(GetProcAddress(module, "slGetFeatureFunction"));
        require(get != nullptr, "slGetFeatureFunction");
        void* entry = nullptr;
        require(get(sl::kFeatureDLSS_G, "slDLSSGSetOptions", entry) == sl::Result::eOk && entry, "DLSS-G options");
        sl::DLSSGOptions options{};
        options.mode = sl::DLSSGMode::eOff;
        require(reinterpret_cast<PFun_slDLSSGSetOptions*>(entry)(sl::ViewportHandle{0}, options) == sl::Result::eOk,
            "DLSS-G Off");
        proxy = !unloaded;
        if (unloaded) {
            auto load = reinterpret_cast<PFun_slSetFeatureLoaded*>(GetProcAddress(module, "slSetFeatureLoaded"));
            require(load && load(sl::kFeatureDLSS_G, false) == sl::Result::eOk, "unload pacer before swapchain");
        }
        std::printf("Streamline 2.14.16 headers, generation Off, pacer %s\n", proxy ? "loaded" : "unloaded");
    }

    void release_swapchain() {
        if (!device) return;
        if (swapchain) destroy_swapchain(device, swapchain, nullptr);
        swapchain = VK_NULL_HANDLE;
        for (auto semaphore : finished) if (semaphore) vkDestroySemaphore(device, semaphore, nullptr);
        finished.clear();
        images.clear();
        if (pixels) vkUnmapMemory(device, memory);
        pixels = nullptr;
        if (readback) vkDestroyBuffer(device, readback, nullptr);
        if (memory) vkFreeMemory(device, memory, nullptr);
        readback = VK_NULL_HANDLE;
        memory = VK_NULL_HANDLE;
    }

    void rebuild() {
        check(idle(device), "device idle before recreation");
        release_swapchain();
        VkSurfaceCapabilitiesKHR caps{};
        check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps), "surface capabilities");
        require((caps.supportedUsageFlags & (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) ==
            (VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT), "surface usage");
        extent = caps.currentExtent;
        if (extent.width == UINT32_MAX) extent = {640, 360};
        uint32_t n = 0;
        check(vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &n, nullptr), "surface formats");
        std::vector<VkSurfaceFormatKHR> formats(n);
        check(vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &n, formats.data()), "surface formats");
        format = VK_FORMAT_UNDEFINED;
        for (const auto& candidate : formats)
            if ((candidate.format == VK_FORMAT_B8G8R8A8_UNORM || candidate.format == VK_FORMAT_R8G8B8A8_UNORM) &&
                candidate.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { format = candidate.format; break; }
        require(format != VK_FORMAT_UNDEFINED, "UNORM swapchain format");
        VkSwapchainCreateInfoKHR info{VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR};
        info.surface = surface;
        info.minImageCount = caps.minImageCount + 1;
        if (caps.maxImageCount && info.minImageCount > caps.maxImageCount) info.minImageCount = caps.maxImageCount;
        info.imageFormat = format;
        info.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        info.imageExtent = extent;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.preTransform = caps.currentTransform;
        info.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        uint32_t mode_count = 0;
        check(vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &mode_count, nullptr), "present mode count");
        std::vector<VkPresentModeKHR> modes(mode_count);
        check(vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &mode_count, modes.data()), "present modes");
        bool mode_supported = false;
        for (auto mode : modes) mode_supported |= mode == present_mode;
        require(mode_supported, "requested present mode is unsupported");
        info.presentMode = present_mode;
        info.clipped = VK_TRUE;
        check(create_swapchain(device, &info, nullptr, &swapchain), "create swapchain");
        check(get_images(device, swapchain, &n, nullptr), "swapchain image count");
        images.resize(n);
        check(get_images(device, swapchain, &n, images.data()), "swapchain images");
        finished.resize(n);
        VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        for (auto& item : finished) check(vkCreateSemaphore(device, &semaphore, nullptr, &item), "per-image semaphore");
        VkBufferCreateInfo buffer{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        buffer.size = static_cast<VkDeviceSize>(extent.width) * extent.height * 4;
        buffer.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        check(vkCreateBuffer(device, &buffer, nullptr, &readback), "readback buffer");
        VkMemoryRequirements requirements{};
        vkGetBufferMemoryRequirements(device, readback, &requirements);
        VkPhysicalDeviceMemoryProperties memories{};
        vkGetPhysicalDeviceMemoryProperties(physical, &memories);
        uint32_t type = UINT32_MAX;
        for (uint32_t i = 0; i < memories.memoryTypeCount; ++i)
            if ((requirements.memoryTypeBits & (1u << i)) &&
                (memories.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) { type = i; break; }
        require(type != UINT32_MAX, "host-visible readback memory");
        VkMemoryAllocateInfo allocate{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        allocate.allocationSize = requirements.size;
        allocate.memoryTypeIndex = type;
        check(vkAllocateMemory(device, &allocate, nullptr, &memory), "readback memory");
        check(vkBindBufferMemory(device, readback, memory, 0), "bind readback");
        check(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, &pixels), "map readback");
        const char* mode_name = present_mode == VK_PRESENT_MODE_MAILBOX_KHR ? "MAILBOX" :
                                present_mode == VK_PRESENT_MODE_IMMEDIATE_KHR ? "IMMEDIATE" : "FIFO";
        std::printf("swapchain %ux%u, %u images, %s\n", extent.width, extent.height, n, mode_name);
    }

    void frame(unsigned number) {
        uint32_t index = 0;
        VkResult acquired = acquire(device, swapchain, 5000000000ull, available, VK_NULL_HANDLE, &index);
        require(acquired == VK_SUCCESS || acquired == VK_SUBOPTIMAL_KHR, "acquire image");
        check(vkResetCommandBuffer(command, 0), "reset command buffer");
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        check(vkBeginCommandBuffer(command, &begin), "begin command buffer");
        auto barrier = [&](VkImageLayout from, VkImageLayout to, VkPipelineStageFlags2 before,
                           VkAccessFlags2 access, VkPipelineStageFlags2 after, VkAccessFlags2 next) {
            VkImageMemoryBarrier2 image{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            image.srcStageMask = before; image.srcAccessMask = access;
            image.dstStageMask = after; image.dstAccessMask = next;
            image.oldLayout = from; image.newLayout = to;
            image.srcQueueFamilyIndex = image.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            image.image = images[index];
            image.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            dependency.imageMemoryBarrierCount = 1; dependency.pImageMemoryBarriers = &image;
            vkCmdPipelineBarrier2(command, &dependency);
        };
        barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_NONE, 0,
                VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        VkClearColorValue color{};
        uint8_t rgba[4];
        for (unsigned i = 0; i < 3; ++i) { rgba[i] = (number >> i) & 1 ? 255 : 0; color.float32[i] = rgba[i] / 255.f; }
        rgba[3] = 255; color.float32[3] = 1;
        VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkCmdClearColorImage(command, images[index], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);
        barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        VkBufferImageCopy copy{};
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.imageExtent = {extent.width, extent.height, 1};
        if (!stress) vkCmdCopyImageToBuffer(command, images[index], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &copy);
        if (!proxy) barrier(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                            VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_2_NONE, 0);
        check(vkEndCommandBuffer(command), "end command buffer");
        VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        wait.semaphore = available; wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
        signal.semaphore = finished[index]; signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkCommandBufferSubmitInfo commands{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO};
        commands.commandBuffer = command;
        VkSubmitInfo2 submit{VK_STRUCTURE_TYPE_SUBMIT_INFO_2};
        submit.waitSemaphoreInfoCount = 1; submit.pWaitSemaphoreInfos = &wait;
        submit.commandBufferInfoCount = 1; submit.pCommandBufferInfos = &commands;
        submit.signalSemaphoreInfoCount = 1; submit.pSignalSemaphoreInfos = &signal;
        check(vkQueueSubmit2(queue, 1, &submit, fence), "application submit");
        const uint64_t id = number + 1;
        VkPresentIdKHR ids{VK_STRUCTURE_TYPE_PRESENT_ID_KHR};
        ids.swapchainCount = 1; ids.pPresentIds = &id;
        VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR};
        info.pNext = present_ids ? &ids : nullptr;
        info.waitSemaphoreCount = 1; info.pWaitSemaphores = &finished[index];
        info.swapchainCount = 1; info.pSwapchains = &swapchain; info.pImageIndices = &index;
        const auto result = present(queue, &info);
        require(result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR, "present");
        check(vkWaitForFences(device, 1, &fence, VK_TRUE, 5000000000ull), "application completion");
        check(vkResetFences(device, 1, &fence), "reset fence");
        if (stress) return;
        VkMappedMemoryRange mapped{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
        mapped.memory = memory; mapped.size = VK_WHOLE_SIZE;
        check(vkInvalidateMappedMemoryRanges(device, 1, &mapped), "readback visibility");
        if (format == VK_FORMAT_B8G8R8A8_UNORM) { const auto r = rgba[0]; rgba[0] = rgba[2]; rgba[2] = r; }
        uint32_t expected = 0;
        std::memcpy(&expected, rgba, 4);
        const auto* values = static_cast<const uint32_t*>(pixels);
        for (size_t i = 0; i < static_cast<size_t>(extent.width) * extent.height; ++i)
            require(values[i] == expected, "pixel verification");
    }
};

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    bool native = false, unloaded = false, stress = false, pacer_fences = false;
    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    for (int i = 1; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--native")) native = true;
        else if (!std::strcmp(argv[i], "--unloaded")) unloaded = true;
        else if (!std::strcmp(argv[i], "--mailbox")) present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
        else if (!std::strcmp(argv[i], "--immediate")) present_mode = VK_PRESENT_MODE_IMMEDIATE_KHR;
        else if (!std::strcmp(argv[i], "--stress")) stress = true;
        else if (!std::strcmp(argv[i], "--pacer-fences")) pacer_fences = true;
        else return 2;
    }
    if (native && unloaded) return 2;
    int result = 0;
    try {
        Probe probe;
        probe.present_mode = present_mode;
        probe.stress = stress;
        probe.pacer_fences = pacer_fences;
        probe.initialize_streamline(native);
        probe.initialize_device();
        probe.configure(native, unloaded);
        probe.rebuild();
        const char* frames_option = std::getenv("TOTK_PACER_FRAMES");
        const unsigned frames = frames_option ? std::stoul(frames_option) : 300;
        require(frames >= 300 && frames % 150 == 0, "frame count must be a multiple of 150, at least 300");
        for (unsigned frame = 0; frame < frames; ++frame) {
            MSG message;
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            if (frame && frame % 150 == 0) {
                const bool small = (frame / 150) % 2 != 0;
                SetWindowPos(probe.window, nullptr, 0, 0, small ? 960 : 1936, small ? 600 : 1119,
                    SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
                probe.rebuild();
            }
            probe.frame(frame);
        }
        check(probe.idle(probe.device), "final device drain");
        std::printf("%u %s presents, resize and GPU drain completed\n", frames, stress ? "stress" : "pixel-checked");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "FAILED: %s\n", error.what());
        result = 2;
    }
    std::printf("validation errors including shutdown: %u\n", errors.load());
    return result ? result : errors.load() ? 1 : 0;
}
