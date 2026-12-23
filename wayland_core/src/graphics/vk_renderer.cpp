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
#include <mutex>
#include <new>
#include <poll.h>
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

namespace {

constexpr bool kEnableVkFileLog = false;

void vk_log(const char* fmt, ...) noexcept {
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

constexpr size_t kImageCacheCapacity = 32;
constexpr size_t kExportPoolCapacity = 16;
constexpr size_t kAhbPoolCapacity = 16;
constexpr size_t kUidBindingCapacity = 64;
constexpr size_t kMaxFramesInFlight = 2;
constexpr uint64_t kMaxExportBytes = 128ULL * 1024ULL * 1024ULL;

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

void on_sf_transaction_complete(void* context, ASurfaceTransactionStats* stats) noexcept {
    auto* ctx = static_cast<TxnCompleteCtx*>(context);
    if (ctx == nullptr) {
        return;
    }
    int rel_fd = -1;
    if (stats != nullptr && ctx->ticket_id != 0ULL) {
        ASurfaceControl** scs = nullptr;
        size_t sc_count = 0;
        ASurfaceTransactionStats_getASurfaceControls(stats, &scs, &sc_count);
        if (scs != nullptr) {
            for (size_t i = 0; i < sc_count; ++i) {
                if (scs[i] != nullptr) {
                    int fd = ASurfaceTransactionStats_getPreviousReleaseFenceFd(stats, scs[i]);
                    if (fd >= 0) {
                        if (rel_fd < 0) {
                            rel_fd = fd;
                        } else {
                            ::close(fd);
                        }
                    }
                }
            }
            ASurfaceTransactionStats_releaseASurfaceControls(scs);
        }
    }
    UniqueFd owned_rel(rel_fd);
    if (ctx->retiring_ahb != nullptr) {
        AHardwareBuffer_release(ctx->retiring_ahb);
        ctx->retiring_ahb = nullptr;
    }
    if (ctx->bridge != nullptr) {
        if (ctx->ticket_id != 0ULL) {
            std::lock_guard<std::mutex> lock(ctx->bridge->mtx);
            if (ctx->bridge->alive) {
                CompletedScanoutItem item{};
                item.ticket_id = ctx->ticket_id;
                item.release_fence = std::move(owned_rel);
                ctx->bridge->completed.push_back(std::move(item));
                if (ctx->bridge->wakeup != nullptr) {
                    ctx->bridge->wakeup->notify();
                }
            }
        }
        ctx->bridge->release();
        ctx->bridge = nullptr;
    }
    delete ctx;
}

constexpr uint32_t kAhbFormatBgra8888 = 5U;  // AOSP HAL_PIXEL_FORMAT_BGRA_8888

bool is_direct_format_match(uint32_t drm_fmt, uint32_t ahb_fmt, bool& out_is_hdr10) noexcept {
    out_is_hdr10 = false;
    if (ahb_fmt == AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM ||
        ahb_fmt == AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM) {
        // DRM_FORMAT_ABGR8888 / DRM_FORMAT_XBGR8888 (R,G,B,A/X in little-endian memory)
        return drm_fmt == 0x34324241u || drm_fmt == 0x34324258u;
    }
    if (ahb_fmt == kAhbFormatBgra8888) {
        // DRM_FORMAT_ARGB8888 / DRM_FORMAT_XRGB8888 (B,G,R,A/X in little-endian memory)
        return drm_fmt == 0x34325241u || drm_fmt == 0x34325258u;
    }
    if (ahb_fmt == AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM) {
        // DRM_FORMAT_ABGR2101010 / DRM_FORMAT_XBGR2101010
        if (drm_fmt == 0x30334241u || drm_fmt == 0x30334258u) {
            out_is_hdr10 = true;
            return true;
        }
    }
    return false;
}
#endif  // __ANDROID__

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
    void* staging_mapped{nullptr};
    VkDeviceSize staging_size{0};

    bool has_swapchain_colorspace{false};
    bool has_ext_mem_fd{false};
    bool has_dmabuf_ext{false};
    bool has_ext_sem_fd{false};
    bool sem_exportable{false};
    bool sem_importable{false};
    PFN_vkGetMemoryFdKHR get_memory_fd{nullptr};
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

    void park_latched_for_retirement(ASurfaceTransaction* txn) noexcept {
        if (latched_node == nullptr) {
            return;
        }
        ScanoutHoldNode* prev = latched_node;
        latched_node = nullptr;

        if (txn != nullptr && sc_bridge != nullptr) {
            auto* ctx = new (std::nothrow) TxnCompleteCtx();
            if (ctx != nullptr) {
                const uint64_t tid = ++next_ticket_id;
                prev->ticket_id = tid;
                sc_bridge->retain();
                ctx->bridge = sc_bridge;
                ctx->retiring_ahb = prev->ahb;
                prev->ahb = nullptr;
                ctx->ticket_id = tid;
                retiring_nodes.push_back(prev);
                ASurfaceTransaction_setOnComplete(txn, ctx, on_sf_transaction_complete);
                return;
            }
        }

        // Fallback if allocation failed or no transaction available
        if (prev->ahb != nullptr) {
            AHardwareBuffer_release(prev->ahb);
            prev->ahb = nullptr;
        }
        if (prev->ahb_slot_index < ahb_pool.size() &&
            ahb_pool[prev->ahb_slot_index].sf_refs > 0U) {
            --ahb_pool[prev->ahb_slot_index].sf_refs;
        }
        prev->detach_listeners();
        delete prev;
    }

    void retire_scanout_layer() noexcept {
        if (sc_layer != nullptr) {
            ASurfaceTransaction* txn = ASurfaceTransaction_create();
            if (txn != nullptr) {
                ASurfaceTransaction_setVisibility(
                    txn, sc_layer, ASURFACE_TRANSACTION_VISIBILITY_HIDE);
                ASurfaceTransaction_reparent(txn, sc_layer, nullptr);
                park_latched_for_retirement(txn);
                ASurfaceTransaction_apply(txn);
                ASurfaceTransaction_delete(txn);
            } else {
                park_latched_for_retirement(nullptr);
            }
            ASurfaceControl_release(sc_layer);
            sc_layer = nullptr;
        } else {
            park_latched_for_retirement(nullptr);
        }
        sc_visible = false;
        sc_geo_valid = false;
        sc_last_src_w = 0;
        sc_last_src_h = 0;
        sc_last_dst_w = 0;
        sc_last_dst_h = 0;
        sc_last_refresh_mhz = 0;
        sc_last_transform = ANATIVEWINDOW_TRANSFORM_IDENTITY;
        sc_last_dataspace = ADATASPACE_UNKNOWN;
    }

    bool ensure_scanout_layer() noexcept {
        if (sc_layer != nullptr) {
            return true;
        }
        if (parent_sc != nullptr) {
            sc_layer = ASurfaceControl_create(parent_sc, "wc-zero-copy");
        } else if (current_window != nullptr) {
            sc_layer = ASurfaceControl_createFromWindow(current_window, "wc-zero-copy");
        }
        if (sc_layer == nullptr) {
            return false;
        }
        sc_visible = false;
        sc_geo_valid = false;
        sc_last_src_w = 0;
        sc_last_src_h = 0;
        sc_last_dst_w = 0;
        sc_last_dst_h = 0;
        sc_last_refresh_mhz = 0;
        sc_last_transform = ANATIVEWINDOW_TRANSFORM_IDENTITY;
        sc_last_dataspace = ADATASPACE_UNKNOWN;
        return true;
    }

    bool export_ahb_dmabuf(uint64_t min_bytes,
                           UniqueFd& out_fd,
                           uint64_t& out_actual_bytes) noexcept {
        if (desired_width == 0U || desired_height == 0U) {
            return false;
        }
        size_t chosen = SIZE_MAX;
        uint64_t oldest = UINT64_MAX;
        for (size_t i = 0; i < ahb_pool.size(); ++i) {
            if (!ahb_pool[i].occupied) {
                chosen = i;
                break;
            }
            if (ahb_pool[i].wl_refs == 0U && ahb_pool[i].sf_refs == 0U &&
                ahb_pool[i].last_used < oldest) {
                oldest = ahb_pool[i].last_used;
                chosen = i;
            }
        }
        if (chosen == SIZE_MAX) {
            return false;
        }

        constexpr uint64_t kFullLinearUsage =
            AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
            AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
            AHARDWAREBUFFER_USAGE_GPU_FRAMEBUFFER |
            AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;
        constexpr uint64_t kScanoutLinearUsage =
            AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN |
            AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE |
            AHARDWAREBUFFER_USAGE_COMPOSER_OVERLAY;

        AHardwareBuffer_Desc req_desc{};
        req_desc.width = desired_width;
        req_desc.height = desired_height;
        req_desc.layers = 1U;
        if (hdr_enabled) {
            req_desc.format = AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM;
            req_desc.usage = kFullLinearUsage;
        } else {
            // Mesa EGL and Turnip Vulkan Wayland WSI both select ARGB8888/XRGB8888
            // (BGRA in memory) by default when advertised; probe BGRA_8888 via
            // public AHardwareBuffer_isSupported first, falling back to RGBA_8888.
            const uint32_t want_fmt = (preferred_sdr_ahb_fmt != 0U)
                                          ? preferred_sdr_ahb_fmt
                                          : kAhbFormatBgra8888;
            req_desc.format = want_fmt;
            req_desc.usage = kFullLinearUsage;
            if (!AHardwareBuffer_isSupported(&req_desc)) {
                req_desc.usage = kScanoutLinearUsage;
            }
            if (!AHardwareBuffer_isSupported(&req_desc)) {
                req_desc.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
                req_desc.usage = kFullLinearUsage;
            }
        }

        auto alloc_and_extract = [](const AHardwareBuffer_Desc& desc,
                                    AHardwareBuffer*& out_ahb,
                                    AHardwareBuffer_Desc& out_desc,
                                    UniqueFd& out_dmabuf_fd,
                                    struct stat& out_st) noexcept -> bool {
            out_ahb = nullptr;
            out_dmabuf_fd.reset();
            if (AHardwareBuffer_allocate(&desc, &out_ahb) != 0 || out_ahb == nullptr) {
                return false;
            }
            AHardwareBuffer_describe(out_ahb, &out_desc);
            if (out_desc.stride == 0U) {
                AHardwareBuffer_release(out_ahb);
                out_ahb = nullptr;
                return false;
            }
            const native_handle* nh = AHardwareBuffer_getNativeHandle(out_ahb);
            if (nh == nullptr || nh->numFds < 1) {
                AHardwareBuffer_release(out_ahb);
                out_ahb = nullptr;
                return false;
            }
            const auto* nh_fds = reinterpret_cast<const int*>(nh + 1);
            if (nh_fds[0] < 0) {
                AHardwareBuffer_release(out_ahb);
                out_ahb = nullptr;
                return false;
            }
            UniqueFd dup_fd(::fcntl(nh_fds[0], F_DUPFD_CLOEXEC, 0));
            if (!dup_fd.valid() || ::fstat(dup_fd.get(), &out_st) != 0 || out_st.st_size <= 0) {
                AHardwareBuffer_release(out_ahb);
                out_ahb = nullptr;
                return false;
            }
            out_dmabuf_fd = std::move(dup_fd);
            return true;
        };

        AHardwareBuffer* ahb = nullptr;
        AHardwareBuffer_Desc got_desc{};
        UniqueFd dup_fd{};
        struct stat st{};
        if (!alloc_and_extract(req_desc, ahb, got_desc, dup_fd, st)) {
            return false;
        }

        uint64_t dmabuf_bytes = static_cast<uint64_t>(st.st_size);
        if (dmabuf_bytes < min_bytes) {
            // Freedreno KGSL bo_cache rounds large DMA-HEAP requests up to bucket
            // boundaries (e.g. 31.05 MiB -> 32 MiB) while rendering the linear
            // image at offset 0 with width=desired_width, height=desired_height.
            // Re-allocate with extra trailing rows so dmabuf->size >= min_bytes
            // while preserving exact width & Gralloc row stride, then source-crop
            // to (desired_width, desired_height) in ASurfaceTransaction_setGeometry.
            const uint64_t stride_b = static_cast<uint64_t>(got_desc.stride) * 4ULL;
            const uint64_t needed_rows = (min_bytes + stride_b - 1ULL) / stride_b;
            AHardwareBuffer_release(ahb);
            ahb = nullptr;
            dup_fd.reset();
            if (needed_rows <= static_cast<uint64_t>(desired_height) || needed_rows > 16384ULL) {
                return false;
            }
            req_desc.height = static_cast<uint32_t>(needed_rows);
            if (!alloc_and_extract(req_desc, ahb, got_desc, dup_fd, st)) {
                return false;
            }
            dmabuf_bytes = static_cast<uint64_t>(st.st_size);
        }

        vk_log("export_ahb_dmabuf: logical=%ux%u alloc_h=%u fmt=0x%x stride_px=%u (%u B) dmabuf_bytes=%llu req=%llu",
               desired_width, desired_height, got_desc.height, got_desc.format,
               got_desc.stride, got_desc.stride * 4U,
               static_cast<unsigned long long>(dmabuf_bytes),
               static_cast<unsigned long long>(min_bytes));
        if (dmabuf_bytes < min_bytes) {
            AHardwareBuffer_release(ahb);
            return false;
        }

        if (ahb_pool[chosen].occupied) {
            destroy_ahb_slot(ahb_pool[chosen]);
        }

        auto& slot = ahb_pool[chosen];
        slot.occupied = true;
        slot.had_wl_binding = false;
        slot.st_dev = st.st_dev;
        slot.st_ino = st.st_ino;
        slot.size = dmabuf_bytes;
        slot.last_used = ++use_counter;
        slot.width = desired_width;
        slot.height = desired_height;
        slot.alloc_height = got_desc.height;
        slot.stride_px = got_desc.stride;
        slot.stride_bytes = got_desc.stride * 4U;
        slot.ahb_format = got_desc.format;
        slot.wl_refs = 0U;
        slot.sf_refs = 0U;
        slot.ahb = ahb;

        __android_log_print(
            ANDROID_LOG_INFO, "wayland_core",
            "exported Linear AHB pool[%zu] %ux%u fmt=0x%x stride_px=%u (%u B) size=%llu (req=%llu)",
            chosen, slot.width, slot.height, slot.ahb_format,
            slot.stride_px, slot.stride_bytes,
            static_cast<unsigned long long>(dmabuf_bytes),
            static_cast<unsigned long long>(min_bytes));

        out_actual_bytes = dmabuf_bytes;
        out_fd = std::move(dup_fd);
        return true;
    }
#endif  // __ANDROID__

    void destroy_swapchain_only() noexcept {
        if (device != VK_NULL_HANDLE) {
            for (VkSemaphore sem : render_done_sems) {
                if (sem != VK_NULL_HANDLE) {
                    if (swapchain != VK_NULL_HANDLE) {
                        vkDeviceWaitIdle(device);
                    }
                    vkDestroySemaphore(device, sem, nullptr);
                }
            }
            render_done_sems.clear();
            if (swapchain != VK_NULL_HANDLE) {
                vkDeviceWaitIdle(device);
                vkDestroySwapchainKHR(device, swapchain, nullptr);
                swapchain = VK_NULL_HANDLE;
            }
        }
        swapchain_images.clear();
    }

    void destroy_vk_surface_and_swapchain() noexcept {
        destroy_swapchain_only();
        if (instance != VK_NULL_HANDLE && surface != VK_NULL_HANDLE) {
            vkDestroySurfaceKHR(instance, surface, nullptr);
            surface = VK_NULL_HANDLE;
        }
        swapchain_dirty = false;
    }

    void release_window_ref() noexcept {
#ifdef __ANDROID__
        if (current_window != nullptr) {
            ANativeWindow_release(current_window);
        }
#endif
        current_window = nullptr;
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
            if ((hdr_enabled || win_fmt == AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM) &&
                has_swapchain_colorspace) {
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

        VkPresentModeKHR chosen_present_mode = VK_PRESENT_MODE_FIFO_KHR;
        uint32_t pm_count = 0;
        if (vkGetPhysicalDeviceSurfacePresentModesKHR(
                physical_device, surface, &pm_count, nullptr) == VK_SUCCESS &&
            pm_count > 0u) {
            std::vector<VkPresentModeKHR> modes(pm_count);
            if (vkGetPhysicalDeviceSurfacePresentModesKHR(
                    physical_device, surface, &pm_count, modes.data()) == VK_SUCCESS) {
                for (VkPresentModeKHR pm : modes) {
                    if (pm == VK_PRESENT_MODE_MAILBOX_KHR) {
                        chosen_present_mode = VK_PRESENT_MODE_MAILBOX_KHR;
                        break;
                    }
                }
            }
        }

        VkSwapchainKHR old_sc = swapchain;
        if (old_sc != VK_NULL_HANDLE) {
            for (VkFence f : fences) {
                if (f != VK_NULL_HANDLE) {
                    vkWaitForFences(device, 1, &f, VK_TRUE, UINT64_MAX);
                }
            }
            vkDeviceWaitIdle(device);
        }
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
        sc_info.presentMode = chosen_present_mode;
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

        for (VkSemaphore sem : render_done_sems) {
            if (sem != VK_NULL_HANDLE) {
                vkDestroySemaphore(device, sem, nullptr);
            }
        }
        render_done_sems.assign(actual_count, VK_NULL_HANDLE);
        VkSemaphoreCreateInfo sem_info{};
        sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        for (uint32_t i = 0; i < actual_count; ++i) {
            if (vkCreateSemaphore(device, &sem_info, nullptr, &render_done_sems[i]) != VK_SUCCESS) {
                return false;
            }
        }
        vk_log("build_swapchain OK %ux%u fmt=%d imgs=%u",
               swapchain_width, swapchain_height, static_cast<int>(chosen_fmt), actual_count);
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_INFO, "wayland_core",
                            "vk fallback build_swapchain OK %ux%u fmt=%d cs=%d imgs=%u",
                            swapchain_width, swapchain_height,
                            static_cast<int>(chosen_fmt), static_cast<int>(chosen_cs),
                            actual_count);
#endif
        return true;
    }

    bool ensure_swapchain_ready() noexcept {
        if (device == VK_NULL_HANDLE || current_window == nullptr) {
            return false;
        }
        if (surface == VK_NULL_HANDLE) {
#ifdef __ANDROID__
            VkAndroidSurfaceCreateInfoKHR surf_info{};
            surf_info.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
            surf_info.window = current_window;
            VkResult surf_res = vkCreateAndroidSurfaceKHR(
                instance, &surf_info, nullptr, &surface);
            if (surf_res != VK_SUCCESS) {
                vk_log("vkCreateAndroidSurfaceKHR failed: %d", static_cast<int>(surf_res));
                __android_log_print(ANDROID_LOG_WARN, "wayland_core",
                                    "vkCreateAndroidSurfaceKHR failed: %d",
                                    static_cast<int>(surf_res));
                return false;
            }
#else
            return false;
#endif
        }
        if (swapchain == VK_NULL_HANDLE || swapchain_dirty) {
            return build_swapchain(desired_width, desired_height);
        }
        return true;
    }

    void destroy_staging_buffer() noexcept {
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
    }

    bool ensure_staging_buffer(VkDeviceSize needed) noexcept {
        if (staging_buf != VK_NULL_HANDLE && staging_mem != VK_NULL_HANDLE && staging_size >= needed) {
            return true;
        }
        vkDeviceWaitIdle(device);
        destroy_staging_buffer();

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
        if (vkBindBufferMemory(device, staging_buf, staging_mem, 0) != VK_SUCCESS) {
            vkFreeMemory(device, staging_mem, nullptr);
            staging_mem = VK_NULL_HANDLE;
            vkDestroyBuffer(device, staging_buf, nullptr);
            staging_buf = VK_NULL_HANDLE;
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

        if (entry.buffer != VK_NULL_HANDLE) {
            vkDestroyBuffer(device, entry.buffer, nullptr);
            entry.buffer = VK_NULL_HANDLE;
        }
        if (entry.buffer_memory != VK_NULL_HANDLE) {
            vkFreeMemory(device, entry.buffer_memory, nullptr);
            entry.buffer_memory = VK_NULL_HANDLE;
        }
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

    void wait_in_flight_fences() noexcept {
        if (device == VK_NULL_HANDLE) {
            return;
        }
        std::array<VkFence, kMaxFramesInFlight> active{};
        uint32_t count = 0;
        for (VkFence f : fences) {
            if (f != VK_NULL_HANDLE) {
                active[count++] = f;
            }
        }
        if (count > 0U) {
            vkWaitForFences(device, count, active.data(), VK_TRUE, UINT64_MAX);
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
        wait_in_flight_fences();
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

        bool is_from_ahb_pool = false;
        struct stat st{};
        const bool have_stat = (::fstat(buf.planes[0].fd.get(), &st) == 0);
#ifdef __ANDROID__
        if (have_stat) {
            size_t ahb_idx = 0;
            is_from_ahb_pool = find_ahb_slot_by_stat(st, ahb_idx);
        }
#endif

        // Tier 1: Match zero-copy Adreno OPAQUE_FD buffer exported from our VkBuffer pool
        if (have_stat && !is_from_ahb_pool) {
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
                                        "dmabuf uid=%llu matched VkBuffer pool[%zu] (%ux%u fmt=0x%x stride=%u)",
                                        static_cast<unsigned long long>(buf.uid), i,
                                        buf.width, buf.height, buf.format, buf.planes[0].stride);
#endif
                    return victim;
                }
            }
        }

        // Tier 2A: Zero-CPU-copy DMA-BUF VkBuffer import (requires VK_EXT_external_memory_dma_buf;
        // passing a dma-buf fd as OPAQUE_FD_BIT is UB and corrupts Adreno/KGSL state).
        if (has_dmabuf_ext && (buf.planes[0].stride % 4u) == 0u) {
            UniqueFd dup_fd = buf.planes[0].fd.dup_cloexec();
            if (dup_fd.valid()) {
                const VkExternalMemoryHandleTypeFlagBits handle_type =
                    has_dmabuf_ext ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT
                                   : VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;

                VkExternalMemoryBufferCreateInfo ext_buf_info{};
                ext_buf_info.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
                ext_buf_info.handleTypes = static_cast<VkExternalMemoryHandleTypeFlags>(handle_type);

                VkBufferCreateInfo buf_info{};
                buf_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
                buf_info.pNext = &ext_buf_info;
                buf_info.size = required_span;
                buf_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
                buf_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

                VkBuffer imp_buf = VK_NULL_HANDLE;
                if (vkCreateBuffer(device, &buf_info, nullptr, &imp_buf) == VK_SUCCESS) {
                    VkMemoryRequirements mem_req{};
                    vkGetBufferMemoryRequirements(device, imp_buf, &mem_req);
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
                        ded_info.buffer = imp_buf;

                        VkMemoryAllocateInfo alloc_info{};
                        alloc_info.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
                        alloc_info.pNext = &ded_info;
                        alloc_info.allocationSize = std::max(required_span, mem_req.size);
                        alloc_info.memoryTypeIndex = mem_type;

                        VkDeviceMemory buf_mem = VK_NULL_HANDLE;
                        if (vkAllocateMemory(device, &alloc_info, nullptr, &buf_mem) == VK_SUCCESS) {
                            if (vkBindBufferMemory(device, imp_buf, buf_mem, 0) == VK_SUCCESS) {
                                VkImageCacheEntry* victim = alloc_victim_entry();
                                victim->uid = buf.uid;
                                victim->last_used = ++use_counter;
                                victim->kind = CacheEntryKind::kImportedBuffer;
                                victim->buffer = imp_buf;
                                victim->buffer_memory = buf_mem;
                                victim->format = src_fmt;
                                victim->width = buf.width;
                                victim->height = buf.height;
                                victim->occupied = true;
#ifdef __ANDROID__
                                __android_log_print(
                                    ANDROID_LOG_INFO, "wayland_core",
                                    "dmabuf uid=%llu zero-copy VkBuffer import (%ux%u fmt=0x%x stride=%u ahb=%d)",
                                    static_cast<unsigned long long>(buf.uid),
                                    buf.width, buf.height, buf.format, buf.planes[0].stride,
                                    is_from_ahb_pool ? 1 : 0);
#endif
                                return victim;
                            }
                            vkFreeMemory(device, buf_mem, nullptr);
                        } else {
                            ::close(raw_fd);
                        }
                    }
                    vkDestroyBuffer(device, imp_buf, nullptr);
                }
            }
        }

        // Tier 2B: Direct Vulkan external memory image import (requires VK_EXT_external_memory_dma_buf)
        if (!is_from_ahb_pool && has_dmabuf_ext &&
            buf.planes[0].offset == 0u && buf.planes[0].stride == buf.width * 4u) {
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
                            "dmabuf uid=%llu using fallback persistent-mmap GPU blit (%ux%u fmt=0x%x stride=%u)",
                            static_cast<unsigned long long>(buf.uid),
                            buf.width, buf.height, buf.format, buf.planes[0].stride);
#endif
        return victim;
    }

