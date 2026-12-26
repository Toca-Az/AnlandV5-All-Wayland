#ifndef WAYLAND_CORE_VK_RENDERER_INTERNAL_HPP
#define WAYLAND_CORE_VK_RENDERER_INTERNAL_HPP

#include "../core/core_state.hpp"

#ifdef __ANDROID__
#define VK_USE_PLATFORM_ANDROID_KHR
#include <android/data_space.h>
#include <android/hardware_buffer.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/surface_control.h>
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
#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <new>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#if __has_include(<linux/dma-buf.h>)
#include <linux/dma-buf.h>
#define WC_HAVE_LINUX_DMABUF_SYNC 1
#else
#define WC_HAVE_LINUX_DMABUF_SYNC 0
#endif

#ifdef __ANDROID__
struct native_handle {
    int version;
    int numFds;
    int numInts;
};
extern "C" const native_handle* AHardwareBuffer_getNativeHandle(
    const AHardwareBuffer* buffer);
#endif

namespace wc {

inline constexpr bool kEnableVkFileLog = false;
inline constexpr size_t kImageCacheCapacity = 32;
inline constexpr size_t kExportPoolCapacity = 16;
inline constexpr size_t kAhbPoolCapacity = 16;
inline constexpr size_t kUidBindingCapacity = 64;
inline constexpr size_t kMaxFramesInFlight = 2;
inline constexpr uint64_t kMaxExportBytes = 128ULL * 1024ULL * 1024ULL;
inline constexpr uint32_t kAhbFormatBgra8888 = 5U;  // AOSP HAL_PIXEL_FORMAT_BGRA_8888

inline void vk_log(const char* fmt, ...) noexcept {
    if (!kEnableVkFileLog) {
        return;
    }
    const char* env_path = std::getenv("WC_VK_LOG_PATH");
    const char* log_path = (env_path != nullptr && env_path[0] != '\0')
        ? env_path
        : "/data/local/tmp/awl/vk_debug.log";
    FILE* f = std::fopen(log_path, "a");
    if (f != nullptr) {
        va_list ap;
        va_start(ap, fmt);
        std::vfprintf(f, fmt, ap);
        va_end(ap);
        std::fputc('\n', f);
        std::fclose(f);
    }
}

inline UniqueFd export_dmabuf_read_sync_file(int dmabuf_fd) noexcept {
    UniqueFd sync_fd{};
#if WC_HAVE_LINUX_DMABUF_SYNC && defined(DMA_BUF_IOCTL_EXPORT_SYNC_FILE)
    if (dmabuf_fd >= 0) {
        struct dma_buf_export_sync_file exp_sync{};
        exp_sync.flags = DMA_BUF_SYNC_READ;
        exp_sync.fd = -1;
        if (::ioctl(dmabuf_fd, DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &exp_sync) == 0 &&
            exp_sync.fd >= 0) {
            sync_fd.reset(exp_sync.fd);
        }
    }
#else
    (void)dmabuf_fd;
#endif
    return sync_fd;
}

inline VkImageMemoryBarrier make_image_barrier(VkImage image,
                                               VkAccessFlags src_access,
                                               VkAccessFlags dst_access,
                                               VkImageLayout old_layout,
                                               VkImageLayout new_layout) noexcept {
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = src_access;
    b.dstAccessMask = dst_access;
    b.oldLayout = old_layout;
    b.newLayout = new_layout;
    b.image = image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    return b;
}

inline void cmd_image_barrier(VkCommandBuffer cmd,
                              VkPipelineStageFlags src_stage,
                              VkPipelineStageFlags dst_stage,
                              VkImage image,
                              VkAccessFlags src_access,
                              VkAccessFlags dst_access,
                              VkImageLayout old_layout,
                              VkImageLayout new_layout) noexcept {
    VkImageMemoryBarrier b = make_image_barrier(
        image, src_access, dst_access, old_layout, new_layout);
    vkCmdPipelineBarrier(cmd, src_stage, dst_stage, 0,
                         0, nullptr, 0, nullptr, 1, &b);
}

inline void cmd_blit_image(VkCommandBuffer cmd,
                           VkImage src_image,
                           uint32_t src_w,
                           uint32_t src_h,
                           VkImage dst_image,
                           uint32_t dst_w,
                           uint32_t dst_h,
                           bool y_invert) noexcept {
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[0] = {0, 0, 0};
    blit.srcOffsets[1] = {static_cast<int32_t>(src_w), static_cast<int32_t>(src_h), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    if (y_invert) {
        blit.dstOffsets[0] = {0, static_cast<int32_t>(dst_h), 0};
        blit.dstOffsets[1] = {static_cast<int32_t>(dst_w), 0, 1};
    } else {
        blit.dstOffsets[0] = {0, 0, 0};
        blit.dstOffsets[1] = {static_cast<int32_t>(dst_w), static_cast<int32_t>(dst_h), 1};
    }
    vkCmdBlitImage(cmd,
                   src_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dst_image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                   1, &blit, VK_FILTER_LINEAR);
}

enum class CacheEntryKind : uint8_t {
    kNone = 0,
    kPoolBuffer = 1,
    kImportedImage = 2,
    kMmapFallback = 3,
    kImportedBuffer = 4,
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
    VkBuffer buffer{VK_NULL_HANDLE};
    VkDeviceMemory buffer_memory{VK_NULL_HANDLE};
    VkImage image{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    VkFormat format{VK_FORMAT_R8G8B8A8_UNORM};
    uint32_t width{0};
    uint32_t height{0};
    void* mmap_ptr{nullptr};
    size_t mmap_size{0};
    bool image_layout_initialized{false};
    bool occupied{false};
};

struct CompletedScanoutItem {
    uint64_t ticket_id{0};
    UniqueFd release_fence{};
};

struct ScanoutCompletionBridge {
    std::atomic<uint32_t> refs{1};
    std::mutex mtx{};
    bool alive{true};
    WakeupEventFd* wakeup{nullptr};
    std::vector<CompletedScanoutItem> completed{};

    void retain() noexcept {
        refs.fetch_add(1U, std::memory_order_relaxed);
    }

    void release() noexcept {
        if (refs.fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
            delete this;
        }
    }
};

struct ScanoutHoldNode {
    uint64_t ticket_id{0};
    uint64_t buffer_uid{0};
    size_t ahb_slot_index{SIZE_MAX};
#ifdef __ANDROID__
    AHardwareBuffer* ahb{nullptr};
#endif
    wl_resource* buffer_res{nullptr};
    wl_resource* release_res{nullptr};
    wl_listener buffer_destroy_listener{};
    wl_listener release_destroy_listener{};
    bool buffer_listener_active{false};
    bool release_listener_active{false};

    static void on_buffer_destroy(wl_listener* listener, void* /*data*/) noexcept {
        ScanoutHoldNode* self = wl_container_of(listener, self, buffer_destroy_listener);
        if (self != nullptr) {
            wl_list_remove(&self->buffer_destroy_listener.link);
            self->buffer_listener_active = false;
            self->buffer_res = nullptr;
        }
    }

    static void on_release_destroy(wl_listener* listener, void* /*data*/) noexcept {
        ScanoutHoldNode* self = wl_container_of(listener, self, release_destroy_listener);
        if (self != nullptr) {
            wl_list_remove(&self->release_destroy_listener.link);
            self->release_listener_active = false;
            self->release_res = nullptr;
        }
    }

    void attach_resources(wl_resource* buf_r, wl_resource* rel_r) noexcept {
        buffer_res = buf_r;
        release_res = rel_r;
        if (buffer_res != nullptr) {
            buffer_destroy_listener.notify = on_buffer_destroy;
            wl_resource_add_destroy_listener(buffer_res, &buffer_destroy_listener);
            buffer_listener_active = true;
        }
        if (release_res != nullptr) {
            release_destroy_listener.notify = on_release_destroy;
            wl_resource_add_destroy_listener(release_res, &release_destroy_listener);
            release_listener_active = true;
        }
    }

    void detach_listeners() noexcept {
        if (buffer_listener_active) {
            wl_list_remove(&buffer_destroy_listener.link);
            buffer_listener_active = false;
        }
        if (release_listener_active) {
            wl_list_remove(&release_destroy_listener.link);
            release_listener_active = false;
        }
    }
};

struct VkRenderJob {
    uint64_t ticket_id{0};
    uint64_t buffer_uid{0};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t format{0};
    uint64_t modifier{0};
    uint32_t offset{0};
    uint32_t stride{0};
    bool y_invert{false};
    UniqueFd dmabuf_fd{};
    UniqueFd acquire_fence{};
};

#ifdef __ANDROID__
struct AhbExportSlot {
    bool occupied{false};
    bool had_wl_binding{false};
    dev_t st_dev{0};
    ino_t st_ino{0};
    uint64_t size{0};
    uint64_t last_used{0};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t alloc_height{0};
    uint32_t stride_px{0};
    uint32_t stride_bytes{0};
    uint32_t ahb_format{0};
    uint32_t wl_refs{0};
    uint32_t sf_refs{0};
    AHardwareBuffer* ahb{nullptr};
};

struct UidAhbBinding {
    bool occupied{false};
    uint64_t uid{0};
    size_t slot_index{0};
};

struct TxnCompleteCtx {
    ScanoutCompletionBridge* bridge{nullptr};
    AHardwareBuffer* retiring_ahb{nullptr};
    uint64_t ticket_id{0};
};

void on_sf_transaction_complete(void* context, ASurfaceTransactionStats* stats) noexcept;

inline bool is_direct_format_match(uint32_t drm_fmt,
                                   uint32_t ahb_fmt,
                                   bool& out_is_hdr10) noexcept {
    out_is_hdr10 = false;
    if (ahb_fmt == AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM ||
        ahb_fmt == AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM) {
        return drm_fmt == 0x34324241u || drm_fmt == 0x34324258u;
    }
    if (ahb_fmt == kAhbFormatBgra8888) {
        return drm_fmt == 0x34325241u || drm_fmt == 0x34325258u;
    }
    if (ahb_fmt == AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM) {
        out_is_hdr10 = true;
        return drm_fmt == 0x30334241u || drm_fmt == 0x30334258u;
    }
    return false;
}
#endif  // __ANDROID__

inline VkFormat drm_to_vk_format(uint32_t drm_fmt) noexcept {
    switch (drm_fmt) {
        case 0x34324241u:
        case 0x34324258u:
            return VK_FORMAT_R8G8B8A8_UNORM;
        case 0x34325241u:
        case 0x34325258u:
            return VK_FORMAT_B8G8R8A8_UNORM;
        case 0x30334241u:
        case 0x30334258u:
            return VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        case 0x30335241u:
        case 0x30335258u:
            return VK_FORMAT_A2R10G10B10_UNORM_PACK32;
        default:
            return VK_FORMAT_UNDEFINED;
    }
}

inline uint32_t find_memory_type(const VkPhysicalDeviceMemoryProperties& mem_props,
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

inline void dmabuf_sync_read(int fd, bool start) noexcept {
#if WC_HAVE_LINUX_DMABUF_SYNC
    struct dma_buf_sync sync_arg{};
    sync_arg.flags = (start ? DMA_BUF_SYNC_START : DMA_BUF_SYNC_END) | DMA_BUF_SYNC_READ;
    (void)::ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync_arg);
#else
    (void)fd;
    (void)start;
#endif
}

struct VkRenderer::Impl {
    VkInstance instance{VK_NULL_HANDLE};
    VkPhysicalDevice physical_device{VK_NULL_HANDLE};
    VkDevice device{VK_NULL_HANDLE};
    VkQueue queue{VK_NULL_HANDLE};
    uint32_t queue_family{0};
    VkPhysicalDeviceMemoryProperties mem_props{};

    ANativeWindow* current_window{nullptr};
    ASurfaceControl* parent_sc{nullptr};
    VkSurfaceKHR surface{VK_NULL_HANDLE};
    VkSwapchainKHR swapchain{VK_NULL_HANDLE};
    VkFormat swapchain_format{VK_FORMAT_R8G8B8A8_UNORM};
    VkColorSpaceKHR swapchain_colorspace{VK_COLOR_SPACE_SRGB_NONLINEAR_KHR};
    std::vector<VkImage> swapchain_images{};
    uint32_t swapchain_width{0};
    uint32_t swapchain_height{0};
    uint32_t desired_width{0};
    uint32_t desired_height{0};
    uint32_t dst_width{0};
    uint32_t dst_height{0};
    uint32_t desired_refresh_mhz{60000};
    bool hdr_enabled{false};
    bool swapchain_dirty{false};

    VkCommandPool cmd_pool{VK_NULL_HANDLE};
    std::array<VkCommandBuffer, kMaxFramesInFlight> cmd_bufs{};
    std::array<VkFence, kMaxFramesInFlight> fences{};
    std::array<VkSemaphore, kMaxFramesInFlight> img_avail_sems{};
    std::array<VkSemaphore, kMaxFramesInFlight> export_sems{};
    std::array<VkSemaphore, kMaxFramesInFlight> acquire_sems{};
    std::vector<VkSemaphore> render_done_sems{};
    size_t frame_idx{0};

    VkBuffer staging_buf{VK_NULL_HANDLE};
    VkDeviceMemory staging_mem{VK_NULL_HANDLE};
    VkDeviceSize staging_size{0};

    bool has_swapchain_colorspace{false};
    bool has_ext_mem_fd{false};
    bool has_dmabuf_ext{false};
    bool has_ext_sem_fd{false};
    bool sem_exportable{false};
    bool sem_importable{false};

    PFN_vkGetMemoryFdKHR get_memory_fd{nullptr};
    PFN_vkGetMemoryFdPropertiesKHR get_memory_fd_props{nullptr};
    PFN_vkGetSemaphoreFdKHR get_semaphore_fd{nullptr};
    PFN_vkImportSemaphoreFdKHR import_semaphore_fd{nullptr};

    uint32_t vk_frames{0};
    uint32_t shm_frames{0};
    uint32_t sc_frames{0};

    std::array<VkImageCacheEntry, kImageCacheCapacity> cache{};
    std::array<ExportedBufferSlot, kExportPoolCapacity> export_pool{};
    uint64_t use_counter{0};

    ScanoutCompletionBridge* sc_bridge{nullptr};
    uint64_t next_ticket_id{0};
    std::vector<ScanoutHoldNode*> retiring_nodes{};

    std::mutex vk_job_mtx{};
    std::condition_variable vk_job_cv{};
    std::mutex vk_exec_mtx{};
    /* Lock order invariant: always acquire vk_exec_mtx before pool_mtx;
     * never hold pool_mtx across wait_in_flight_fences() or vkDeviceWaitIdle(). */
    std::mutex pool_mtx{};
    bool vk_worker_started{false};
    bool vk_worker_stop{false};
    bool has_pending_vk_job{false};
    VkRenderJob pending_vk_job{};
    std::thread vk_worker_thread{};

#ifdef __ANDROID__
    ASurfaceControl* sc_layer{nullptr};
    bool sc_visible{false};
    bool sc_geo_valid{false};
    uint32_t sc_last_src_w{0};
    uint32_t sc_last_src_h{0};
    uint32_t sc_last_dst_w{0};
    uint32_t sc_last_dst_h{0};
    uint32_t sc_last_refresh_mhz{0};
    int32_t sc_last_transform{ANATIVEWINDOW_TRANSFORM_IDENTITY};
    ADataSpace sc_last_dataspace{ADATASPACE_UNKNOWN};

    ScanoutHoldNode* latched_node{nullptr};
    std::array<AhbExportSlot, kAhbPoolCapacity> ahb_pool{};
    std::array<UidAhbBinding, kUidBindingCapacity> uid_bindings{};
    uint32_t preferred_sdr_ahb_fmt{0};

    void destroy_ahb_slot(AhbExportSlot& slot) noexcept {
        if (!slot.occupied) {
            return;
        }
        if (slot.ahb != nullptr) {
            AHardwareBuffer_release(slot.ahb);
            slot.ahb = nullptr;
        }
        slot = AhbExportSlot{};
    }

    bool find_ahb_slot_by_stat(const struct stat& st, size_t& out_index) const noexcept {
        for (size_t i = 0; i < ahb_pool.size(); ++i) {
            const auto& slot = ahb_pool[i];
            if (slot.occupied && slot.st_dev == st.st_dev && slot.st_ino == st.st_ino) {
                out_index = i;
                return true;
            }
        }
        return false;
    }

    void park_latched_for_retirement(ASurfaceTransaction* txn) noexcept;
    void retire_scanout_layer() noexcept;
    bool ensure_scanout_layer() noexcept;
    bool export_ahb_dmabuf(uint64_t min_bytes,
                           UniqueFd& out_fd,
                           uint64_t& out_actual_bytes) noexcept;
#endif

    void destroy_swapchain_only() noexcept;
    void destroy_vk_surface_and_swapchain() noexcept;
    void release_window_ref() noexcept;
    bool build_swapchain(uint32_t req_width, uint32_t req_height) noexcept;
    bool ensure_swapchain_ready() noexcept;
    void destroy_staging_buffer() noexcept;
    bool ensure_staging_buffer(VkDeviceSize needed) noexcept;
    bool create_device_local_image(uint32_t w,
                                   uint32_t h,
                                   VkFormat fmt,
                                   VkImage& out_img,
                                   VkDeviceMemory& out_mem) noexcept;

    bool is_pool_slot_referenced(size_t pool_idx) const noexcept;
    void destroy_export_slot(ExportedBufferSlot& slot) noexcept;
    void destroy_cache_entry(VkImageCacheEntry& entry, bool release_unreferenced_pool) noexcept;
    void wait_in_flight_fences() noexcept;
    void recover_unsignaled_fence(size_t cur) noexcept;
    VkImageCacheEntry* alloc_victim_entry() noexcept;
    VkImageCacheEntry* get_or_import_entry(const DmabufDesc& buf) noexcept;

    void export_release_fence_if_supported(size_t idx, UniqueFd& out_release_fence) noexcept;
    void push_completed_ticket(uint64_t ticket_id, UniqueFd rel_fence) noexcept;
    void discard_pending_vk_job() noexcept;
    void ensure_vk_worker_started() noexcept;
    void stop_vk_worker() noexcept;
    bool render_frame_dmabuf(const DmabufDesc& buf,
                             UniqueFd acquire_fence,
                             UniqueFd& out_release_fence) noexcept;
    void vk_worker_main() noexcept;
};

}  // namespace wc

#endif  // WC_ENABLE_VULKAN

#endif  // WAYLAND_CORE_VK_RENDERER_INTERNAL_HPP
