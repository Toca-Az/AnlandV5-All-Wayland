#include "../core/core_state.hpp"

#ifdef __ANDROID__
#define VK_USE_PLATFORM_ANDROID_KHR
#include <android/hardware_buffer.h>
#include <android/native_window.h>
#include <android/log.h>
#define WC_ENABLE_VULKAN 1
#elif defined(WC_HAVE_HOST_VULKAN) && __has_include(<vulkan/vulkan.h>)
#define WC_ENABLE_VULKAN 1
#else
#define WC_ENABLE_VULKAN 0
#endif

#if WC_ENABLE_VULKAN
#include <vulkan/vulkan.h>

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <unistd.h>
#include <vector>

namespace wc {

namespace {

constexpr bool kEnableVkFileLog = false;

void vk_log(const char* fmt, ...) noexcept {
    if (!kEnableVkFileLog) {
        return;
    }
    FILE* f = std::fopen("/data/data/com.toca.anland.wayland/cache/vk_debug.log", "a");
    if (f == nullptr) {
        f = std::fopen("/data/local/tmp/awl/vk_debug.log", "a");
    }
    if (f != nullptr) {
        va_list ap;
        va_start(ap, fmt);
        std::vfprintf(f, fmt, ap);
        va_end(ap);
        std::fputc('\n', f);
        std::fclose(f);
    }
}

constexpr size_t kImageCacheCapacity = 32;

struct VkImageCacheEntry {
    uint64_t uid{0};
    uint64_t last_used{0};
    VkImage image{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    uint32_t width{0};
    uint32_t height{0};
    bool occupied{false};
};

VkFormat drm_to_vk_format(uint32_t drm_fmt) noexcept {
    switch (drm_fmt) {
        case 0x34324241u:  // DRM_FORMAT_ABGR8888
        case 0x34324258u:  // DRM_FORMAT_XBGR8888
            return VK_FORMAT_R8G8B8A8_UNORM;
        case 0x34325241u:  // DRM_FORMAT_ARGB8888
        case 0x34325258u:  // DRM_FORMAT_XRGB8888
            return VK_FORMAT_B8G8R8A8_UNORM;
        case 0x30334241u:  // DRM_FORMAT_ABGR2101010
        case 0x30334258u:  // DRM_FORMAT_XBGR2101010
            return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        default:
            return VK_FORMAT_R8G8B8A8_UNORM;
    }
}

uint32_t find_memory_type(const VkPhysicalDeviceMemoryProperties& mem_props,
                          uint32_t type_filter,
                          VkMemoryPropertyFlags properties) noexcept {
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
        if ((type_filter & (1u << i)) != 0 &&
            (mem_props.memoryTypes[i].propertyFlags & properties) == properties) {
            return i;
        }
    }
    return UINT32_MAX;
}

}  // namespace

struct EglRenderer::Impl {
    VkInstance instance{VK_NULL_HANDLE};
    VkPhysicalDevice physical_device{VK_NULL_HANDLE};
    VkDevice device{VK_NULL_HANDLE};
    VkQueue queue{VK_NULL_HANDLE};
    uint32_t queue_family{0};
    VkPhysicalDeviceMemoryProperties mem_props{};

    VkSurfaceKHR surface{VK_NULL_HANDLE};
    VkSwapchainKHR swapchain{VK_NULL_HANDLE};
    std::vector<VkImage> swapchain_images{};
    uint32_t swapchain_width{0};
    uint32_t swapchain_height{0};

    VkCommandPool cmd_pool{VK_NULL_HANDLE};
    VkCommandBuffer cmd_buf{VK_NULL_HANDLE};
    VkFence fence{VK_NULL_HANDLE};
    VkSemaphore img_avail_sem{VK_NULL_HANDLE};
    VkSemaphore render_done_sem{VK_NULL_HANDLE};

    VkBuffer staging_buf{VK_NULL_HANDLE};
    VkDeviceMemory staging_mem{VK_NULL_HANDLE};
    VkDeviceSize staging_size{0};

    bool has_swapchain_colorspace{false};
    bool has_ext_mem_fd{false};
    bool has_dmabuf_ext{false};
    uint32_t vk_frames{0};
    uint32_t shm_frames{0};

    std::array<VkImageCacheEntry, kImageCacheCapacity> cache{};
    uint64_t use_counter{0};