    void export_release_fence_if_supported(size_t idx, UniqueFd& out_release_fence) noexcept {
        if (!sem_exportable || get_semaphore_fd == nullptr ||
            idx >= export_sems.size() || export_sems[idx] == VK_NULL_HANDLE) {
            return;
        }
        VkSemaphoreGetFdInfoKHR sg_info{};
        sg_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
        sg_info.semaphore = export_sems[idx];
        sg_info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        int sync_fd = -1;
        if (get_semaphore_fd(device, &sg_info, &sync_fd) == VK_SUCCESS && sync_fd >= 0) {
            out_release_fence.reset(sync_fd);
        }
    }

    void push_completed_ticket(uint64_t ticket_id, UniqueFd rel_fence) noexcept {
        if (sc_bridge == nullptr || ticket_id == 0ULL) {
            return;
        }
        std::lock_guard<std::mutex> lock(sc_bridge->mtx);
        if (sc_bridge->alive) {
            CompletedScanoutItem item{};
            item.ticket_id = ticket_id;
            item.release_fence = std::move(rel_fence);
            sc_bridge->completed.push_back(std::move(item));
            if (sc_bridge->wakeup != nullptr) {
                sc_bridge->wakeup->notify();
            }
        }
    }

    void discard_pending_vk_job() noexcept {
        uint64_t dropped_ticket = 0ULL;
        {
            std::lock_guard<std::mutex> lock(vk_job_mtx);
            if (has_pending_vk_job) {
                dropped_ticket = pending_vk_job.ticket_id;
                pending_vk_job = VkRenderJob{};
                has_pending_vk_job = false;
            }
        }
        if (dropped_ticket != 0ULL) {
            push_completed_ticket(dropped_ticket, UniqueFd{});
        }
    }

