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
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#if __has_include(<linux/dma-buf.h>)
#include <linux/dma-buf.h>
#define WC_HAVE_LINUX_DMABUF_SYNC 1
#else
#define WC_HAVE_LINUX_DMABUF_SYNC 0
#endif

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
constexpr size_t kExportPoolCapacity = 16;
constexpr uint64_t kMaxExportBytes = 128ULL * 1024ULL * 1024ULL;

enum class CacheEntryKind : uint8_t {
    kNone = 0,
    kPoolBuffer = 1,
    kImportedImage = 2,
    kMmapFallback = 3,
};

struct ExportedBufferSlot {
    bool occupied{false};
    dev_t st_dev{0};
    ino_t st_ino{0};
    uint64_t last_used{0};
    VkDeviceSize size{0};
    VkBuffer buffer{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
};

struct VkImageCacheEntry {
    uint64_t uid{0};
    uint64_t last_used{0};
    CacheEntryKind kind{CacheEntryKind::kNone};
    size_t pool_index{0};
    VkImage image{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    VkFormat format{VK_FORMAT_R8G8B8A8_UNORM};
    uint32_t width{0};
    uint32_t height{0};
    void* mmap_ptr{nullptr};
    size_t mmap_size{0};
    bool occupied{false};
};

VkFormat drm_to_vk_format(uint32_t drm_fmt) noexcept {
    switch (drm_fmt) {
        case 0x34324241u:  // DRM_FORMAT_ABGR8888 (RGBA in memory)
        case 0x34324258u:  // DRM_FORMAT_XBGR8888 (RGBX in memory)
            return VK_FORMAT_R8G8B8A8_UNORM;
        case 0x34325241u:  // DRM_FORMAT_ARGB8888 (BGRA in memory)
        case 0x34325258u:  // DRM_FORMAT_XRGB8888 (BGRX in memory)
            return VK_FORMAT_B8G8R8A8_UNORM;
        case 0x30334241u:  // DRM_FORMAT_ABGR2101010
        case 0x30334258u:  // DRM_FORMAT_XBGR2101010
            return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case 0x30335241u:  // DRM_FORMAT_ARGB2101010
        case 0x30335258u:  // DRM_FORMAT_XRGB2101010
            return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
        default:
            return VK_FORMAT_UNDEFINED;
    }
}

uint32_t find_memory_type(const VkPhysicalDeviceMemoryProperties& mem_props,
                          uint32_t type_filter,
                          VkMemoryPropertyFlags properties) noexcept {
    for (uint32_t i = 0; i < mem_props.memoryTypeCount; ++i) {
        if ((type_filter & (1u << i)) != 0u &&
            (mem_props.memoryTypes[i].propertyFlags & properties) == properties) {
            return i;
        }
    }
    return UINT32_MAX;
}

void dmabuf_sync_read(int fd, bool start) noexcept {
#if WC_HAVE_LINUX_DMABUF_SYNC
    struct dma_buf_sync sync_arg{};
    sync_arg.flags = (start ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END) | DMA_BUF_SYNC_READ;
    (void)::ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync_arg);
#else
    (void)fd;
    (void)start;
#endif
}

}  // namespace

struct EglRenderer::Impl {
    VkInstance instance{VK_NULL_HANDLE};
    VkPhysicalDevice physical_device{VK_NULL_HANDLE};
    VkDevice device{VK_NULL_HANDLE};
    VkQueue queue{VK_NULL_HANDLE};
    uint32_t queue_family{0};
    VkPhysicalDeviceMemoryProperties mem_props{};

    ANativeWindow* current_window{nullptr};
    VkSurfaceKHR surface{VK_NULL_HANDLE};
    VkSwapchainKHR swapchain{VK_NULL_HANDLE};
    VkFormat swapchain_format{VK_FORMAT_R8G8B8A8_UNORM};
    VkColorSpaceKHR swapchain_colorspace{VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    std::vector<VkImage> swapchain_images{};
    uint32_t swapchain_width{0};
    uint32_t swapchain_height{0};
    uint32_t desired_width{0};
    uint32_t desired_height{0};
    bool swapchain_dirty{false};

    VkCommandPool cmd_pool{VK_NULL_HANDLE};
    VkCommandBuffer cmd_buf{VK_NULL_HANDLE};
    VkFence fence{VK_NULL_HANDLE};
    VkSemaphore img_avail_sem{VK_NULL_HANDLE};
    VkSemaphore render_done_sem{VK_NULL_HANDLE};

    VkBuffer staging_buf{VK_NULL_HANDLE};
    VkDeviceMemory staging_mem{VK_NULL_HANDLE};
    void* staging_mapped{nullptr};
    VkDeviceSize staging_size{0};

    bool has_swapchain_colorspace{false};
    bool has_ext_mem_fd{false};
    bool has_dmabuf_ext{false};
    bool has_ext_fence_fd{false};
    bool fence_exportable{false};
    PFN_vkGetMemoryFdKHR get_memory_fd{nullptr};
    PFN_vkGetFenceFdKHR get_fence_fd{nullptr};

    uint32_t vk_frames{0};
    uint32_t shm_frames{0};

    std::array<VkImageCacheEntry, kImageCacheCapacity> cache{};
    std::array<ExportedBufferSlot, kExportPoolCapacity> export_pool{};
    uint64_t use_counter{0};

    void destroy_swapchain_only() noexcept {
        if (device != VK_NULL_HANDLE && swapchain != VK_NULL_HANDLE) {
            vkDeviceWaitIdle(device);
            vkDestroySwapchainKHR(device, swapchain, nullptr);
            swapchain = VK_NULL_HANDLE;
        }
        swapchain_images.clear();
    }

    void destroy_swapchain() noexcept {
        destroy_swapchain_only();
        if (instance != VK_NULL_HANDLE && surface != VK_NULL_HANDLE) {
            vkDestroySurfaceKHR(instance, surface, nullptr);
            surface = VK_NULL_HANDLE;
        }
        current_window = nullptr;
        swapchain_dirty = false;
    }

    bool build_swapchain(uint32_t req_width, uint32_t req_height) noexcept {
        if (device == VK_NULL_HANDLE || surface == VK_NULL_HANDLE) {
            return false;
        }
        VkSurfaceCapabilitiesKHR caps{};
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device, surface, &caps) !=
            VK_SUCCESS) {
            return false;
        }
        uint32_t img_count = caps.minImageCount + 1u;
        if (caps.maxImageCount > 0u && img_count > caps.maxImageCount) {
            img_count = caps.maxImageCount;
        }