    void destroy_swapchain() noexcept {
        if (device != VK_NULL_HANDLE) {
            vkDeviceWaitIdle(device);
            if (swapchain != VK_NULL_HANDLE) {
                vkDestroySwapchainKHR(device, swapchain, nullptr);
                swapchain = VK_NULL_HANDLE;
            }
        }
        swapchain_images.clear();
        if (instance != VK_NULL_HANDLE && surface != VK_NULL_HANDLE) {
            vkDestroySurfaceKHR(instance, surface, nullptr);
            surface = VK_NULL_HANDLE;
        }
    }

    VkImageCacheEntry* get_or_import_image(const DmabufDesc& buf) noexcept {
        for (auto& entry : cache) {
            if (entry.occupied && entry.uid == buf.uid) {
                entry.last_used = ++use_counter;
                return &entry;
            }
        }
        if (buf.num_planes == 0 || !buf.planes[0].fd.valid() || device == VK_NULL_HANDLE ||
            (!has_dmabuf_ext && !has_ext_mem_fd)) {
            return nullptr;
        }

        UniqueFd dup_fd = buf.planes[0].fd.dup_cloexec();
        if (!dup_fd.valid()) {
            return nullptr;
        }

        const VkExternalMemoryHandleTypeFlagBits handle_type =
            has_dmabuf_ext ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
                           : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

        VkExternalMemoryImageCreateInfo ext_img_info{};
        ext_img_info.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        ext_img_info.handleTypes = static_cast<VkExternalMemoryHandleTypeFlags>(handle_type);

        VkImageCreateInfo img_info{};
        img_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        img_info.pNext = &ext_img_info;
        img_info.imageType = VK_IMAGE_TYPE_2D;
        img_info.format = drm_to_vk_format(buf.format);
        img_info.extent = {buf.width, buf.height, 1};
        img_info.mipLevels = 1;
        img_info.arrayLayers = 1;
        img_info.samples = VK_SAMPLE_COUNT_1_BIT;
        img_info.tiling = VK_IMAGE_TILING_LINEAR;
        img_info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        img_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        img_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkImage image = VK_NULL_HANDLE;
        VkResult res = vkCreateImage(device, &img_info, nullptr, &image);
        if (res != VK_SUCCESS) {
#ifdef __ANDROID__
            __android_log_print(ANDROID_LOG_WARN, "wayland_core",
                                "vkCreateImage failed: %d fmt=0x%x %ux%u",
                                static_cast<int>(res), buf.format, buf.width, buf.height);
#endif
            return nullptr;
        }

        VkMemoryRequirements mem_req{};
        vkGetImageMemoryRequirements(device, image, &mem_req);

        uint32_t mem_type = find_memory_type(mem_props, mem_req.memoryTypeBits, 0);
        if (mem_type == UINT32_MAX) {
            vkDestroyImage(device, image, nullptr);
            return nullptr;
        }

        VkDeviceSize alloc_size = mem_req.size;
        off_t fd_end = ::lseek(dup_fd.get(), 0, SEEK_END);
        if (fd_end > 0 && static_cast<VkDeviceSize>(fd_end) > alloc_size) {
            alloc_size = static_cast<VkDeviceSize>(fd_end);
        }

        int raw_fd = dup_fd.release();
        VkImportMemoryFdInfoKHR import_info{};
        import_info.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
        import_info.handleType = handle_type;
        import_info.fd = raw_fd;

        VkMemoryDedicatedAllocateInfo ded_info{};
        ded_info.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        ded_info.pNext = &import_info;
        ded_info.image = image;

        VkMemoryAllocateInfo alloc_info{};
        alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc_info.pNext = &ded_info;
        alloc_info.allocationSize = alloc_size;
        alloc_info.memoryTypeIndex = mem_type;

        VkDeviceMemory memory = VK_NULL_HANDLE;
        res = vkAllocateMemory(device, &alloc_info, nullptr, &memory);
        if (res != VK_SUCCESS) {
#ifdef __ANDROID__
            __android_log_print(ANDROID_LOG_WARN, "wayland_core",
                                "vkAllocateMemory(dma_buf) failed: %d size=%llu",
                                static_cast<int>(res),
                                static_cast<unsigned long long>(alloc_size));
#endif
            vkDestroyImage(device, image, nullptr);
            ::close(raw_fd);
            return nullptr;
        }

        res = vkBindImageMemory(device, image, memory, 0);
        if (res != VK_SUCCESS) {
            vkFreeMemory(device, memory, nullptr);
            vkDestroyImage(device, image, nullptr);
            return nullptr;
        }

        VkImageCacheEntry* victim = &cache[0];
        for (auto& entry : cache) {
            if (!entry.occupied) {
                victim = &entry;
                break;
            }
            if (entry.last_used < victim->last_used) {
                victim = &entry;
            }
        }
        if (victim->occupied) {
            if (victim->image != VK_NULL_HANDLE) {
                vkDestroyImage(device, victim->image, nullptr);
            }
            if (victim->memory != VK_NULL_HANDLE) {
                vkFreeMemory(device, victim->memory, nullptr);
            }
        }
        victim->uid = buf.uid;
        victim->last_used = ++use_counter;
        victim->image = image;
        victim->memory = memory;
        victim->width = buf.width;
        victim->height = buf.height;
        victim->occupied = true;
        return victim;
    }
};

EglRenderer::~EglRenderer() noexcept {
    if (impl_ != nullptr) {
        purge_all_images();
        impl_->destroy_swapchain();
        if (impl_->device != VK_NULL_HANDLE) {
            if (impl_->staging_buf != VK_NULL_HANDLE) {
                vkDestroyBuffer(impl_->device, impl_->staging_buf, nullptr);
            }
            if (impl_->staging_mem != VK_NULL_HANDLE) {
                vkFreeMemory(impl_->device, impl_->staging_mem, nullptr);
            }
            if (impl_->render_done_sem != VK_NULL_HANDLE) {
                vkDestroySemaphore(impl_->device, impl_->render_done_sem, nullptr);
            }
            if (impl_->img_avail_sem != VK_NULL_HANDLE) {
                vkDestroySemaphore(impl_->device, impl_->img_avail_sem, nullptr);
            }
            if (impl_->fence != VK_NULL_HANDLE) {
                vkDestroyFence(impl_->device, impl_->fence, nullptr);
            }
            if (impl_->cmd_pool != VK_NULL_HANDLE) {
                vkDestroyCommandPool(impl_->device, impl_->cmd_pool, nullptr);
            }
            vkDestroyDevice(impl_->device, nullptr);
        }
        if (impl_->instance != VK_NULL_HANDLE) {
            vkDestroyInstance(impl_->instance, nullptr);
        }
        delete impl_;
        impl_ = nullptr;
    }
}

bool EglRenderer::init_display() noexcept {
    auto* impl = new (std::nothrow) Impl();
    if (impl == nullptr) {
        return false;
    }

    VkApplicationInfo app_info{};
    app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info.pApplicationName = "wayland_core";
    app_info.apiVersion = VK_API_VERSION_1_1;

    uint32_t inst_ext_count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &inst_ext_count, nullptr);
    std::vector<VkExtensionProperties> avail_inst_exts(inst_ext_count);
    if (inst_ext_count > 0) {
        vkEnumerateInstanceExtensionProperties(nullptr, &inst_ext_count, avail_inst_exts.data());
    }
    auto has_inst_ext = [&](const char* name) noexcept {
        for (const auto& e : avail_inst_exts) {
            if (std::strcmp(e.extensionName, name) == 0) {
                return true;
            }
        }
        return false;
    };