    void ensure_vk_worker_started() noexcept {
        if (vk_worker_started) {
            return;
        }
        vk_worker_stop = false;
        vk_worker_started = true;
        vk_worker_thread = std::thread([this]() noexcept { vk_worker_main(); });
    }

    void stop_vk_worker() noexcept {
        discard_pending_vk_job();
        {
            std::lock_guard<std::mutex> lock(vk_job_mtx);
            vk_worker_stop = true;
        }
        vk_job_cv.notify_all();
        if (vk_worker_thread.joinable()) {
            vk_worker_thread.join();
        }
        vk_worker_started = false;
    }

    bool render_frame_dmabuf(const DmabufDesc& buf,
                             UniqueFd acquire_fence,
                             UniqueFd& out_release_fence) noexcept;

    void vk_worker_main() noexcept {
        for (;;) {
            VkRenderJob job{};
            {
                std::unique_lock<std::mutex> lock(vk_job_mtx);
                vk_job_cv.wait(lock, [this]() noexcept {
                    return vk_worker_stop || has_pending_vk_job;
                });
                if (vk_worker_stop && !has_pending_vk_job) {
                    break;
                }
                job = std::move(pending_vk_job);
                pending_vk_job = VkRenderJob{};
                has_pending_vk_job = false;
            }

            DmabufDesc desc{};
            desc.uid = job.buffer_uid;
            desc.width = job.width;
            desc.height = job.height;
            desc.format = job.format;
            desc.modifier = job.modifier;
            desc.num_planes = 1U;
            desc.y_invert = job.y_invert;
            desc.planes[0].fd = std::move(job.dmabuf_fd);
            desc.planes[0].offset = job.offset;
            desc.planes[0].stride = job.stride;

            UniqueFd out_rel{};
            {
                std::lock_guard<std::mutex> exec_lock(vk_exec_mtx);
                (void)render_frame_dmabuf(desc, std::move(job.acquire_fence), out_rel);
            }
            push_completed_ticket(job.ticket_id, std::move(out_rel));
        }
    }
};