        uint32_t w = req_width > 0u ? req_width : caps.currentExtent.width;
        uint32_t h = req_height > 0u ? req_height : caps.currentExtent.height;
        if (caps.currentExtent.width != UINT32_MAX && caps.currentExtent.width > 0u &&
            req_width == 0u) {
            w = caps.currentExtent.width;
            h = caps.currentExtent.height;
        }
        w = std::clamp(w, caps.minImageExtent.width, caps.maxImageExtent.width);
        h = std::clamp(h, caps.minImageExtent.height, caps.maxImageExtent.height);
        if (w == 0u || h == 0u) {
            return false;
        }

        VkFormat chosen_fmt = VK_FORMAT_R8G8B8A8_UNORM;
        VkColorSpaceKHR chosen_cs = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
#ifdef __ANDROID__
        if (current_window != nullptr) {
            const int32_t win_fmt = ANativeWindow_getFormat(current_window);
            if (win_fmt == AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM && has_swapchain_colorspace) {
                uint32_t fmt_cnt = 0;
                vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device, surface, &fmt_cnt, nullptr);
                std::vector<VkSurfaceFormatKHR> surf_fmts(fmt_cnt);
                if (fmt_cnt > 0u) {
                    vkGetPhysicalDeviceSurfaceFormatsKHR(
                        physical_device, surface, &fmt_cnt, surf_fmts.data());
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
        }
#endif

        VkCompositeAlphaFlagBitsKHR comp_alpha = VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
        if ((caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) != 0u) {
            comp_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        }

        VkSwapchainKHR old_sc = swapchain;
        VkSwapchainCreateInfoKHR sc_info{};
        sc_info.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
        sc_info.surface = surface;
        sc_info.minImageCount = img_count;
        sc_info.imageFormat = chosen_fmt;
        sc_info.imageColorSpace = chosen_cs;
        sc_info.imageExtent = {w, h};
        sc_info.imageArrayLayers = 1;
        sc_info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        sc_info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        sc_info.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
        sc_info.compositeAlpha = comp_alpha;
        sc_info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
        sc_info.clipped = VK_TRUE;
        sc_info.oldSwapchain = old_sc;

        VkSwapchainKHR new_sc = VK_NULL_HANDLE;
        VkResult sc_res = vkCreateSwapchainKHR(device, &sc_info, nullptr, &new_sc);
        if (sc_res != VK_SUCCESS) {
            vk_log("vkCreateSwapchainKHR failed: %d", static_cast<int>(sc_res));
#ifdef __ANDROID__
            __android_log_print(ANDROID_LOG_WARN, "wayland_core",
                                "vkCreateSwapchainKHR failed: %d", static_cast<int>(sc_res));
#endif
            return false;
        }

        if (old_sc != VK_NULL_HANDLE) {
            vkDeviceWaitIdle(device);
            vkDestroySwapchainKHR(device, old_sc, nullptr);
        }
        swapchain = new_sc;
        swapchain_format = chosen_fmt;
        swapchain_colorspace = chosen_cs;
        swapchain_width = w;
        swapchain_height = h;
        swapchain_dirty = false;

        uint32_t actual_count = 0;
        vkGetSwapchainImagesKHR(device, swapchain, &actual_count, nullptr);
        swapchain_images.resize(actual_count);
        vkGetSwapchainImagesKHR(device, swapchain, &actual_count, swapchain_images.data());
        vk_log("build_swapchain OK %ux%u fmt=%d imgs=%u",
               swapchain_width, swapchain_height, static_cast<int>(chosen_fmt), actual_count);
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_INFO, "wayland_core",
                            "vk build_swapchain OK %ux%u fmt=%d cs=%d imgs=%u",
                            swapchain_width, swapchain_height,
                            static_cast<int>(chosen_fmt), static_cast<int>(chosen_cs),
                            actual_count);
#endif
        return true;
    }

    bool ensure_staging_buffer(VkDeviceSize needed) noexcept {
        if (staging_buf != VK_NULL_HANDLE && staging_mapped != nullptr && staging_size >= needed) {
            return true;
        }
        vkDeviceWaitIdle(device);
        if (staging_mapped != nullptr && staging_mem != VK_NULL_HANDLE) {
            vkUnmapMemory(device, staging_mem);
            staging_mapped = nullptr;
        }
        if (staging_buf != VK_NULL_HANDLE) {
            vkDestroyBuffer(device, staging_buf, nullptr);
            staging_buf = VK_NULL_HANDLE;
        }
        if (staging_mem != VK_NULL_HANDLE) {
            vkFreeMemory(device, staging_mem, nullptr);
            staging_mem = VK_NULL_HANDLE;
        }
        staging_size = 0;

        VkBufferCreateInfo buf_info{};
        buf_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        buf_info.size = needed;
        buf_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        buf_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer(device, &buf_info, nullptr, &staging_buf) != VK_SUCCESS) {
            return false;
        }

        VkMemoryRequirements mem_req{};
        vkGetBufferMemoryRequirements(device, staging_buf, &mem_req);
        uint32_t mem_type = find_memory_type(
            mem_props, mem_req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (mem_type == UINT32_MAX) {
            vkDestroyBuffer(device, staging_buf, nullptr);
            staging_buf = VK_NULL_HANDLE;
            return false;
        }

        VkMemoryAllocateInfo alloc_info{};
        alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        alloc_info.allocationSize = mem_req.size;
        alloc_info.memoryTypeIndex = mem_type;
        if (vkAllocateMemory(device, &alloc_info, nullptr, &staging_mem) != VK_SUCCESS) {
            vkDestroyBuffer(device, staging_buf, nullptr);
            staging_buf = VK_NULL_HANDLE;
            return false;
        }
        if (vkBindBufferMemory(device, staging_buf, staging_mem, 0) != VK_SUCCESS ||
            vkMapMemory(device, staging_mem, 0, needed, 0, &staging_mapped) != VK_SUCCESS ||
            staging_mapped == nullptr) {
            vkFreeMemory(device, staging_mem, nullptr);
            staging_mem = VK_NULL_HANDLE;
            vkDestroyBuffer(device, staging_buf, nullptr);
            staging_buf = VK_NULL_HANDLE;
            staging_mapped = nullptr;
            return false;
        }
        staging_size = needed;
        return true;
    }

    bool create_device_local_image(uint32_t w,
                                   uint32_t h,
                                   VkFormat fmt,
                                   VkImage& out_img,
                                   VkDeviceMemory& out_mem) noexcept {
        out_img = VK_NULL_HANDLE;
        out_mem = VK_NULL_HANDLE;
        VkImageCreateInfo img_info{};
        img_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        img_info.imageType = VK_IMAGE_TYPE_2D;
        img_info.format = fmt;
        img_info.extent = {w, h, 1};
        img_info.mipLevels = 1;
        img_info.arrayLayers = 1;
        img_info.samples = VK_SAMPLE_COUNT_1_BIT;
        img_info.tiling = VK_IMAGE_TILING_OPTIMAL;
        img_info.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        img_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        img_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        if (vkCreateImage(device, &img_info, nullptr, &out_img) != VK_SUCCESS) {
            return false;
        }
        VkMemoryRequirements mr{};
        vkGetImageMemoryRequirements(device, out_img, &mr);
        uint32_t mt = find_memory_type(mem_props, mr.memoryTypeBits,
                                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (mt == UINT32_MAX) {
            mt = find_memory_type(mem_props, mr.memoryTypeBits, 0);
        }
        if (mt == UINT32_MAX) {
            vkDestroyImage(device, out_img, nullptr);
            out_img = VK_NULL_HANDLE;
            return false;
        }
        VkMemoryAllocateInfo mai{};
        mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        mai.allocationSize = mr.size;
        mai.memoryTypeIndex = mt;
        if (vkAllocateMemory(device, &mai, nullptr, &out_mem) != VK_SUCCESS) {
            vkDestroyImage(device, out_img, nullptr);
            out_img = VK_NULL_HANDLE;
            return false;
        }
        if (vkBindImageMemory(device, out_img, out_mem, 0) != VK_SUCCESS) {
            vkFreeMemory(device, out_mem, nullptr);
            vkDestroyImage(device, out_img, nullptr);
            out_mem = VK_NULL_HANDLE;
            out_img = VK_NULL_HANDLE;
            return false;
        }
        return true;
    }

    bool is_pool_slot_referenced(size_t pool_idx) const noexcept {
        for (const auto& entry : cache) {
            if (entry.occupied && entry.kind == CacheEntryKind::kPoolBuffer &&
                entry.pool_index == pool_idx) {
                return true;
            }
        }
        return false;
    }

    void destroy_export_slot(ExportedBufferSlot& slot) noexcept {
        if (!slot.occupied) {
            return;
        }
        if (slot.buffer != VK_NULL_HANDLE) {
            vkDestroyBuffer(device, slot.buffer, nullptr);
            slot.buffer = VK_NULL_HANDLE;
        }
        if (slot.memory != VK_NULL_HANDLE) {
            vkFreeMemory(device, slot.memory, nullptr);
            slot.memory = VK_NULL_HANDLE;
        }
        slot.occupied = false;
        slot.st_dev = 0;
        slot.st_ino = 0;
        slot.last_used = 0;
        slot.size = 0;
    }

    void destroy_cache_entry(VkImageCacheEntry& entry, bool release_unreferenced_pool) noexcept {
        if (!entry.occupied) {
            return;
        }
        const CacheEntryKind prev_kind = entry.kind;
        const size_t prev_pool_idx = entry.pool_index;

        if (entry.mmap_ptr != nullptr && entry.mmap_size > 0u) {
            (void)::munmap(entry.mmap_ptr, entry.mmap_size);
        }
        entry.mmap_ptr = nullptr;
        entry.mmap_size = 0;

        if (entry.image != VK_NULL_HANDLE) {
            vkDestroyImage(device, entry.image, nullptr);
            entry.image = VK_NULL_HANDLE;
        }
        if (entry.memory != VK_NULL_HANDLE) {
            vkFreeMemory(device, entry.memory, nullptr);
            entry.memory = VK_NULL_HANDLE;
        }
        entry.occupied = false;
        entry.uid = 0;
        entry.kind = CacheEntryKind::kNone;
        entry.pool_index = 0;

        if (release_unreferenced_pool && prev_kind == CacheEntryKind::kPoolBuffer &&
            prev_pool_idx < export_pool.size() && !is_pool_slot_referenced(prev_pool_idx)) {
            destroy_export_slot(export_pool[prev_pool_idx]);
        }
    }

    VkImageCacheEntry* alloc_victim_entry() noexcept {
        VkImageCacheEntry* victim = &cache[0];
        for (auto& entry : cache) {
            if (!entry.occupied) {
                return &entry;
            }
            if (entry.last_used < victim->last_used) {
                victim = &entry;
            }
        }
        vkDeviceWaitIdle(device);
        destroy_cache_entry(*victim, true);
        return victim;
    }

    VkImageCacheEntry* get_or_import_entry(const DmabufDesc& buf) noexcept {
        for (auto& entry : cache) {
            if (entry.occupied && entry.uid == buf.uid) {
                entry.last_used = ++use_counter;
                if (entry.kind == CacheEntryKind::kPoolBuffer &&
                    entry.pool_index < export_pool.size()) {
                    export_pool[entry.pool_index].last_used = entry.last_used;
                }
                return &entry;
            }
        }
        if (buf.num_planes == 0u || !buf.planes[0].fd.valid() || device == VK_NULL_HANDLE ||
            buf.width == 0u || buf.height == 0u || buf.planes[0].stride < buf.width * 4u) {
            return nullptr;
        }

        const VkFormat src_fmt = drm_to_vk_format(buf.format);
        if (src_fmt == VK_FORMAT_UNDEFINED) {
            return nullptr;
        }
        const VkDeviceSize required_span =
            static_cast<VkDeviceSize>(buf.planes[0].offset) +
            static_cast<VkDeviceSize>(buf.planes[0].stride) * (buf.height - 1u) +
            static_cast<VkDeviceSize>(buf.width) * 4u;

        // Tier 1: Match zero-copy Adreno OPAQUE_FD buffer exported from our pool
        struct stat st{};
        if (::fstat(buf.planes[0].fd.get(), &st) == 0) {
            for (size_t i = 0; i < export_pool.size(); ++i) {
                auto& slot = export_pool[i];
                if (slot.occupied && slot.st_dev == st.st_dev && slot.st_ino == st.st_ino &&
                    required_span <= slot.size) {
                    VkImage tmp_img = VK_NULL_HANDLE;
                    VkDeviceMemory tmp_mem = VK_NULL_HANDLE;
                    if (!create_device_local_image(buf.width, buf.height, src_fmt, tmp_img, tmp_mem)) {
                        return nullptr;
                    }
                    VkImageCacheEntry* victim = alloc_victim_entry();
                    victim->uid = buf.uid;
                    victim->last_used = ++use_counter;
                    victim->kind = CacheEntryKind::kPoolBuffer;
                    victim->pool_index = i;
                    victim->image = tmp_img;
                    victim->memory = tmp_mem;
                    victim->format = src_fmt;
                    victim->width = buf.width;
                    victim->height = buf.height;
                    victim->occupied = true;
                    slot.last_used = victim->last_used;
#ifdef __ANDROID__
                    __android_log_print(ANDROID_LOG_INFO, "wayland_core",
                                        "dmabuf uid=%llu matched ZERO-COPY pool[%zu] (%ux%u fmt=0x%x stride=%u)",
                                        static_cast<unsigned long long>(buf.uid), i,
                                        buf.width, buf.height, buf.format, buf.planes[0].stride);
#endif
                    return victim;
                }
            }
        }

        // Tier 2: Direct Vulkan external memory import (DMA_BUF_EXT or compatible OPAQUE_FD)
        if ((has_dmabuf_ext || has_ext_mem_fd) && buf.planes[0].offset == 0u &&
            buf.planes[0].stride == buf.width * 4u) {
            UniqueFd dup_fd = buf.planes[0].fd.dup_cloexec();
            if (dup_fd.valid()) {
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
                img_info.format = src_fmt;
                img_info.extent = {buf.width, buf.height, 1};
                img_info.mipLevels = 1;
                img_info.arrayLayers = 1;
                img_info.samples = VK_SAMPLE_COUNT_1_BIT;
                img_info.tiling = VK_IMAGE_TILING_LINEAR;
                img_info.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                img_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
                img_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

                VkImage image = VK_NULL_HANDLE;
                if (vkCreateImage(device, &img_info, nullptr, &image) == VK_SUCCESS) {
                    VkMemoryRequirements mem_req{};
                    vkGetImageMemoryRequirements(device, image, &mem_req);
                    uint32_t mem_type = find_memory_type(mem_props, mem_req.memoryTypeBits,
                                                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
                    if (mem_type == UINT32_MAX) {
                        mem_type = find_memory_type(mem_props, mem_req.memoryTypeBits, 0);
                    }
                    if (mem_type != UINT32_MAX) {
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
                        alloc_info.allocationSize = mem_req.size;
                        alloc_info.memoryTypeIndex = mem_type;

                        VkDeviceMemory memory = VK_NULL_HANDLE;
                        if (vkAllocateMemory(device, &alloc_info, nullptr, &memory) == VK_SUCCESS) {
                            if (vkBindImageMemory(device, image, memory, 0) == VK_SUCCESS) {
                                VkImageCacheEntry* victim = alloc_victim_entry();
                                victim->uid = buf.uid;
                                victim->last_used = ++use_counter;
                                victim->kind = CacheEntryKind::kImportedImage;
                                victim->image = image;
                                victim->memory = memory;
                                victim->format = src_fmt;
                                victim->width = buf.width;
                                victim->height = buf.height;
                                victim->occupied = true;
                                return victim;
                            }
                            vkFreeMemory(device, memory, nullptr);
                        } else {
                            ::close(raw_fd);
                        }
                    }
                    vkDestroyImage(device, image, nullptr);
                }
            }
        }

        // Tier 3: Universal persistent mmap + DMA_BUF_IOCTL_SYNC + GPU format/scale blit fallback
        const size_t map_len = static_cast<size_t>(required_span);
        void* ptr = ::mmap(nullptr, map_len, PROT_READ, MAP_SHARED, buf.planes[0].fd.get(), 0);
        if (ptr == MAP_FAILED || ptr == nullptr) {
#ifdef __ANDROID__
            __android_log_print(ANDROID_LOG_WARN, "wayland_core",
                                "dmabuf fallback mmap failed for uid=%llu (%ux%u)",
                                static_cast<unsigned long long>(buf.uid), buf.width, buf.height);
#endif
            return nullptr;
        }
        VkImage tmp_img = VK_NULL_HANDLE;
        VkDeviceMemory tmp_mem = VK_NULL_HANDLE;
        if (!create_device_local_image(buf.width, buf.height, src_fmt, tmp_img, tmp_mem)) {
            (void)::munmap(ptr, map_len);
            return nullptr;
        }
        VkImageCacheEntry* victim = alloc_victim_entry();
        victim->uid = buf.uid;
        victim->last_used = ++use_counter;
        victim->kind = CacheEntryKind::kMmapFallback;
        victim->image = tmp_img;
        victim->memory = tmp_mem;
        victim->format = src_fmt;
        victim->width = buf.width;
        victim->height = buf.height;
        victim->mmap_ptr = ptr;
        victim->mmap_size = map_len;
        victim->occupied = true;
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_INFO, "wayland_core",
                            "dmabuf uid=%llu using persistent-mmap GPU blit (%ux%u fmt=0x%x stride=%u)",
                            static_cast<unsigned long long>(buf.uid),
                            buf.width, buf.height, buf.format, buf.planes[0].stride);
#endif
        return victim;
    }

    void export_release_fence_if_supported(UniqueFd& out_release_fence) noexcept {
        if (!fence_exportable || get_fence_fd == nullptr || fence == VK_NULL_HANDLE) {
            return;
        }
        VkFenceGetFdInfoKHR fg_info{};
        fg_info.sType = VK_STRUCTURE_TYPE_FENCE_GET_FD_INFO_KHR;
        fg_info.fence = fence;
        fg_info.handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT;
        int sync_fd = -1;
        if (get_fence_fd(device, &fg_info, &sync_fd) == VK_SUCCESS && sync_fd >= 0) {
            out_release_fence.reset(sync_fd);
        }
    }
};