    std::vector<const char*> inst_exts;
    inst_exts.push_back(VK_KHR_SURFACE_EXTENSION_NAME);
#ifdef __ANDROID__
    inst_exts.push_back(VK_KHR_ANDROID_SURFACE_EXTENSION_NAME);
#endif
    if (has_inst_ext(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME)) {
        inst_exts.push_back(VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME);
        impl->has_swapchain_colorspace = true;
    }

    VkInstanceCreateInfo inst_info{};
    inst_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    inst_info.pApplicationInfo = &app_info;
    inst_info.enabledExtensionCount = static_cast<uint32_t>(inst_exts.size());
    inst_info.ppEnabledExtensionNames = inst_exts.data();

    VkResult res_inst = vkCreateInstance(&inst_info, nullptr, &impl->instance);
    if (res_inst != VK_SUCCESS) {
        vk_log("vkCreateInstance failed: %d", static_cast<int>(res_inst));
        delete impl;
        return false;
    }

    uint32_t gpu_count = 0;
    vkEnumeratePhysicalDevices(impl->instance, &gpu_count, nullptr);
    if (gpu_count == 0) {
        vkDestroyInstance(impl->instance, nullptr);
        delete impl;
        return false;
    }
    std::vector<VkPhysicalDevice> gpus(gpu_count);
    vkEnumeratePhysicalDevices(impl->instance, &gpu_count, gpus.data());
    impl->physical_device = gpus[0];
    vkGetPhysicalDeviceMemoryProperties(impl->physical_device, &impl->mem_props);