EglRenderer::~EglRenderer() noexcept {
    if (impl_ != nullptr) {
        impl_->stop_vk_worker();
#ifdef __ANDROID__
        impl_->retire_scanout_layer();
        impl_->parent_sc = nullptr;
        for (auto& slot : impl_->ahb_pool) {
            impl_->destroy_ahb_slot(slot);
        }
#endif
        for (ScanoutHoldNode* node : impl_->retiring_nodes) {
            if (node != nullptr) {
#ifdef __ANDROID__
                if (node->ahb != nullptr) {
                    AHardwareBuffer_release(node->ahb);
                    node->ahb = nullptr;
                }
#endif
                node->detach_listeners();
                delete node;
            }
        }
        impl_->retiring_nodes.clear();
        if (impl_->sc_bridge != nullptr) {
            {
                std::lock_guard<std::mutex> lock(impl_->sc_bridge->mtx);
                impl_->sc_bridge->alive = false;
                impl_->sc_bridge->wakeup = nullptr;
                impl_->sc_bridge->completed.clear();
            }
            impl_->sc_bridge->release();
            impl_->sc_bridge = nullptr;
        }
        purge_all_images();
        impl_->destroy_vk_surface_and_swapchain();
        impl_->release_window_ref();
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
            for (VkSemaphore sem : impl_->acquire_sems) {
                if (sem != VK_NULL_HANDLE) {
                    vkDestroySemaphore(impl_->device, sem, nullptr);
                }
            }
            for (VkSemaphore sem : impl_->export_sems) {
                if (sem != VK_NULL_HANDLE) {
                    vkDestroySemaphore(impl_->device, sem, nullptr);
                }
            }
            for (VkSemaphore sem : impl_->img_avail_sems) {
                if (sem != VK_NULL_HANDLE) {
                    vkDestroySemaphore(impl_->device, sem, nullptr);
                }
            }
            for (VkFence f : impl_->fences) {
                if (f != VK_NULL_HANDLE) {
                    vkDestroyFence(impl_->device, f, nullptr);
                }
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

    impl->sc_bridge = new (std::nothrow) ScanoutCompletionBridge();
    if (impl->sc_bridge == nullptr) {
        delete impl;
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
#ifdef __ANDROID__
        impl->sc_bridge->release();
        impl->sc_bridge = nullptr;
#endif
        delete impl;
        return false;
    }

    uint32_t gpu_count = 0;
    vkEnumeratePhysicalDevices(impl->instance, &gpu_count, nullptr);
    if (gpu_count == 0u) {
        vkDestroyInstance(impl->instance, nullptr);
#ifdef __ANDROID__
        impl->sc_bridge->release();
        impl->sc_bridge = nullptr;
#endif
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
    if (has_dev_ext(VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME) &&
        has_dev_ext(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME)) {
        dev_exts.push_back(VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME);
        dev_exts.push_back(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME);
        impl->has_ext_sem_fd = true;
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
#ifdef __ANDROID__
        impl->sc_bridge->release();
        impl->sc_bridge = nullptr;
#endif
        delete impl;
        return false;
    }
    vkGetDeviceQueue(impl->device, impl->queue_family, 0, &impl->queue);

    if (impl->has_ext_mem_fd) {
        impl->get_memory_fd = reinterpret_cast<PFN_vkGetMemoryFdKHR>(
            vkGetDeviceProcAddr(impl->device, "vkGetMemoryFdKHR"));
    }
    if (impl->has_ext_sem_fd) {
        impl->get_semaphore_fd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(
            vkGetDeviceProcAddr(impl->device, "vkGetSemaphoreFdKHR"));
        impl->import_semaphore_fd = reinterpret_cast<PFN_vkImportSemaphoreFdKHR>(
            vkGetDeviceProcAddr(impl->device, "vkImportSemaphoreFdKHR"));
        VkPhysicalDeviceExternalSemaphoreInfo ext_sem_info{};
        ext_sem_info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO;
        ext_sem_info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        VkExternalSemaphoreProperties ext_sem_props{};
        ext_sem_props.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
        vkGetPhysicalDeviceExternalSemaphoreProperties(
            impl->physical_device, &ext_sem_info, &ext_sem_props);
        if ((ext_sem_props.externalSemaphoreFeatures &
             VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT) != 0u &&
            impl->get_semaphore_fd != nullptr) {
            impl->sem_exportable = true;
        }
        if ((ext_sem_props.externalSemaphoreFeatures &
             VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT) != 0u &&
            impl->import_semaphore_fd != nullptr) {
            impl->sem_importable = true;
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
    cb_info.commandBufferCount = static_cast<uint32_t>(kMaxFramesInFlight);
    vkAllocateCommandBuffers(impl->device, &cb_info, impl->cmd_bufs.data());

    VkFenceCreateInfo fence_info{};
    fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fence_info.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (size_t i = 0; i < kMaxFramesInFlight; ++i) {
        vkCreateFence(impl->device, &fence_info, nullptr, &impl->fences[i]);
    }

    VkSemaphoreCreateInfo sem_info{};
    sem_info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (size_t i = 0; i < kMaxFramesInFlight; ++i) {
        vkCreateSemaphore(impl->device, &sem_info, nullptr, &impl->img_avail_sems[i]);
        if (impl->sem_importable) {
            if (vkCreateSemaphore(impl->device, &sem_info, nullptr, &impl->acquire_sems[i]) != VK_SUCCESS) {
                impl->acquire_sems[i] = VK_NULL_HANDLE;
                impl->sem_importable = false;
            }
        }
        if (impl->sem_exportable) {
            VkExportSemaphoreCreateInfo exp_sem_info{};
            exp_sem_info.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
            exp_sem_info.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
            VkSemaphoreCreateInfo exp_ci{};
            exp_ci.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
            exp_ci.pNext = &exp_sem_info;
            if (vkCreateSemaphore(impl->device, &exp_ci, nullptr, &impl->export_sems[i]) != VK_SUCCESS) {
                impl->export_sems[i] = VK_NULL_HANDLE;
                impl->sem_exportable = false;
            }
        }
    }

    impl_ = impl;
    vk_log("init_display OK");
#ifdef __ANDROID__
    __android_log_print(ANDROID_LOG_INFO, "wayland_core",
                        "vk+sc init_display OK (ext_mem_fd=%d dmabuf=%d sync_fd=%d)",
                        impl->has_ext_mem_fd ? 1 : 0,
                        impl->has_dmabuf_ext ? 1 : 0,
                        impl->sem_exportable ? 1 : 0);
#endif
    return true;
}

void EglRenderer::bind_wakeup(WakeupEventFd* wakeup) noexcept {
    if (impl_ != nullptr && impl_->sc_bridge != nullptr) {
        std::lock_guard<std::mutex> lock(impl_->sc_bridge->mtx);
        impl_->sc_bridge->wakeup = wakeup;
    }
}

void EglRenderer::configure_target(uint32_t width,
                                   uint32_t height,
                                   uint32_t refresh_mhz,
                                   bool hdr_enabled) noexcept {
    if (impl_ == nullptr) {
        return;
    }
    if (width > 0U && height > 0U) {
        impl_->desired_width = width;
        impl_->desired_height = height;
        if (impl_->dst_width == 0U || impl_->dst_height == 0U) {
            impl_->dst_width = width;
            impl_->dst_height = height;
        }
    }
    if (refresh_mhz > 0U) {
        impl_->desired_refresh_mhz = refresh_mhz;
    }
    impl_->hdr_enabled = hdr_enabled;
}

bool EglRenderer::is_ready() const noexcept {
    return impl_ != nullptr && impl_->device != VK_NULL_HANDLE;
}

bool EglRenderer::has_window() const noexcept {
    return impl_ != nullptr &&
           (impl_->current_window != nullptr || impl_->parent_sc != nullptr);
}

bool EglRenderer::can_export_dmabuf() const noexcept {
    if (impl_ == nullptr) {
        return false;
    }
#ifdef __ANDROID__
    return true;
#else
    return impl_->device != VK_NULL_HANDLE &&
           impl_->has_ext_mem_fd && impl_->get_memory_fd != nullptr;
#endif
}

bool EglRenderer::export_shared_dmabuf(uint64_t min_bytes,
                                       UniqueFd& out_fd,
                                       uint64_t& out_actual_bytes) noexcept {
    out_fd.reset();
    out_actual_bytes = 0;
    if (impl_ == nullptr || min_bytes == 0u || min_bytes > kMaxExportBytes) {
        return false;
    }

#ifdef __ANDROID__
    if (impl_->desired_width > 0U && impl_->desired_height > 0U) {
        const uint64_t tight_bytes =
            static_cast<uint64_t>(impl_->desired_width) *
            static_cast<uint64_t>(impl_->desired_height) *
            static_cast<uint64_t>(4U);
        const uint64_t max_frame_bytes = std::min<uint64_t>(
            kMaxExportBytes,
            std::max<uint64_t>(tight_bytes * 2U,
                               tight_bytes + static_cast<uint64_t>(16U * 1024U * 1024U)));
        if (min_bytes >= tight_bytes && min_bytes <= max_frame_bytes) {
            if (impl_->export_ahb_dmabuf(min_bytes, out_fd, out_actual_bytes)) {
                return true;
            }
        }
    }
#endif

    if (impl_->device == VK_NULL_HANDLE || !impl_->has_ext_mem_fd ||
        impl_->get_memory_fd == nullptr) {
        return false;
    }

    // Find or reclaim a Vulkan OPAQUE_FD export pool slot for non-AHB allocations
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
        std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);
        impl_->wait_in_flight_fences();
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
#ifdef __ANDROID__
    // Advertise 8-bit RGBA/RGBX and BGRA/BGRX in SDR mode (Turnip Vulkan Wayland
    // WSI mandates ARGB8888/XRGB8888 for surface support); include 10-bit
    // ABGR2101010/XBGR2101010 in HDR10 mode matching R10G10B10A2_UNORM.
    std::vector<FormatModifier> out;
    if (impl_ != nullptr && impl_->hdr_enabled) {
        out.push_back(FormatModifier{0x30334241u, kModLinear});
        out.push_back(FormatModifier{0x30334241u, kModInvalid});
        out.push_back(FormatModifier{0x30334258u, kModLinear});
        out.push_back(FormatModifier{0x30334258u, kModInvalid});
    }
    constexpr uint32_t kSdrFormats[] = {
        0x34324241u,  // ABGR8888
        0x34324258u,  // XBGR8888
        0x34325241u,  // ARGB8888
        0x34325258u,  // XRGB8888
    };
    for (uint32_t fmt : kSdrFormats) {
        out.push_back(FormatModifier{fmt, kModLinear});
        out.push_back(FormatModifier{fmt, kModInvalid});
    }
    return out;
#else
    constexpr uint32_t kFormats[] = {
        0x34324241u,  // ABGR8888
        0x34324258u,  // XBGR8888
        0x34325241u,  // ARGB8888
        0x34325258u,  // XRGB8888
        0x30334241u,  // ABGR2101010
        0x30334258u,  // XBGR2101010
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
#endif
}

wc_status_t EglRenderer::set_window(ANativeWindow* window,
                                    uint32_t width,
                                    uint32_t height) noexcept {
    bool inferred_hdr = false;
#ifdef __ANDROID__
    if (window != nullptr) {
        inferred_hdr =
            (ANativeWindow_getFormat(window) == AHARDWAREBUFFER_FORMAT_R10G10B10A2_UNORM);
    }
#endif
    return set_surface_control(nullptr, window, width, height, width, height, 0U, inferred_hdr);
}

wc_status_t EglRenderer::set_surface_control(ASurfaceControl* surface_control,
                                             ANativeWindow* window,
                                             uint32_t width,
                                             uint32_t height,
                                             uint32_t dst_width,
                                             uint32_t dst_height,
                                             uint32_t refresh_mhz,
                                             bool hdr_enabled) noexcept {
    vk_log("set_surface_control(sc=%p, win=%p, %ux%u -> %ux%u, hz=%u, hdr=%d)",
           static_cast<void*>(surface_control), static_cast<void*>(window),
           width, height, dst_width, dst_height, refresh_mhz, hdr_enabled ? 1 : 0);
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE) {
        return (surface_control == nullptr && window == nullptr) ? WC_OK : WC_ERR_EGL;
    }

    impl_->discard_pending_vk_job();
    std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);
#ifdef __ANDROID__
    impl_->retire_scanout_layer();
#endif
    impl_->destroy_vk_surface_and_swapchain();
    impl_->release_window_ref();
    impl_->parent_sc = nullptr;

    if (surface_control == nullptr && window == nullptr) {
        return WC_OK;
    }

#ifdef __ANDROID__
    if (window != nullptr) {
        ANativeWindow_acquire(window);
    }
#endif
    impl_->current_window = window;
    impl_->parent_sc = surface_control;
    if (width > 0U && height > 0U) {
        impl_->desired_width = width;
        impl_->desired_height = height;
    }
    impl_->dst_width = (dst_width > 0U) ? dst_width : impl_->desired_width;
    impl_->dst_height = (dst_height > 0U) ? dst_height : impl_->desired_height;
    if (refresh_mhz > 0U) {
        impl_->desired_refresh_mhz = refresh_mhz;
    }
    impl_->hdr_enabled = hdr_enabled;

#ifdef __ANDROID__
    __android_log_print(
        ANDROID_LOG_INFO, "wayland_core",
        "set_surface_control OK sc=%p win=%p buf=%ux%u dst=%ux%u hz=%u hdr=%d",
        static_cast<void*>(surface_control), static_cast<void*>(window),
        impl_->desired_width, impl_->desired_height,
        impl_->dst_width, impl_->dst_height,
        impl_->desired_refresh_mhz, hdr_enabled ? 1 : 0);
    return WC_OK;
#else
    return impl_->ensure_swapchain_ready() ? WC_OK : WC_ERR_EGL;
#endif
}

void EglRenderer::notify_output_resize(uint32_t width,
                                       uint32_t height,
                                       uint32_t refresh_mhz) noexcept {
    if (impl_ == nullptr || width == 0u || height == 0u) {
        return;
    }
    impl_->desired_width = width;
    impl_->desired_height = height;
    if (impl_->dst_width == 0U || impl_->dst_height == 0U) {
        impl_->dst_width = width;
        impl_->dst_height = height;
    }
    if (refresh_mhz > 0U) {
        impl_->desired_refresh_mhz = refresh_mhz;
    }
#ifdef __ANDROID__
    impl_->sc_geo_valid = false;
#endif
    if (impl_->swapchain != VK_NULL_HANDLE &&
        (impl_->swapchain_width != width || impl_->swapchain_height != height)) {
        impl_->swapchain_dirty = true;
    }
}

void EglRenderer::set_output_viewport(uint32_t dst_width,
                                      uint32_t dst_height) noexcept {
    if (impl_ == nullptr || dst_width == 0U || dst_height == 0U) {
        return;
    }
    impl_->dst_width = dst_width;
    impl_->dst_height = dst_height;
#ifdef __ANDROID__
    impl_->sc_geo_valid = false;
#endif
}

void EglRenderer::register_dmabuf_uid(uint64_t uid, int dmabuf_fd) noexcept {
#ifdef __ANDROID__
    if (impl_ == nullptr || uid == 0ULL || dmabuf_fd < 0) {
        return;
    }
    struct stat st{};
    if (::fstat(dmabuf_fd, &st) != 0) {
        return;
    }
    size_t slot_idx = 0;
    if (!impl_->find_ahb_slot_by_stat(st, slot_idx)) {
        return;
    }
    for (auto& binding : impl_->uid_bindings) {
        if (!binding.occupied) {
            binding.occupied = true;
            binding.uid = uid;
            binding.slot_index = slot_idx;
            impl_->ahb_pool[slot_idx].wl_refs += 1U;
            impl_->ahb_pool[slot_idx].had_wl_binding = true;
            impl_->ahb_pool[slot_idx].last_used = ++impl_->use_counter;
            return;
        }
    }
#else
    (void)uid;
    (void)dmabuf_fd;
#endif
}

bool EglRenderer::try_direct_scanout(PendingCommit& commit) noexcept {
#ifdef __ANDROID__
    if (impl_ == nullptr || commit.dmabuf == nullptr) {
        return false;
    }
    if (impl_->parent_sc == nullptr && impl_->current_window == nullptr) {
        return false;
    }
    const DmabufDesc& buf = *commit.dmabuf;
    vk_log("try_direct_scanout: uid=%llu %ux%u fmt=0x%x mod=0x%llx planes=%u off=%u stride=%u y_inv=%d",
           static_cast<unsigned long long>(buf.uid),
           buf.width, buf.height, buf.format,
           static_cast<unsigned long long>(buf.modifier),
           buf.num_planes, buf.planes[0].offset, buf.planes[0].stride,
           buf.y_invert ? 1 : 0);
    if (buf.num_planes != 1U || !buf.planes[0].fd.valid() ||
        buf.planes[0].offset != 0U ||
        buf.width == 0U || buf.height == 0U) {
        return false;
    }

    // Fast path: check uid_bindings first, fallback to fstat inode lookup
    size_t slot_idx = SIZE_MAX;
    for (const auto& binding : impl_->uid_bindings) {
        if (binding.occupied && binding.uid == buf.uid &&
            binding.slot_index < impl_->ahb_pool.size() &&
            impl_->ahb_pool[binding.slot_index].occupied) {
            slot_idx = binding.slot_index;
            break;
        }
    }
    if (slot_idx == SIZE_MAX) {
        struct stat st{};
        if (::fstat(buf.planes[0].fd.get(), &st) != 0 ||
            !impl_->find_ahb_slot_by_stat(st, slot_idx)) {
            return false;
        }
    }

    auto& slot = impl_->ahb_pool[slot_idx];
    if (slot.ahb == nullptr ||
        buf.width != slot.width ||
        buf.height == 0U ||
        buf.height > slot.alloc_height ||
        buf.planes[0].stride != slot.stride_bytes) {
        if ((impl_->vk_frames % 120U) == 0U) {
            __android_log_print(
                ANDROID_LOG_INFO, "wayland_core",
                "direct scanout miss uid=%llu: dmabuf(%ux%u stride=%u) vs AHB(%ux%u stride=%u) -> Vulkan fallback",
                static_cast<unsigned long long>(buf.uid),
                buf.width, buf.height, buf.planes[0].stride,
                slot.width, slot.height, slot.stride_bytes);
        }
        return false;
    }

    bool is_hdr10 = false;
    if (!is_direct_format_match(buf.format, slot.ahb_format, is_hdr10)) {
        if (!impl_->hdr_enabled) {
            if (buf.format == 0x34324241u || buf.format == 0x34324258u) {
                impl_->preferred_sdr_ahb_fmt = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
            } else if (buf.format == 0x34325241u || buf.format == 0x34325258u) {
                impl_->preferred_sdr_ahb_fmt = kAhbFormatBgra8888;
            }
        }
        return false;
    }

    impl_->discard_pending_vk_job();
    std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);

    if (!impl_->ensure_scanout_layer()) {
        return false;
    }

    // Disconnect lazy Vulkan fallback surface if it was previously active so
    // BLASTBufferQueue holds 0 buffers and never competes with sc_layer.
    if (impl_->surface != VK_NULL_HANDLE || impl_->swapchain != VK_NULL_HANDLE) {
        impl_->destroy_vk_surface_and_swapchain();
    }

    auto* new_node = new (std::nothrow) ScanoutHoldNode();
    if (new_node == nullptr) {
        return false;
    }

    ASurfaceTransaction* txn = ASurfaceTransaction_create();
    if (txn == nullptr) {
        delete new_node;
        return false;
    }

    if (!impl_->sc_visible) {
        ASurfaceTransaction_setZOrder(txn, impl_->sc_layer, 1);
        ASurfaceTransaction_setVisibility(
            txn, impl_->sc_layer, ASURFACE_TRANSACTION_VISIBILITY_SHOW);
        ASurfaceTransaction_setBufferTransparency(
            txn, impl_->sc_layer, ASURFACE_TRANSACTION_TRANSPARENCY_OPAQUE);
        impl_->sc_visible = true;
    }

    const ADataSpace target_ds = is_hdr10 ? ADATASPACE_BT2020_PQ : ADATASPACE_SRGB;
    if (impl_->sc_last_dataspace != target_ds) {
        ASurfaceTransaction_setBufferDataSpace(txn, impl_->sc_layer, target_ds);
        impl_->sc_last_dataspace = target_ds;
    }

    const uint32_t target_dst_w = (impl_->dst_width > 0U) ? impl_->dst_width : buf.width;
    const uint32_t target_dst_h = (impl_->dst_height > 0U) ? impl_->dst_height : buf.height;
    const int32_t target_transform =
        buf.y_invert ? ANATIVEWINDOW_TRANSFORM_MIRROR_VERTICAL : ANATIVEWINDOW_TRANSFORM_IDENTITY;
    if (!impl_->sc_geo_valid ||
        impl_->sc_last_src_w != buf.width ||
        impl_->sc_last_src_h != buf.height ||
        impl_->sc_last_dst_w != target_dst_w ||
        impl_->sc_last_dst_h != target_dst_h ||
        impl_->sc_last_transform != target_transform) {
        ARect src_rect{0, 0, static_cast<int32_t>(buf.width), static_cast<int32_t>(buf.height)};
        ARect dst_rect{0, 0, static_cast<int32_t>(target_dst_w), static_cast<int32_t>(target_dst_h)};
        ASurfaceTransaction_setGeometry(
            txn, impl_->sc_layer, src_rect, dst_rect, target_transform);
        impl_->sc_geo_valid = true;
        impl_->sc_last_src_w = buf.width;
        impl_->sc_last_src_h = buf.height;
        impl_->sc_last_dst_w = target_dst_w;
        impl_->sc_last_dst_h = target_dst_h;
        impl_->sc_last_transform = target_transform;
    }

    if (impl_->desired_refresh_mhz > 0U &&
        impl_->sc_last_refresh_mhz != impl_->desired_refresh_mhz) {
        const float hz = static_cast<float>(impl_->desired_refresh_mhz) / 1000.0f;
        ASurfaceTransaction_setFrameRate(
            txn, impl_->sc_layer, hz, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_DEFAULT);
        impl_->sc_last_refresh_mhz = impl_->desired_refresh_mhz;
    }

    ARect dmg_rect{0, 0, static_cast<int32_t>(buf.width), static_cast<int32_t>(buf.height)};
    if (!commit.full_damage && commit.damage_w > 0 && commit.damage_h > 0) {
        const int32_t bw = static_cast<int32_t>(buf.width);
        const int32_t bh = static_cast<int32_t>(buf.height);
        const int32_t x0 = std::clamp(commit.damage_x, 0, bw);
        const int32_t y0 = std::clamp(commit.damage_y, 0, bh);
        const int32_t x1 = std::clamp(commit.damage_x + commit.damage_w, x0, bw);
        const int32_t y1 = std::clamp(commit.damage_y + commit.damage_h, y0, bh);
        if (x1 > x0 && y1 > y0) {
            dmg_rect = ARect{x0, y0, x1, y1};
        }
    }
    ASurfaceTransaction_setDamageRegion(txn, impl_->sc_layer, &dmg_rect, 1U);

    int acquire_fd = commit.acquire_fence.valid() ? commit.acquire_fence.release() : -1;
#if WC_HAVE_LINUX_DMABUF_SYNC && defined(DMA_BUF_IOCTL_EXPORT_SYNC_FILE)
    if (acquire_fd < 0 && buf.planes[0].fd.valid()) {
        struct dma_buf_export_sync_file exp_sync{};
        exp_sync.flags = DMA_BUF_SYNC_READ;
        exp_sync.fd = -1;
        if (::ioctl(buf.planes[0].fd.get(), DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &exp_sync) == 0 &&
            exp_sync.fd >= 0) {
            acquire_fd = exp_sync.fd;
        }
    }
#endif
    ASurfaceTransaction_setBuffer(txn, impl_->sc_layer, slot.ahb, acquire_fd);

    // Park the previous latched buffer so its release fence is harvested in OnComplete
    impl_->park_latched_for_retirement(txn);

    AHardwareBuffer_acquire(slot.ahb);
    slot.sf_refs += 1U;
    slot.last_used = ++impl_->use_counter;

    new_node->buffer_uid = commit.buffer_uid;
    new_node->ahb_slot_index = slot_idx;
    new_node->ahb = slot.ahb;
    new_node->attach_resources(commit.buffer_res, commit.release_res);
    commit.buffer_res = nullptr;
    commit.release_res = nullptr;
    impl_->latched_node = new_node;

    ASurfaceTransaction_apply(txn);
    ASurfaceTransaction_delete(txn);

    if ((impl_->sc_frames++ % 120U) == 0U) {
        vk_log("sc direct zero-copy present pool[%zu] %ux%u->%ux%u hdr=%d",
               slot_idx, buf.width, buf.height, target_dst_w, target_dst_h, is_hdr10 ? 1 : 0);
        __android_log_print(
            ANDROID_LOG_INFO, "wayland_core",
            "sc ZERO-COPY scanout pool[%zu] (%ux%u -> %ux%u stride=%u hdr=%d)",
            slot_idx, buf.width, buf.height, target_dst_w, target_dst_h,
            slot.stride_bytes, is_hdr10 ? 1 : 0);
    }
    return true;
#else
    (void)commit;
    return false;
#endif
}

void EglRenderer::drain_scanout_releases(ExplicitSyncManager* sync_mgr) noexcept {
    if (impl_ == nullptr || impl_->sc_bridge == nullptr) {
        return;
    }
    std::vector<CompletedScanoutItem> batch{};
    {
        std::lock_guard<std::mutex> lock(impl_->sc_bridge->mtx);
        if (impl_->sc_bridge->completed.empty()) {
            return;
        }
        batch.swap(impl_->sc_bridge->completed);
    }

    for (auto& item : batch) {
        ScanoutHoldNode* matched = nullptr;
        for (auto it = impl_->retiring_nodes.begin(); it != impl_->retiring_nodes.end(); ++it) {
            if (*it != nullptr && (*it)->ticket_id == item.ticket_id) {
                matched = *it;
                impl_->retiring_nodes.erase(it);
                break;
            }
        }
        if (matched == nullptr) {
            continue;
        }
#ifdef __ANDROID__
        if (matched->ahb != nullptr) {
            AHardwareBuffer_release(matched->ahb);
            matched->ahb = nullptr;
        }
        if (matched->ahb_slot_index < impl_->ahb_pool.size()) {
            auto& slot = impl_->ahb_pool[matched->ahb_slot_index];
            if (slot.sf_refs > 0U) {
                --slot.sf_refs;
            }
            if (slot.occupied && slot.sf_refs == 0U &&
                slot.wl_refs == 0U && slot.had_wl_binding) {
                impl_->destroy_ahb_slot(slot);
            }
        }
#endif

        wl_resource* buf_res = matched->buffer_res;
        wl_resource* rel_res = matched->release_res;
        matched->detach_listeners();
        delete matched;

        if (sync_mgr != nullptr) {
            sync_mgr->complete_buffer_release(buf_res, rel_res, std::move(item.release_fence));
        }
    }
}

bool EglRenderer::submit_vk_frame(PendingCommit& commit) noexcept {
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE || commit.dmabuf == nullptr) {
        return false;
    }
    const DmabufDesc& buf = *commit.dmabuf;
    if (buf.num_planes == 0U || !buf.planes[0].fd.valid() ||
        buf.width == 0U || buf.height == 0U) {
        return false;
    }

    UniqueFd dup_fd = buf.planes[0].fd.dup_cloexec();
    if (!dup_fd.valid()) {
        return false;
    }

    auto* node = new (std::nothrow) ScanoutHoldNode();
    if (node == nullptr) {
        return false;
    }

    const uint64_t tid = ++impl_->next_ticket_id;
    node->ticket_id = tid;
    node->buffer_uid = commit.buffer_uid;
    node->ahb_slot_index = SIZE_MAX;
    node->attach_resources(commit.buffer_res, commit.release_res);
    commit.buffer_res = nullptr;
    commit.release_res = nullptr;
    impl_->retiring_nodes.push_back(node);

    impl_->ensure_vk_worker_started();

    VkRenderJob job{};
    job.ticket_id = tid;
    job.buffer_uid = buf.uid;
    job.width = buf.width;
    job.height = buf.height;
    job.format = buf.format;
    job.modifier = buf.modifier;
    job.offset = buf.planes[0].offset;
    job.stride = buf.planes[0].stride;
    job.y_invert = buf.y_invert;
    job.dmabuf_fd = std::move(dup_fd);
    job.acquire_fence = std::move(commit.acquire_fence);
#if WC_HAVE_LINUX_DMABUF_SYNC && defined(DMA_BUF_IOCTL_EXPORT_SYNC_FILE)
    if (!job.acquire_fence.valid() && buf.planes[0].fd.valid()) {
        struct dma_buf_export_sync_file exp_sync{};
        exp_sync.flags = DMA_BUF_SYNC_READ;
        exp_sync.fd = -1;
        if (::ioctl(buf.planes[0].fd.get(), DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &exp_sync) == 0 &&
            exp_sync.fd >= 0) {
            job.acquire_fence.reset(exp_sync.fd);
        }
    }
#endif

    uint64_t superseded_ticket = 0ULL;
    {
        std::lock_guard<std::mutex> lock(impl_->vk_job_mtx);
        if (impl_->has_pending_vk_job) {
            superseded_ticket = impl_->pending_vk_job.ticket_id;
        }
        impl_->pending_vk_job = std::move(job);
        impl_->has_pending_vk_job = true;
    }
    impl_->vk_job_cv.notify_one();

    if (superseded_ticket != 0ULL) {
        impl_->push_completed_ticket(superseded_ticket, UniqueFd{});
    }
    return true;
}

bool EglRenderer::render_frame(const DmabufDesc& buf,
                               int32_t /*damage_x*/,
                               int32_t /*damage_y*/,
                               int32_t /*damage_w*/,
                               int32_t /*damage_h*/,
                               bool /*full_damage*/,
                               UniqueFd& out_release_fence) noexcept {
    out_release_fence.reset();
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE) {
        return false;
    }
    std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);
    UniqueFd acquire_fence{};