EglRenderer::~EglRenderer() noexcept {
    if (impl_ != nullptr) {
        purge_all_images();
        impl_->destroy_swapchain();
        if (impl_->device != VK_NULL_HANDLE) {
            if (impl_->staging_mapped != nullptr && impl_->staging_mem != VK_NULL_HANDLE) {
                vkUnmapMemory(impl_->device, impl_->staging_mem);
                impl_->staging_mapped = nullptr;
            }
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
    if (inst_ext_count > 0u) {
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
    if (gpu_count == 0u) {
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
        if ((qfs[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) != 0u) {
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
    if (dev_ext_count > 0u) {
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
    if (has_dev_ext(VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME)) {
        dev_exts.push_back(VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME);
    }
    if (has_dev_ext(VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME)) {
        dev_exts.push_back(VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME);
    }
    if (has_dev_ext(VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME)) {
        dev_exts.push_back(VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME);
    }
    if (has_dev_ext(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME)) {
        dev_exts.push_back(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME);
        impl->has_ext_mem_fd = true;
    }
    if (has_dev_ext(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)) {
        dev_exts.push_back(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME);
        impl->has_dmabuf_ext = true;
    }
    if (has_dev_ext(VK_KHR_EXTERNAL_FENCE_EXTENSION_NAME) &&
        has_dev_ext(VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME)) {
        dev_exts.push_back(VK_KHR_EXTERNAL_FENCE_EXTENSION_NAME);
        dev_exts.push_back(VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME);
        impl->has_ext_fence_fd = true;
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

    if (impl->has_ext_mem_fd) {
        impl->get_memory_fd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(
            vkGetDeviceProcAddr(impl->device, "vkGetMemoryFdKHR"));
    }
    if (impl->has_ext_fence_fd) {
        impl->get_fence_fd = reinterpret_cast<PFN_vkGetFenceFdKHR>(
            vkGetDeviceProcAddr(impl->device, "vkGetFenceFdKHR"));
        VkPhysicalDeviceExternalFenceInfo ext_fence_info{};
        ext_fence_info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_FENCE_INFO;
        ext_fence_info.handleType = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT;
        VkExternalFenceProperties ext_fence_props{};
        ext_fence_props.sType = VK_STRUCTURE_TYPE_EXTERNAL_FENCE_PROPERTIES;
        vkGetPhysicalDeviceExternalFenceProperties(
            impl->physical_device, &ext_fence_info, &ext_fence_props);
        if ((ext_fence_props.externalFenceFeatures & VK_EXTERNAL_FENCE_FEATURE_EXPORTABLE_BIT) != 0u &&
            impl->get_fence_fd != nullptr) {
            impl->fence_exportable = true;
        }
    }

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

    VkExportFenceCreateInfo exp_fence_info{};
    exp_fence_info.sType = VK_STRUCTURE_TYPE_EXPORT_FENCE_CREATE_INFO;
    exp_fence_info.handleTypes = VK_EXTERNAL_FENCE_HANDLE_TYPE_SYNC_FD_BIT;

    VkFenceCreateInfo fence_info{};
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fence_info.pNext = impl->fence_exportable ? &exp_fence_info : nullptr;
    fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    if (vkCreateFence(impl->device, &fence_info, nullptr, &impl->fence) != VK_SUCCESS) {
        impl->fence_exportable = false;
        fence_info.pNext = nullptr;
        vkCreateFence(impl->device, &fence_info, nullptr, &impl->fence);
    }

    VkSemaphoreCreateInfo sem_info{};
    sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    vkCreateSemaphore(impl->device, &sem_info, nullptr, &impl->img_avail_sem);
    vkCreateSemaphore(impl->device, &sem_info, nullptr, &impl->render_done_sem);

    impl_ = impl;
    vk_log("init_display OK");
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "wayland_core",
                        "vk init_display OK (ext_mem_fd=%d dmabuf=%d sync_fd=%d)",
                        impl->has_ext_mem_fd ? 1 : 0,
                        impl->has_dmabuf_ext ? 1 : 0,
                        impl->fence_exportable ? 1 : 0);
#endif
    return true;
}

bool EglRenderer::is_ready() const noexcept {
    return impl_ != nullptr && impl_->device != VK_NULL_HANDLE;
}

bool EglRenderer::can_export_dmabuf() const noexcept {
    return impl_ != nullptr && impl_->device != VK_NULL_HANDLE &&
           impl_->has_ext_mem_fd && impl_->get_memory_fd != nullptr;
}

bool EglRenderer::export_shared_dmabuf(uint64_t min_bytes,
                                       UniqueFd& out_fd,
                                       uint64_t& out_actual_bytes) noexcept {
    out_fd.reset();
    out_actual_bytes = 0;
    if (!can_export_dmabuf() || min_bytes == 0u || min_bytes > kMaxExportBytes) {
        return false;
    }

    // Find or reclaim an export pool slot
    size_t chosen_slot = SIZE_MAX;
    uint64_t oldest_tick = UINT64_MAX;
    for (size_t i = 0; i < impl_->export_pool.size(); ++i) {
        if (!impl_->export_pool[i].occupied) {
            chosen_slot = i;
            break;
        }
        if (!impl_->is_pool_slot_referenced(i) && impl_->export_pool[i].last_used < oldest_tick) {
            oldest_tick = impl_->export_pool[i].last_used;
            chosen_slot = i;
        }
    }
    if (chosen_slot == SIZE_MAX) {
        return false;
    }
    if (impl_->export_pool[chosen_slot].occupied) {
        vkDeviceWaitIdle(impl_->device);
        impl_->destroy_export_slot(impl_->export_pool[chosen_slot]);
    }

    const VkDeviceSize aligned_req =
        (static_cast<VkDeviceSize>(min_bytes) + 4095ULL) & ~static_cast<VkDeviceSize>(4095ULL);

    VkExternalMemoryBufferCreateInfo ext_buf_info{};
    ext_buf_info.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
    ext_buf_info.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.pNext = &ext_buf_info;
    bci.size = aligned_req;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VkBuffer shared_buf = VK_NULL_HANDLE;
    if (vkCreateBuffer(impl_->device, &bci, nullptr, &shared_buf) != VK_SUCCESS) {
        return false;
    }

    VkMemoryRequirements bmr{};
    vkGetBufferMemoryRequirements(impl_->device, shared_buf, &bmr);
    const VkDeviceSize alloc_sz = std::max(aligned_req, bmr.size);

    // Prefer unified DEVICE_LOCAL | HOST_VISIBLE | HOST_COHERENT so container Mesa KGSL
    // supports both GPU FBO rendering and CPU mmap fallback seamlessly.
    uint32_t mt = find_memory_type(
        impl_->mem_props, bmr.memoryTypeBits,
        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT |
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
            VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mt == UINT32_MAX) {
        mt = find_memory_type(impl_->mem_props, bmr.memoryTypeBits,
                              VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    }
    if (mt == UINT32_MAX) {
        mt = find_memory_type(impl_->mem_props, bmr.memoryTypeBits, 0);
    }
    if (mt == UINT32_MAX) {
        vkDestroyBuffer(impl_->device, shared_buf, nullptr);
        return false;
    }

    VkExportMemoryAllocateInfo exp_ai{};
    exp_ai.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
    exp_ai.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

    VkMemoryDedicatedAllocateInfo ded_ai{};
    ded_ai.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    ded_ai.pNext = &exp_ai;
    ded_ai.buffer = shared_buf;

    VkMemoryAllocateInfo mai{};
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.pNext = &ded_ai;
    mai.allocationSize = alloc_sz;
    mai.memoryTypeIndex = mt;

    VkDeviceMemory shared_mem = VK_NULL_HANDLE;
    if (vkAllocateMemory(impl_->device, &mai, nullptr, &shared_mem) != VK_SUCCESS) {
        vkDestroyBuffer(impl_->device, shared_buf, nullptr);
        return false;
    }
    if (vkBindBufferMemory(impl_->device, shared_buf, shared_mem, 0) != VK_SUCCESS) {
        vkFreeMemory(impl_->device, shared_mem, nullptr);
        vkDestroyBuffer(impl_->device, shared_buf, nullptr);
        return false;
    }

    VkMemoryGetFdInfoKHR get_fd_info{};
    get_fd_info.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    get_fd_info.memory = shared_mem;
    get_fd_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

    int raw_fd = -1;
    if (impl_->get_memory_fd(impl_->device, &get_fd_info, &raw_fd) != VK_SUCCESS || raw_fd < 0) {
        vkFreeMemory(impl_->device, shared_mem, nullptr);
        vkDestroyBuffer(impl_->device, shared_buf, nullptr);
        return false;
    }
    UniqueFd owned_fd(raw_fd);

    struct stat st{};
    if (::fstat(owned_fd.get(), &st) != 0) {
        vkFreeMemory(impl_->device, shared_mem, nullptr);
        vkDestroyBuffer(impl_->device, shared_buf, nullptr);
        return false;
    }

    auto& slot = impl_->export_pool[chosen_slot];
    slot.occupied = true;
    slot.st_dev = st.st_dev;
    slot.st_ino = st.st_ino;
    slot.last_used = ++impl_->use_counter;
    slot.size = alloc_sz;
    slot.buffer = shared_buf;
    slot.memory = shared_mem;

    out_actual_bytes = static_cast<uint64_t>(alloc_sz);
    out_fd = std::move(owned_fd);
    return true;
}

std::vector<FormatModifier> EglRenderer::query_dmabuf_formats() const noexcept {
    constexpr uint64_t kModLinear = 0ULL;
    constexpr uint64_t kModInvalid = 0x00ffffffffffffffULL;
    constexpr uint32_t kFormats[] = {
        0x34324241u,  // ABGR8888 (native RGBA)
        0x34324258u,  // XBGR8888 (native RGBX)
        0x34325241u,  // ARGB8888
        0x34325258u,  // XRGB8888
        0x30334241u,  // ABGR2101010 (HDR10)
        0x30334258u,  // XBGR2101010 (HDR10)
        0x30335241u,  // ARGB2101010
        0x30335258u,  // XRGB2101010
    };
    std::vector<FormatModifier> out;
    out.reserve(sizeof(kFormats) / sizeof(kFormats[0]) * 2u);
    for (uint32_t fmt : kFormats) {
        out.push_back(FormatModifier{fmt, kModLinear});
        out.push_back(FormatModifier{fmt, kModInvalid});
    }
    return out;
}

wc_status_t EglRenderer::set_window(ANativeWindow* window,
                                    uint32_t width,
                                    uint32_t height) noexcept {
    vk_log("set_window(%p, %u, %u)", static_cast<void*>(window), width, height);
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE) {
        return window == nullptr ? WC_OK : WC_ERR_EGL;
    }
    impl_->destroy_swapchain();
    if (window == nullptr) {
        return WC_OK;
    }

    impl_->current_window = window;
    impl_->desired_width = width;
    impl_->desired_height = height;

#ifdef __ANDROID__
    VkAndroidSurfaceCreateInfoKHR surf_info{};
    surf_info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    surf_info.window = window;
    VkResult surf_res = vkCreateAndroidSurfaceKHR(
        impl_->instance, &surf_info, nullptr, &impl_->surface);
    if (surf_res != VK_SUCCESS) {
        impl_->current_window = nullptr;
        vk_log("vkCreateAndroidSurfaceKHR failed: %d", static_cast<int>(surf_res));
        __android_log_print(ANDROID_LOG_WARN, "wayland_core",
                            "vkCreateAndroidSurfaceKHR failed: %d", static_cast<int>(surf_res));
        return WC_ERR_EGL;
    }
#endif

    if (!impl_->build_swapchain(width, height)) {
        impl_->destroy_swapchain();
        return WC_ERR_EGL;
    }
    return WC_OK;
}

void EglRenderer::notify_output_resize(uint32_t width, uint32_t height) noexcept {
    if (impl_ == nullptr || width == 0u || height == 0u) {
        return;
    }
    impl_->desired_width = width;
    impl_->desired_height = height;
    if (impl_->swapchain != VK_NULL_HANDLE &&
        (impl_->swapchain_width != width || impl_->swapchain_height != height)) {
        impl_->swapchain_dirty = true;
    }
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

    if (impl_->swapchain_dirty) {
        (void)impl_->build_swapchain(impl_->desired_width, impl_->desired_height);
    }

    VkImageCacheEntry* src = impl_->get_or_import_entry(buf);
    if (src == nullptr) {
        return false;
    }

    // Wait for previous submission before touching staging_buf or command buffer
    vkWaitForFences(impl_->device, 1, &impl_->fence, VK_TRUE, UINT64_MAX);

    if (src->kind == CacheEntryKind::kMmapFallback) {
        const VkDeviceSize needed =
            static_cast<VkDeviceSize>(buf.width) * buf.height * 4u;
        if (!impl_->ensure_staging_buffer(needed)) {
            return false;
        }
        dmabuf_sync_read(buf.planes[0].fd.get(), true);
        const auto* src_base = static_cast<const uint8_t*>(src->mmap_ptr) + buf.planes[0].offset;
        auto* dst_base = static_cast<uint8_t*>(impl_->staging_mapped);
        const size_t row_bytes = static_cast<size_t>(buf.width) * 4u;
        if (buf.planes[0].stride == buf.width * 4u) {
            std::memcpy(dst_base, src_base, row_bytes * buf.height);
        } else {
            for (uint32_t y = 0; y < buf.height; ++y) {
                std::memcpy(dst_base + static_cast<size_t>(y) * row_bytes,
                            src_base + static_cast<size_t>(y) * buf.planes[0].stride,
                            row_bytes);
            }
        }
        dmabuf_sync_read(buf.planes[0].fd.get(), false);
    }

    uint32_t img_idx = 0;
    VkResult res = vkAcquireNextImageKHR(impl_->device, impl_->swapchain, UINT64_MAX,
                                         impl_->img_avail_sem, VK_NULL_HANDLE, &img_idx);
    if (res == VK_ERROR_OUT_OF_DATE_KHR) {
        if (!impl_->build_swapchain(impl_->desired_width, impl_->desired_height)) {
            return false;
        }
        res = vkAcquireNextImageKHR(impl_->device, impl_->swapchain, UINT64_MAX,
                                    impl_->img_avail_sem, VK_NULL_HANDLE, &img_idx);
    }
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
        return false;
    }

    vkResetFences(impl_->device, 1, &impl_->fence);

    VkImage dst = impl_->swapchain_images[img_idx];
    const bool direct_match = !buf.y_invert &&
                              src->format == impl_->swapchain_format &&
                              src->width == impl_->swapchain_width &&
                              src->height == impl_->swapchain_height;

    vkResetCommandBuffer(impl_->cmd_buf, 0);
    VkCommandBufferBeginInfo begin_info{};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(impl_->cmd_buf, &begin_info);

    if (src->kind == CacheEntryKind::kPoolBuffer || src->kind == CacheEntryKind::kMmapFallback) {
        VkBuffer src_vk_buf = (src->kind == CacheEntryKind::kPoolBuffer)
                                  ? impl_->export_pool[src->pool_index].buffer
                                  : impl_->staging_buf;
        VkBufferImageCopy buf_copy{};
        if (src->kind == CacheEntryKind::kPoolBuffer) {
            buf_copy.bufferOffset = buf.planes[0].offset;
            buf_copy.bufferRowLength = buf.planes[0].stride / 4u;
        }
        buf_copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        buf_copy.imageExtent = {src->width, src->height, 1};

        if (direct_match) {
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

            vkCmdCopyBufferToImage(impl_->cmd_buf, src_vk_buf, dst,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &buf_copy);
        } else {
            VkImageMemoryBarrier pre_barriers[2]{};
            pre_barriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            pre_barriers[0].srcAccessMask = 0;
            pre_barriers[0].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            pre_barriers[0].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            pre_barriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            pre_barriers[0].image = src->image;
            pre_barriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

            pre_barriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            pre_barriers[1].srcAccessMask = 0;
            pre_barriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            pre_barriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            pre_barriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            pre_barriers[1].image = dst;
            pre_barriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

            vkCmdPipelineBarrier(impl_->cmd_buf,
                                 VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, pre_barriers);

            vkCmdCopyBufferToImage(impl_->cmd_buf, src_vk_buf, src->image,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &buf_copy);

            VkImageMemoryBarrier mid_barrier{};
            mid_barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            mid_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            mid_barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            mid_barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            mid_barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            mid_barrier.image = src->image;
            mid_barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(impl_->cmd_buf,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &mid_barrier);

            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            blit.srcOffsets[0] = {0, 0, 0};
            blit.srcOffsets[1] = {static_cast<int32_t>(src->width),
                                  static_cast<int32_t>(src->height), 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            if (buf.y_invert) {
                blit.dstOffsets[0] = {0, static_cast<int32_t>(impl_->swapchain_height), 0};
                blit.dstOffsets[1] = {static_cast<int32_t>(impl_->swapchain_width), 0, 1};
            } else {
                blit.dstOffsets[0] = {0, 0, 0};
                blit.dstOffsets[1] = {static_cast<int32_t>(impl_->swapchain_width),
                                      static_cast<int32_t>(impl_->swapchain_height), 1};
            }
            vkCmdBlitImage(impl_->cmd_buf,
                           src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &blit, VK_FILTER_LINEAR);
        }
    } else {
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

        if (direct_match) {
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
            blit.srcOffsets[0] = {0, 0, 0};
            blit.srcOffsets[1] = {static_cast<int32_t>(src->width),
                                  static_cast<int32_t>(src->height), 1};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            if (buf.y_invert) {
                blit.dstOffsets[0] = {0, static_cast<int32_t>(impl_->swapchain_height), 0};
                blit.dstOffsets[1] = {static_cast<int32_t>(impl_->swapchain_width), 0, 1};
            } else {
                blit.dstOffsets[0] = {0, 0, 0};
                blit.dstOffsets[1] = {static_cast<int32_t>(impl_->swapchain_width),
                                      static_cast<int32_t>(impl_->swapchain_height), 1};
            }
            vkCmdBlitImage(impl_->cmd_buf,
                           src->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &blit, VK_FILTER_LINEAR);
        }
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

    impl_->export_release_fence_if_supported(out_release_fence);

    VkPresentInfoKHR present_info{};
    present_info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present_info.waitSemaphoreCount = 1;
    present_info.pWaitSemaphores = &impl_->render_done_sem;
    present_info.swapchainCount = 1;
    present_info.pSwapchains = &impl_->swapchain;
    present_info.pImageIndices = &img_idx;

    res = vkQueuePresentKHR(impl_->queue, &present_info);
    if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR) {
        impl_->swapchain_dirty = true;
    }
    if ((impl_->vk_frames++ % 120u) == 0u || (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)) {
        vk_log("vk present res=%d kind=%u (%ux%u)",
               static_cast<int>(res), static_cast<unsigned>(src->kind), src->width, src->height);
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_INFO, "wayland_core",
                            "vk present res=%d kind=%u (%ux%u)",
                            static_cast<int>(res), static_cast<unsigned>(src->kind),
                            src->width, src->height);
#endif
    }
    return res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR || res == VK_ERROR_OUT_OF_DATE_KHR;
}

bool EglRenderer::render_shm_frame(const uint8_t* data,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t stride,
                                   uint32_t format) noexcept {
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE ||
        impl_->swapchain == VK_NULL_HANDLE || data == nullptr ||
        width == 0u || height == 0u || stride < width * 4u) {
        return false;
    }

    if (impl_->swapchain_dirty) {
        (void)impl_->build_swapchain(impl_->desired_width, impl_->desired_height);
    }

    vkWaitForFences(impl_->device, 1, &impl_->fence, VK_TRUE, UINT64_MAX);

    uint32_t copy_w = std::min(width, impl_->swapchain_width);
    uint32_t copy_h = std::min(height, impl_->swapchain_height);
    VkDeviceSize needed = static_cast<VkDeviceSize>(copy_w) * copy_h * 4u;

    if (!impl_->ensure_staging_buffer(needed)) {
        return false;
    }

    // WL_SHM_FORMAT_ARGB8888 (0) and WL_SHM_FORMAT_XRGB8888 (1) are BGRA in little-endian memory;
    // swapchain is VK_FORMAT_R8G8B8A8_UNORM (RGBA in memory).
    const bool is_bgra = (format == 0u || format == 1u);
    const bool force_opaque = (format == 1u);
    auto* dst_bytes = static_cast<uint8_t*>(impl_->staging_mapped);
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

    uint32_t img_idx = 0;
    VkResult res = vkAcquireNextImageKHR(impl_->device, impl_->swapchain, UINT64_MAX,
                                         impl_->img_avail_sem, VK_NULL_HANDLE, &img_idx);
    if (res == VK_ERROR_OUT_OF_DATE_KHR) {
        if (!impl_->build_swapchain(impl_->desired_width, impl_->desired_height)) {
            return false;
        }
        copy_w = std::min(width, impl_->swapchain_width);
        copy_h = std::min(height, impl_->swapchain_height);
        res = vkAcquireNextImageKHR(impl_->device, impl_->swapchain, UINT64_MAX,
                                    impl_->img_avail_sem, VK_NULL_HANDLE, &img_idx);
    }
    if (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) {
        return false;
    }

    vkResetFences(impl_->device, 1, &impl_->fence);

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
    if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR) {
        impl_->swapchain_dirty = true;
    }

    if ((impl_->shm_frames++ % 120u) == 0u || (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)) {
        vk_log("shm present res=%d (%ux%u fmt=%u)", static_cast<int>(res), copy_w, copy_h, format);
    }
    return res == VK_SUCCESS || res == VK_SUBOPTIMAL_KHR || res == VK_ERROR_OUT_OF_DATE_KHR;
}

void EglRenderer::purge_buffer_uid(uint64_t uid) noexcept {
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE) {
        return;
    }
    vkDeviceWaitIdle(impl_->device);
    for (auto& entry : impl_->cache) {
        if (entry.occupied && entry.uid == uid) {
            impl_->destroy_cache_entry(entry, true);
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
            impl_->destroy_cache_entry(entry, false);
        }
    }
    for (auto& slot : impl_->export_pool) {
        if (slot.occupied) {
            impl_->destroy_export_slot(slot);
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
bool EglRenderer::is_ready() const noexcept { return false; }
bool EglRenderer::can_export_dmabuf() const noexcept { return false; }
bool EglRenderer::export_shared_dmabuf(uint64_t, UniqueFd& out_fd, uint64_t& out_actual_bytes) noexcept {
    out_fd.reset();
    out_actual_bytes = 0;
    return false;
}
std::vector<FormatModifier> EglRenderer::query_dmabuf_formats() const noexcept { return {}; }
wc_status_t EglRenderer::set_window(ANativeWindow* window, uint32_t, uint32_t) noexcept {
    return window == nullptr ? WC_OK : WC_ERR_EGL;
}
void EglRenderer::notify_output_resize(uint32_t, uint32_t) noexcept {}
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