    uint32_t qf_count = 0;
    vkGetPhysicalDeviceQueueFamilyProperties(impl->physical_device, &qf_count, nullptr);
    std::vector<VkQueueFamilyProperties> qfs(qf_count);
    vkGetPhysicalDeviceQueueFamilyProperties(impl->physical_device, &qf_count, qfs.data());
    impl->queue_family = 0;
    for (uint32_t i = 0; i < qf_count; ++i) {
        if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0) {
            impl->queue_family = i;
            break;
        }
    }

    float q_prio = 1.0f;
    VkDeviceQueueCreateInfo q_info{};
    q_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    q_info.queueFamilyIndex = impl->queue_family;
    q_info.queueCount = 1;
    q_info.pQueuePriorities = &q_prio;

    uint32_t dev_ext_count = 0;
    vkEnumerateDeviceExtensionProperties(impl->physical_device, nullptr, &dev_ext_count, nullptr);
    std::vector<VkExtensionProperties> avail_dev_exts(dev_ext_count);
    if (dev_ext_count > 0) {
        vkEnumerateDeviceExtensionProperties(
            impl->physical_device, nullptr, &dev_ext_count, avail_dev_exts.data());
    }
    auto has_dev_ext = [&](const char* name) noexcept {
        for (const auto& e : avail_dev_exts) {
            if (std::strcmp(e.extensionName, name) == 0) {
                return true;
            }
        }
        return false;
    };

    std::vector<const char*> dev_exts;
    dev_exts.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
    if (has_dev_ext(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)) {
        dev_exts.push_back(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
        impl->has_ext_mem_fd = true;
    }
    if (has_dev_ext(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)) {
        dev_exts.push_back(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
        impl->has_dmabuf_ext = true;
    }

    VkDeviceCreateInfo dev_info{};
    dev_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dev_info.queueCreateInfoCount = 1;
    dev_info.pQueueCreateInfos = &q_info;
    dev_info.enabledExtensionCount = static_cast<uint32_t>(dev_exts.size());
    dev_info.ppEnabledExtensionNames = dev_exts.data();

    VkResult res_dev = vkCreateDevice(impl->physical_device, &dev_info, nullptr, &impl->device);
    if (res_dev != VK_SUCCESS) {
        vk_log("vkCreateDevice failed: %d", static_cast<int>(res_dev));
        vkDestroyInstance(impl->instance, nullptr);
        delete impl;
        return false;
    }
    vkGetDeviceQueue(impl->device, impl->queue_family, 0, &impl->queue);

    VkCommandPoolCreateInfo pool_info{};
    pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pool_info.queueFamilyIndex = impl->queue_family;
    if (vkCreateCommandPool(impl->device, &pool_info, nullptr, &impl->cmd_pool) != VK_SUCCESS) {
        impl_ = impl;
        return false;
    }

    VkCommandBufferAllocateInfo cb_info{};
    cb_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cb_info.commandPool = impl->cmd_pool;
    cb_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cb_info.commandBufferCount = 1;
    vkAllocateCommandBuffers(impl->device, &cb_info, &impl->cmd_buf);

    VkFenceCreateInfo fence_info{};
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    vkCreateFence(impl->device, &fence_info, nullptr, &impl->fence);

    VkSemaphoreCreateInfo sem_info{};
    sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    vkCreateSemaphore(impl->device, &sem_info, nullptr, &impl->img_avail_sem);
    vkCreateSemaphore(impl->device, &sem_info, nullptr, &impl->render_done_sem);

    impl_ = impl;
    vk_log("init_display OK");
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "wayland_core", "vk init_display OK");
#endif
    return true;
}

std::vector<FormatModifier> EglRenderer::query_dmabuf_formats() const noexcept {
    std::vector<FormatModifier> out;
    out.push_back(FormatModifier{0x34324241u, 0ULL});  // ABGR8888
    out.push_back(FormatModifier{0x34324258u, 0ULL});  // XBGR8888
    out.push_back(FormatModifier{0x34325241u, 0ULL});  // ARGB8888
    out.push_back(FormatModifier{0x34325258u, 0ULL});  // XRGB8888
    return out;
}