#if WC_HAVE_LINUX_DMABUF_SYNC && defined(DMA_BUF_IOCTL_EXPORT_SYNC_FILE)
    if (buf.num_planes > 0U && buf.planes[0].fd.valid()) {
        struct dma_buf_export_sync_file exp_sync{};
        exp_sync.flags = DMA_BUF_SYNC_READ;
        exp_sync.fd = -1;
        if (::ioctl(buf.planes[0].fd.get(), DMA_BUF_IOCTL_EXPORT_SYNC_FILE, &exp_sync) == 0 &&
            exp_sync.fd >= 0) {
            acquire_fence.reset(exp_sync.fd);
        }
    }
#endif
    return impl_->render_frame_dmabuf(buf, std::move(acquire_fence), out_release_fence);
}

bool EglRenderer::Impl::render_frame_dmabuf(const DmabufDesc& buf,
                                            UniqueFd acquire_fence,
                                            UniqueFd& out_release_fence) noexcept {
    out_release_fence.reset();
    if (device == VK_NULL_HANDLE) {
        return false;
    }

#ifdef __ANDROID__
    if (sc_layer != nullptr) {
        retire_scanout_layer();
    }
#endif
    if (!ensure_swapchain_ready()) {
        return false;
    }

    VkImageCacheEntry* src = get_or_import_entry(buf);
    if (src == nullptr) {
        return false;
    }

    const size_t cur = frame_idx;
    vkWaitForFences(device, 1, &fences[cur], VK_TRUE, UINT64_MAX);

    if (src->kind == CacheEntryKind::kMmapFallback) {
        const size_t other = (cur + 1u) % kMaxFramesInFlight;
        vkWaitForFences(device, 1, &fences[other], VK_TRUE, UINT64_MAX);
        const VkDeviceSize needed =
            static_cast<VkDeviceSize>(buf.width) * buf.height * 4u;
        if (!ensure_staging_buffer(needed)) {
            return false;
        }
        void* mapped = nullptr;
        if (vkMapMemory(device, staging_mem, 0, needed, 0, &mapped) != VK_SUCCESS ||
            mapped == nullptr) {
            return false;
        }
        dmabuf_sync_read(buf.planes[0].fd.get(), true);
        const auto* src_base = static_cast<const uint8_t*>(src->mmap_ptr) + buf.planes[0].offset;
        auto* dst_base = static_cast<uint8_t*>(mapped);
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
        vkUnmapMemory(device, staging_mem);
    }

    uint32_t img_idx = 0;
    VkResult res = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX,
                                         img_avail_sems[cur], VK_NULL_HANDLE, &img_idx);
    if (res == VK_ERROR_OUT_OF_DATE_KHR) {
        if (!build_swapchain(desired_width, desired_height)) {
            return false;
        }
        res = vkAcquireNextImageKHR(device, swapchain, UINT64_MAX,
                                    img_avail_sems[cur], VK_NULL_HANDLE, &img_idx);
    }
    if ((res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) ||
        img_idx >= swapchain_images.size() ||
        img_idx >= render_done_sems.size()) {
        return false;
    }

    VkImage dst = swapchain_images[img_idx];
    const bool direct_match = !buf.y_invert &&
                              src->format == swapchain_format &&
                              src->width == swapchain_width &&
                              src->height == swapchain_height;
    if ((src->kind == CacheEntryKind::kPoolBuffer ||
         src->kind == CacheEntryKind::kImportedBuffer ||
         src->kind == CacheEntryKind::kMmapFallback) &&
        !direct_match && src->image == VK_NULL_HANDLE) {
        if (!create_device_local_image(src->width, src->height, src->format,
                                              src->image, src->memory)) {
            return false;
        }
    }

    vkResetFences(device, 1, &fences[cur]);

    VkCommandBuffer cmd = cmd_bufs[cur];
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo begin_info{};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &begin_info);

    if (src->kind == CacheEntryKind::kPoolBuffer ||
        src->kind == CacheEntryKind::kImportedBuffer ||
        src->kind == CacheEntryKind::kMmapFallback) {
        VkBuffer src_vk_buf = VK_NULL_HANDLE;
        if (src->kind == CacheEntryKind::kPoolBuffer) {
            src_vk_buf = export_pool[src->pool_index].buffer;
        } else if (src->kind == CacheEntryKind::kImportedBuffer) {
            src_vk_buf = src->buffer;
        } else {
            src_vk_buf = staging_buf;
        }
        VkBufferImageCopy buf_copy{};
        if (src->kind == CacheEntryKind::kPoolBuffer ||
            src->kind == CacheEntryKind::kImportedBuffer) {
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
            vkCmdPipelineBarrier(cmd,
                                 VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 1, &to_dst);

            vkCmdCopyBufferToImage(cmd, src_vk_buf, dst,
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

            vkCmdPipelineBarrier(cmd,
                                 VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, nullptr, 0, nullptr, 2, pre_barriers);

            vkCmdCopyBufferToImage(cmd, src_vk_buf, src->image,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &buf_copy);

            VkImageMemoryBarrier mid_barrier{};
            mid_barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
            mid_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            mid_barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
            mid_barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            mid_barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            mid_barrier.image = src->image;
            mid_barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
            vkCmdPipelineBarrier(cmd,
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
                blit.dstOffsets[0] = {0, static_cast<int32_t>(swapchain_height), 0};
                blit.dstOffsets[1] = {static_cast<int32_t>(swapchain_width), 0, 1};
            } else {
                blit.dstOffsets[0] = {0, 0, 0};
                blit.dstOffsets[1] = {static_cast<int32_t>(swapchain_width),
                                      static_cast<int32_t>(swapchain_height), 1};
            }
            vkCmdBlitImage(cmd,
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

        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, nullptr, 0, nullptr, 2, barriers);

        if (direct_match) {
            VkImageCopy copy{};
            copy.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            copy.extent = {src->width, src->height, 1};
            vkCmdCopyImage(cmd,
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
                blit.dstOffsets[0] = {0, static_cast<int32_t>(swapchain_height), 0};
                blit.dstOffsets[1] = {static_cast<int32_t>(swapchain_width), 0, 1};
            } else {
                blit.dstOffsets[0] = {0, 0, 0};
                blit.dstOffsets[1] = {static_cast<int32_t>(swapchain_width),
                                      static_cast<int32_t>(swapchain_height), 1};
            }
            vkCmdBlitImage(cmd,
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

    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &present_barrier);

    vkEndCommandBuffer(cmd);

    const std::array<VkSemaphore, 2> sig_sems = {
        render_done_sems[img_idx],
        export_sems[cur],
    };
    const uint32_t sig_count =
        (sem_exportable && export_sems[cur] != VK_NULL_HANDLE) ? 2u : 1u;

    std::array<VkSemaphore, 2> wait_sems = {
        img_avail_sems[cur],
        VK_NULL_HANDLE,
    };
    const std::array<VkPipelineStageFlags, 2> wait_stages = {
        VK_PIPELINE_STAGE_TRANSFER_BIT,
        VK_PIPELINE_STAGE_TRANSFER_BIT,
    };
    uint32_t wait_count = 1u;
    if (acquire_fence.valid() && sem_importable &&
        import_semaphore_fd != nullptr && acquire_sems[cur] != VK_NULL_HANDLE) {
        VkImportSemaphoreFdInfoKHR imp_sem{};
        imp_sem.sType = VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR;
        imp_sem.semaphore = acquire_sems[cur];
        imp_sem.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
        imp_sem.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        imp_sem.fd = acquire_fence.get();
        if (import_semaphore_fd(device, &imp_sem) == VK_SUCCESS) {
            (void)acquire_fence.release();
            wait_sems[1] = acquire_sems[cur];
            wait_count = 2u;
        }
    }

    VkSubmitInfo submit_info{};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.waitSemaphoreCount = wait_count;
    submit_info.pWaitSemaphores = wait_sems.data();
    submit_info.pWaitDstStageMask = wait_stages.data();
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &cmd;
    submit_info.signalSemaphoreCount = sig_count;
    submit_info.pSignalSemaphores = sig_sems.data();

    if (vkQueueSubmit(queue, 1, &submit_info, fences[cur]) != VK_SUCCESS) {
        return false;
    }

    if (sig_count == 2u) {
        export_release_fence_if_supported(cur, out_release_fence);
    }

    VkPresentInfoKHR present_info{};
    present_info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present_info.waitSemaphoreCount = 1;
    present_info.pWaitSemaphores = &render_done_sems[img_idx];
    present_info.swapchainCount = 1;
    present_info.pSwapchains = &swapchain;
    present_info.pImageIndices = &img_idx;

    res = vkQueuePresentKHR(queue, &present_info);
    frame_idx = (cur + 1u) % kMaxFramesInFlight;
    if (res == VK_ERROR_OUT_OF_DATE_KHR || res == VK_SUBOPTIMAL_KHR) {
        swapchain_dirty = true;
    }
    if ((vk_frames++ % 120u) == 0u || (res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR)) {
        vk_log("vk fallback present res=%d kind=%u (%ux%u)",
               static_cast<int>(res), static_cast<unsigned>(src->kind), src->width, src->height);
#ifdef __ANDROID__
        __android_log_print(ANDROID_LOG_INFO, "wayland_core",
                            "vk fallback present res=%d kind=%u (%ux%u)",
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
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE || data == nullptr ||
        width == 0u || height == 0u || stride < width * 4u) {
        return false;
    }
    std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);

#ifdef __ANDROID__
    if (impl_->sc_layer != nullptr) {
        impl_->retire_scanout_layer();
    }
#endif
    if (!impl_->ensure_swapchain_ready()) {
        return false;
    }

    const size_t cur = impl_->frame_idx;
    const size_t other = (cur + 1u) % kMaxFramesInFlight;
    vkWaitForFences(impl_->device, 1, &impl_->fences[cur], VK_TRUE, UINT64_MAX);
    vkWaitForFences(impl_->device, 1, &impl_->fences[other], VK_TRUE, UINT64_MAX);

    uint32_t copy_w = std::min(width, impl_->swapchain_width);
    uint32_t copy_h = std::min(height, impl_->swapchain_height);
    VkDeviceSize needed = static_cast<VkDeviceSize>(copy_w) * copy_h * 4u;

    if (!impl_->ensure_staging_buffer(needed)) {
        return false;
    }

    void* mapped = nullptr;
    if (vkMapMemory(impl_->device, impl_->staging_mem, 0, needed, 0, &mapped) != VK_SUCCESS ||
        mapped == nullptr) {
        return false;
    }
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

    uint32_t img_idx = 0;
    VkResult res = vkAcquireNextImageKHR(impl_->device, impl_->swapchain, UINT64_MAX,
                                         impl_->img_avail_sems[cur], VK_NULL_HANDLE, &img_idx);
    if (res == VK_ERROR_OUT_OF_DATE_KHR) {
        if (!impl_->build_swapchain(impl_->desired_width, impl_->desired_height)) {
            return false;
        }
        copy_w = std::min(width, impl_->swapchain_width);
        copy_h = std::min(height, impl_->swapchain_height);
        res = vkAcquireNextImageKHR(impl_->device, impl_->swapchain, UINT64_MAX,
                                    impl_->img_avail_sems[cur], VK_NULL_HANDLE, &img_idx);
    }
    if ((res != VK_SUCCESS && res != VK_SUBOPTIMAL_KHR) ||
        img_idx >= impl_->swapchain_images.size() ||
        img_idx >= impl_->render_done_sems.size()) {
        return false;
    }

    vkResetFences(impl_->device, 1, &impl_->fences[cur]);

    VkImage dst = impl_->swapchain_images[img_idx];
    VkCommandBuffer cmd = impl_->cmd_bufs[cur];
    vkResetCommandBuffer(cmd, 0);
    VkCommandBufferBeginInfo begin_info{};
    begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(cmd, &begin_info);

    VkImageMemoryBarrier to_dst{};
    to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_dst.srcAccessMask = 0;
    to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_dst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_dst.image = dst;
    to_dst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &to_dst);

    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {copy_w, copy_h, 1};
    vkCmdCopyBufferToImage(cmd, impl_->staging_buf, dst,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    VkImageMemoryBarrier to_present{};
    to_present.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    to_present.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    to_present.dstAccessMask = 0;
    to_present.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    to_present.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    to_present.image = dst;
    to_present.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cmd,
                         VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &to_present);

    vkEndCommandBuffer(cmd);

    VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo submit_info{};
    submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit_info.waitSemaphoreCount = 1;
    submit_info.pWaitSemaphores = &impl_->img_avail_sems[cur];
    submit_info.pWaitDstStageMask = &wait_stage;
    submit_info.commandBufferCount = 1;
    submit_info.pCommandBuffers = &cmd;
    submit_info.signalSemaphoreCount = 1;
    submit_info.pSignalSemaphores = &impl_->render_done_sems[img_idx];
    if (vkQueueSubmit(impl_->queue, 1, &submit_info, impl_->fences[cur]) != VK_SUCCESS) {
        return false;
    }

    VkPresentInfoKHR present_info{};
    present_info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    present_info.waitSemaphoreCount = 1;
    present_info.pWaitSemaphores = &impl_->render_done_sems[img_idx];
    present_info.swapchainCount = 1;
    present_info.pSwapchains = &impl_->swapchain;
    present_info.pImageIndices = &img_idx;
    res = vkQueuePresentKHR(impl_->queue, &present_info);
    impl_->frame_idx = (cur + 1u) % kMaxFramesInFlight;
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
#ifdef __ANDROID__
    for (auto& binding : impl_->uid_bindings) {
        if (binding.occupied && binding.uid == uid) {
            const size_t slot_idx = binding.slot_index;
            binding.occupied = false;
            binding.uid = 0;
            binding.slot_index = 0;
            if (slot_idx < impl_->ahb_pool.size()) {
                auto& slot = impl_->ahb_pool[slot_idx];
                if (slot.wl_refs > 0U) {
                    --slot.wl_refs;
                }
                if (slot.occupied && slot.wl_refs == 0U && slot.sf_refs == 0U) {
                    impl_->destroy_ahb_slot(slot);
                }
            }
        }
    }
#endif
    bool found_vk_cache = false;
    for (const auto& entry : impl_->cache) {
        if (entry.occupied && entry.uid == uid) {
            found_vk_cache = true;
            break;
        }
    }
    if (found_vk_cache) {
        std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);
        impl_->wait_in_flight_fences();
        for (auto& entry : impl_->cache) {
            if (entry.occupied && entry.uid == uid) {
                impl_->destroy_cache_entry(entry, true);
            }
        }
    }
}

void EglRenderer::purge_all_images() noexcept {
    if (impl_ == nullptr || impl_->device == VK_NULL_HANDLE) {
        return;
    }
    impl_->discard_pending_vk_job();
    std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);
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
#ifdef __ANDROID__
    for (auto& binding : impl_->uid_bindings) {
        binding = UidAhbBinding{};
    }
    for (auto& slot : impl_->ahb_pool) {
        if (slot.occupied) {
            slot.wl_refs = 0U;
            if (slot.sf_refs == 0U) {
                impl_->destroy_ahb_slot(slot);
            } else {
                slot.had_wl_binding = true;
            }
        }
    }
#endif
}