wc_status_t EglRenderer::set_window(ANativeWindow* window,
                                    uint32_t width,
                                    uint32_t height) noexcept {
    vk_log("set_window(%p, %u, %u)", static_cast<void*>(window), width, height);
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE) {
        vk_log("set_window: no device");
        return window == nullptr ? WC_OK : WC_ERR_EGL;
    }
    impl_->destroy_swapchain();
    if (window == nullptr) {
        return WC_OK;
    }

#ifdef __ANDROID__
    VkAndroidSurfaceCreateInfoKHR surf_info{};
    surf_info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    surf_info.window = window;
    VkResult surf_res = vkCreateAndroidSurfaceKHR(impl_->instance, &surf_info, nullptr, &impl_->surface);
    if (surf_res != VK_SUCCESS) {
        vk_log("vkCreateAndroidSurfaceKHR failed: %d", static_cast<int>(surf_res));
        __android_log_print(ANDROID_LOG_WARN, "wayland_core", "vkCreateAndroidSurfaceKHR failed: %d", static_cast<int>(surf_res));
        return WC_ERR_EGL;
    }
#endif

    VkSurfaceCapabilitiesKHR caps{};
    vkGetPhysicalDeviceSurfaceCapabilitiesKHR(impl_->physical_device, impl_->surface, &caps);
    uint32_t img_count = caps.minImageCount + 1;
    if (caps.maxImageCount > 0 && img_count > caps.maxImageCount) {
        img_count = caps.maxImageCount;
    }

    impl_->swapchain_width = width > 0 ? width : caps.currentExtent.width;
    impl_->swapchain_height = height > 0 ? height : caps.currentExtent.height;

    VkFormat chosen_fmt = VK_FORMAT_R8G8B8A8_UNORM;
    VkColorSpaceKHR chosen_cs = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
#ifdef __ANDROID__
    const int32_t win_fmt = ANativeWindow_getFormat(window);
    if (win_fmt == AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM && impl_->has_swapchain_colorspace) {
        uint32_t fmt_cnt = 0;
        vkGetPhysicalDeviceSurfaceFormatsKHR(impl_->physical_device, impl_->surface, &fmt_cnt, nullptr);
        std::vector<VkSurfaceFormatKHR> surf_fmts(fmt_cnt);
        if (fmt_cnt > 0) {
            vkGetPhysicalDeviceSurfaceFormatsKHR(
                impl_->physical_device, impl_->surface, &fmt_cnt, surf_fmts.data());
        }
        for (const auto& sf : surf_fmts) {
            if (sf.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 &&
                sf.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT) {
                chosen_fmt = sf.format;
                chosen_cs = sf.colorSpace;
                break;
            }
        }
    }
#endif

    VkSwapchainCreateInfoKHR sc_info{};
    sc_info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sc_info.surface = impl_->surface;
    sc_info.minImageCount = img_count;
    sc_info.imageFormat = chosen_fmt;
    sc_info.imageColorSpace = chosen_cs;
    sc_info.imageExtent = {impl_->swapchain_width, impl_->swapchain_height};
    sc_info.imageArrayLayers = 1;
    sc_info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sc_info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sc_info.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
    sc_info.compositeAlpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    sc_info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
    sc_info.clipped = VK_TRUE;

    VkResult sc_res = vkCreateSwapchainKHR(impl_->device, &sc_info, nullptr, &impl_->swapchain);
    if (sc_res != VK_SUCCESS) {
        vk_log("vkCreateSwapchainKHR failed: %d", static_cast<int>(sc_res));
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_WARN, "wayland_core", "vkCreateSwapchainKHR failed: %d", static_cast<int>(sc_res));
#endif
        impl_->destroy_swapchain();
        return WC_ERR_EGL;
    }

    uint32_t actual_count = 0;
    vkGetSwapchainImagesKHR(impl_->device, impl_->swapchain, &actual_count, nullptr);
    impl_->swapchain_images.resize(actual_count);
    vkGetSwapchainImagesKHR(impl_->device, impl_->swapchain, &actual_count, impl_->swapchain_images.data());
    vk_log("set_window OK %ux%u imgs=%u", impl_->swapchain_width, impl_->swapchain_height, actual_count);
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "wayland_core", "vk set_window OK %ux%u imgs=%u",
                        impl_->swapchain_width, impl_->swapchain_height, actual_count);
#endif
    return WC_OK;
}

bool EglRenderer::render_frame(const DmabufDesc& buf,
                               int32_t /*damage_x*/,
                               int32_t /*damage_y*/,
                               int32_t /*damage_w*/,
                               int32_t /*damage_h*/,
                               bool /*full_damage*/,
                               UniqueFd& out_release_fence) noexcept {
    out_release_fence.reset();
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE ||
        impl_->swapchain == VK_NULL_HANDLE) {
        return false;
    }

    VkImageCacheEntry* src = impl_->get_or_import_image(buf);
    if (src == nullptr) {
        return false;
    }

    vkWaitForFences(impl_->device, 1, &impl_->fence, VK_TRUE, UINT64_MAX);
    vkResetFences(impl_->device, 1, &impl_->fence);

    uint32_t img_idx = 0;
    VkResult res = vkAcquireNextImageKHR(impl_->device, impl_->swapchain, UINT64_MAX,
                                         impl_->img_avail_sem, VK_NULL_HANDLE, &img_idx);
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
        return false;
    }

    VkImage dst = impl_->swapchain_images[img_idx];

    vkResetCommandBuffer(impl_->cmd_buf, 0);
    VkCommandBufferBeginInfo begin_info{};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(impl_->cmd_buf, &begin_info);

    VkImageMemoryBarrier barriers[2]{};
    barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[0].srcAccessMask = 0;
    barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    barriers[0].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    barriers[0].image = src->image;
    barriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    barriers[1].srcAccessMask = 0;
    barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    barriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    barriers[1].image = dst;
    barriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    vkCmdPipelineBarrier(impl_->cmd_buf,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 2, barriers);

    if (src->width == impl_->swapchain_width && src->height == impl_->swapchain_height) {
        VkImageCopy copy{};
        copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        copy.extent = {src->width, src->height, 1};
        vkCmdCopyImage(impl_->cmd_buf,
                       src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &copy);
    } else {
        VkImageBlit blit{};
        blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.srcOffsets[1] = {static_cast<int32_t>(src->width), static_cast<int32_t>(src->height), 1};
        blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        blit.dstOffsets[1] = {static_cast<int32_t>(impl_->swapchain_width),
                              static_cast<int32_t>(impl_->swapchain_height), 1};

        vkCmdBlitImage(impl_->cmd_buf,
                       src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &blit, VK_FILTER_NEAREST);
    }

    VkImageMemoryBarrier present_barrier{};
    present_barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    present_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    present_barrier.dstAccessMask = 0;
    present_barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    present_barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    present_barrier.image = dst;
    present_barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    vkCmdPipelineBarrier(impl_->cmd_buf,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &present_barrier);

    vkEndCommandBuffer(impl_->cmd_buf);

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit_info{};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.waitSemaphoreCount = 1;
    submit_info.pWaitSemaphores = &impl_->img_avail_sem;
    submit_info.pWaitDstStageMask = &wait_stage;
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &impl_->cmd_buf;
    submit_info.signalSemaphoreCount = 1;
    submit_info.pSignalSemaphores = &impl_->render_done_sem;

    if (vkQueueSubmit(impl_->queue, 1, &submit_info, impl_->fence) != VK_SUCCESS) {
        return false;
    }

    VkPresentInfoKHR present_info{};
    present_info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present_info.waitSemaphoreCount = 1;
    present_info.pWaitSemaphores = &impl_->render_done_sem;
    present_info.swapchainCount = 1;
    present_info.pSwapchains = &impl_->swapchain;
    present_info.pImageIndices = &img_idx;

    res = vkQueuePresentKHR(impl_->queue, &present_info);
    if ((impl_->vk_frames++ % 60u) == 0u || (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)) {
        vk_log("vk present res=%d (%ux%u)", static_cast<int>(res), src->width, src->height);
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_INFO, "wayland_core", "vk present res=%d (%ux%u)",
                            static_cast<int>(res), src->width, src->height);
#endif
    }
    return res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR;
}