void EglRenderer::on_client_disconnected() noexcept {
    if (impl_ == nullptr) {
        return;
    }
    impl_->discard_pending_vk_job();
    std::lock_guard<std::mutex> exec_lock(impl_->vk_exec_mtx);
    for (ScanoutHoldNode* node : impl_->retiring_nodes) {
        if (node != nullptr) {
            node->detach_listeners();
            node->buffer_res = nullptr;
            node->release_res = nullptr;
        }
    }
#ifdef __ANDROID__
    if (impl_->latched_node != nullptr) {
        impl_->latched_node->detach_listeners();
        impl_->latched_node->buffer_res = nullptr;
        impl_->latched_node->release_res = nullptr;
    }
    impl_->retire_scanout_layer();
#endif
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
void EglRenderer::bind_wakeup(WakeupEventFd*) noexcept {}
void EglRenderer::configure_target(uint32_t, uint32_t, uint32_t, bool) noexcept {}
bool EglRenderer::is_ready() const noexcept { return false; }
bool EglRenderer::has_window() const noexcept { return false; }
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
wc_status_t EglRenderer::set_surface_control(ASurfaceControl* sc, ANativeWindow* window,
                                             uint32_t, uint32_t, uint32_t, uint32_t,
                                             uint32_t, bool) noexcept {
    return (sc == nullptr && window == nullptr) ? WC_OK : WC_ERR_EGL;
}
void EglRenderer::notify_output_resize(uint32_t, uint32_t, uint32_t) noexcept {}
void EglRenderer::set_output_viewport(uint32_t, uint32_t) noexcept {}
void EglRenderer::register_dmabuf_uid(uint64_t, int) noexcept {}
bool EglRenderer::try_direct_scanout(PendingCommit&) noexcept { return false; }
bool EglRenderer::submit_vk_frame(PendingCommit&) noexcept { return false; }
void EglRenderer::drain_scanout_releases(ExplicitSyncManager*) noexcept {}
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
void EglRenderer::on_client_disconnected() noexcept {}
}  // namespace wc

#endif  // WC_ENABLE_VULKAN