bool EglRenderer::render_shm_frame(const uint8_t* data,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t stride,
                                   uint32_t format) noexcept {
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE ||
        impl_->swapchain == VK_NULL_HANDLE || data == nullptr ||
        width == 0 || height == 0 || stride < width * 4u) {
        return false;
    }

    uint32_t copy_w = std::min(width, impl_->swapchain_width);
    uint32_t copy_h = std::min(height, impl_->swapchain_height);
    VkDeviceSize needed = static_cast<VkDeviceSize>(copy_w) * copy_h * 4u;

    if (impl_->staging_buf == VK_NULL_HANDLE || impl_->staging_size < needed) {
        vkDeviceWaitIdle(impl_->device);
        if (impl_->staging_buf != VK_NULL_HANDLE) {
            vkDestroyBuffer(impl_->device, impl_->staging_buf, nullptr);
            impl_->staging_buf = VK_NULL_HANDLE;
        }
        if (impl_->staging_mem != VK_NULL_HANDLE) {
            vkFreeMemory(impl_->device, impl_->staging_mem, nullptr);
            impl_->staging_mem = VK_NULL_HANDLE;
        }

        VkBufferCreateInfo buf_info{};
        buf_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        buf_info.size = needed;
        buf_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        buf_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(impl_->device, &buf_info, nullptr, &impl_->staging_buf) != VK_SUCCESS) {
            return false;
        }

        VkMemoryRequirements mem_req{};
        vkGetBufferMemoryRequirements(impl_->device, impl_->staging_buf, &mem_req);
        uint32_t mem_type = find_memory_type(
            impl_->mem_props, mem_req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mem_type == UINT32_MAX) {
            vkDestroyBuffer(impl_->device, impl_->staging_buf, nullptr);
            impl_->staging_buf = VK_NULL_HANDLE;
            return false;
        }

        VkMemoryAllocateInfo alloc_info{};
        alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc_info.allocationSize = mem_req.size;
        alloc_info.memoryTypeIndex = mem_type;
        if (vkAllocateMemory(impl_->device, &alloc_info, nullptr, &impl_->staging_mem) != VK_SUCCESS) {
            vkDestroyBuffer(impl_->device, impl_->staging_buf, nullptr);
            impl_->staging_buf = VK_NULL_HANDLE;
            return false;
        }
        vkBindBufferMemory(impl_->device, impl_->staging_buf, impl_->staging_mem, 0);
        impl_->staging_size = needed;
    }

    void* mapped = nullptr;
    if (vkMapMemory(impl_->device, impl_->staging_mem, 0, needed, 0, &mapped) != VK_SUCCESS ||
        mapped == nullptr) {
        return false;
    }

    // WL_SHM_FORMAT_ARGB8888 (0) and WL_SHM_FORMAT_XRGB8888 (1) are BGRA in little-endian memory;
    // swapchain is VK_FORMAT_R8G8B8A8_UNORM (RGBA in memory).
    const bool is_bgra = (format == 0u || format == 1u);
    const bool force_opaque = (format == 1u);
    auto* dst_bytes = static_cast<uint8_t*>(mapped);
    for (uint32_t y = 0; y < copy_h; ++y) {
        const uint8_t* src_row = data + static_cast<size_t>(y) * stride;
        uint8_t* dst_row = dst_bytes + static_cast<size_t>(y) * copy_w * 4u;
        if (!is_bgra) {
            std::memcpy(dst_row, src_row, static_cast<size_t>(copy_w) * 4u);
        } else {
            for (uint32_t x = 0; x < copy_w; ++x) {
                const uint8_t* s = src_row + static_cast<size_t>(x) * 4u;
                uint8_t* d = dst_row + static_cast<size_t>(x) * 4u;
                d[0] = s[2];
                d[1] = s[1];
                d[2] = s[0];
                d[3] = force_opaque ? 0xFFu : s[3];
            }
        }
    }
    vkUnmapMemory(impl_->device, impl_->staging_mem);

    vkWaitForFences(impl_->device, 1, &impl_->fence, VK_TRUE, UINT64_MAX);
    vkResetFences(impl_->device, 1, &impl_->fence);

    uint32_t img_idx = 0;
    VkResult res = vkAcquireNextImageKHR(impl_->device, impl_->swapchain, UINT64_MAX,
                                         impl_->img_avail_sem, VK_NULL_HANDLE, &img_idx);
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
        return false;
    }

    VkImage dst = impl_->swapchain_images[img_idx];
    vkResetCommandBuffer(impl_->cmd_buf, 0);
    VkCommandBufferBeginInfo begin_info{};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(impl_->cmd_buf, &begin_info);

    VkImageMemoryBarrier to_dst{};
    to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_dst.srcAccessMask = 0;
    to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_dst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_dst.image = dst;
    to_dst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(impl_->cmd_buf,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &to_dst);

    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {copy_w, copy_h, 1};
    vkCmdCopyBufferToImage(impl_->cmd_buf, impl_->staging_buf, dst,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    VkImageMemoryBarrier to_present{};
    to_present.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_present.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_present.dstAccessMask = 0;
    to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    to_present.image = dst;
    to_present.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(impl_->cmd_buf,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &to_present);

    vkEndCommandBuffer(impl_->cmd_buf);

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit_info{};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.waitSemaphoreCount = 1;
    submit_info.pWaitSemaphores = &impl_->img_avail_sem;
    submit_info.pWaitDstStageMask = &wait_stage;
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &impl_->cmd_buf;
    submit_info.signalSemaphoreCount = 1;
    submit_info.pSignalSemaphores = &impl_->render_done_sem;
    if (vkQueueSubmit(impl_->queue, 1, &submit_info, impl_->fence) != VK_SUCCESS) {
        return false;
    }

    VkPresentInfoKHR present_info{};
    present_info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present_info.waitSemaphoreCount = 1;
    present_info.pWaitSemaphores = &impl_->render_done_sem;
    present_info.swapchainCount = 1;
    present_info.pSwapchains = &impl_->swapchain;
    present_info.pImageIndices = &img_idx;
    res = vkQueuePresentKHR(impl_->queue, &present_info);

    if ((impl_->shm_frames++ % 60u) == 0u || (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)) {
        vk_log("shm present res=%d (%ux%u fmt=%u)", static_cast<int>(res), copy_w, copy_h, format);
    }
    return res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR;
}

void EglRenderer::purge_buffer_uid(uint64_t uid) noexcept {
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE) {
        return;
    }
    vkDeviceWaitIdle(impl_->device);
    for (auto& entry : impl_->cache) {
        if (entry.occupied && entry.uid == uid) {
            if (entry.image != VK_NULL_HANDLE) {
                vkDestroyImage(impl_->device, entry.image, nullptr);
            }
            if (entry.memory != VK_NULL_HANDLE) {
                vkFreeMemory(impl_->device, entry.memory, nullptr);
            }
            entry.image = VK_NULL_HANDLE;
            entry.memory = VK_NULL_HANDLE;
            entry.occupied = false;
            entry.uid = 0;
        }
    }
}

void EglRenderer::purge_all_images() noexcept {
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE) {
        return;
    }
    vkDeviceWaitIdle(impl_->device);
    for (auto& entry : impl_->cache) {
        if (entry.occupied) {
            if (entry.image != VK_NULL_HANDLE) {
                vkDestroyImage(impl_->device, entry.image, nullptr);
            }
            if (entry.memory != VK_NULL_HANDLE) {
                vkFreeMemory(impl_->device, entry.memory, nullptr);
            }
            entry.image = VK_NULL_HANDLE;
            entry.memory = VK_NULL_HANDLE;
            entry.occupied = false;
            entry.uid = 0;
        }
    }
}

}  // namespace wc

#else  // !WC_ENABLE_VULKAN

namespace wc {
struct EglRenderer::Impl {};
EglRenderer::~EglRenderer() noexcept {
    delete impl_;
    impl_ = nullptr;
}
bool EglRenderer::init_display() noexcept { return false; }
std::vector<FormatModifier> EglRenderer::query_dmabuf_formats() const noexcept { return {}; }
wc_status_t EglRenderer::set_window(ANativeWindow* window, uint32_t, uint32_t) noexcept {
    return window == nullptr ? WC_OK : WC_ERR_EGL;
}
bool EglRenderer::render_frame(const DmabufDesc&, int32_t, int32_t, int32_t, int32_t, bool,
                               UniqueFd& out_release_fence) noexcept {
    out_release_fence.reset();
    return false;
}
bool EglRenderer::render_shm_frame(const uint8_t*, uint32_t, uint32_t, uint32_t, uint32_t) noexcept {
    return false;
}
void EglRenderer::purge_buffer_uid(uint64_t) noexcept {}
void EglRenderer::purge_all_images() noexcept {}
}  // namespace wc

#endif  // WC_ENABLE_VULKAN
