#include "../core/core_state.hpp"
#include "linux-dmabuf-unstable-v1-server-protocol.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <new>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <utility>

namespace wc {

struct DmabufManager::Impl {
    wl_display* display{nullptr};
    wl_global* dmabuf_global{nullptr};
    BufferCreateFn on_buffer_created{nullptr};
    BufferDestroyFn on_buffer_destroyed{nullptr};
    void* callback_ctx{nullptr};
    std::vector<FormatModifier> formats{};
    uint64_t next_uid{1};
    std::vector<DmabufDesc*> buffers{};

    struct BufferParams {
        Impl* mgr{nullptr};
        std::array<DmabufPlane, 4> planes{};
        std::array<bool, 4> plane_set{};
        uint64_t modifier{0};
        bool modifier_set{false};
        uint32_t num_planes{0};
    };

    struct BufferUserData {
        Impl* mgr{nullptr};
        DmabufDesc* desc{nullptr};
    };

    static void buffer_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
        wl_resource_destroy(resource);
    }

    static void on_buffer_resource_destroy(wl_resource* resource) noexcept {
        auto* data = static_cast<BufferUserData*>(wl_resource_get_user_data(resource));
        if (data == nullptr) {
            return;
        }
        Impl* mgr = data->mgr;
        DmabufDesc* desc = data->desc;
        if (mgr != nullptr && desc != nullptr) {
            auto it = std::find(mgr->buffers.begin(), mgr->buffers.end(), desc);
            if (it != mgr->buffers.end()) {
                mgr->buffers.erase(it);
            }
            if (mgr->on_buffer_destroyed != nullptr) {
                mgr->on_buffer_destroyed(mgr->callback_ctx, desc->uid);
            }
            delete desc;
        }
        delete data;
    }

    static void params_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
        wl_resource_destroy(resource);
    }

    static void on_params_resource_destroy(wl_resource* resource) noexcept {
        auto* params = static_cast<BufferParams*>(wl_resource_get_user_data(resource));
        delete params;
    }

    static void params_add(wl_client* /*client*/,
                           wl_resource* resource,
                           int32_t fd,
                           uint32_t plane_idx,
                           uint32_t offset,
                           uint32_t stride,
                           uint32_t modifier_hi,
                           uint32_t modifier_lo) noexcept {
        UniqueFd owned_fd(fd);
        auto* params = static_cast<BufferParams*>(wl_resource_get_user_data(resource));
        if (params == nullptr) {
            return;
        }
        if (plane_idx >= 4) {
            wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_IDX,
                                   "plane_idx %u out of range", plane_idx);
            return;
        }
        if (params->plane_set[plane_idx]) {
            wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_PLANE_SET,
                                   "plane_idx %u already set", plane_idx);
            return;
        }
        uint64_t mod = (static_cast<uint64_t>(modifier_hi) << 32) |
                       static_cast<uint64_t>(modifier_lo);
        if (params->modifier_set && params->modifier != mod) {
            wl_resource_post_error(resource, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                                   "inconsistent modifiers across planes");
            return;
        }
        params->modifier = mod;
        params->modifier_set = true;
        params->plane_set[plane_idx] = true;
        params->planes[plane_idx].fd = std::move(owned_fd);
        params->planes[plane_idx].offset = offset;
        params->planes[plane_idx].stride = stride;
        if (plane_idx + 1 > params->num_planes) {
            params->num_planes = plane_idx + 1;
        }
    }

    static void create_buffer_common(wl_client* client,
                                     wl_resource* params_res,
                                     uint32_t buffer_id,
                                     int32_t width,
                                     int32_t height,
                                     uint32_t format,
                                     uint32_t /*flags*/,
                                     bool immediate) noexcept;

    static void params_create(wl_client* client,
                              wl_resource* resource,
                              int32_t width,
                              int32_t height,
                              uint32_t format,
                              uint32_t flags) noexcept {
        create_buffer_common(client, resource, 0, width, height, format, flags, false);
    }

    static void params_create_immed(wl_client* client,
                                    wl_resource* resource,
                                    uint32_t buffer_id,
                                    int32_t width,
                                    int32_t height,
                                    uint32_t format,
                                    uint32_t flags) noexcept {
        create_buffer_common(client, resource, buffer_id, width, height, format, flags, true);
    }

    static void dmabuf_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
        wl_resource_destroy(resource);
    }

    static void dmabuf_create_params(wl_client* client,
                                     wl_resource* resource,
                                     uint32_t params_id) noexcept;

    static void feedback_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
        wl_resource_destroy(resource);
    }

    static void send_feedback_events(Impl* mgr, wl_resource* fb_res) noexcept;

    static void dmabuf_get_default_feedback(wl_client* client,
                                            wl_resource* resource,
                                            uint32_t id) noexcept;

    static void dmabuf_get_surface_feedback(wl_client* client,
                                            wl_resource* resource,
                                            uint32_t id,
                                            wl_resource* /*surface*/) noexcept;

    static void bind_dmabuf(wl_client* client,
                            void* data,
                            uint32_t version,
                            uint32_t id) noexcept;

    static const struct wl_buffer_interface kBufferInterface;
    static const struct zwp_linux_buffer_params_v1_interface kParamsInterface;
    static const struct zwp_linux_dmabuf_feedback_v1_interface kFeedbackInterface;
    static const struct zwp_linux_dmabuf_v1_interface kDmabufInterface;
};

const struct wl_buffer_interface DmabufManager::Impl::kBufferInterface = {
    Impl::buffer_destroy,
};

const struct zwp_linux_buffer_params_v1_interface DmabufManager::Impl::kParamsInterface = {
    Impl::params_destroy,
    Impl::params_add,
    Impl::params_create,
    Impl::params_create_immed,
};

const struct zwp_linux_dmabuf_feedback_v1_interface DmabufManager::Impl::kFeedbackInterface = {
    Impl::feedback_destroy,
};

const struct zwp_linux_dmabuf_v1_interface DmabufManager::Impl::kDmabufInterface = {
    Impl::dmabuf_destroy,
    Impl::dmabuf_create_params,
    Impl::dmabuf_get_default_feedback,
    Impl::dmabuf_get_surface_feedback,
};

void DmabufManager::Impl::send_feedback_events(Impl* mgr, wl_resource* fb_res) noexcept {
    if (mgr == nullptr || fb_res == nullptr) {
        return;
    }

    struct FormatTableEntry {
        uint32_t format;
        uint32_t pad;
        uint64_t modifier;
    };
    static_assert(sizeof(FormatTableEntry) == 16, "dmabuf format_table entry must be 16 bytes");

    std::vector<FormatTableEntry> entries;
    std::vector<uint16_t> indices;
    entries.reserve(mgr->formats.size());
    indices.reserve(mgr->formats.size());
    for (size_t i = 0; i < mgr->formats.size() && i < 65535u; ++i) {
        entries.push_back(FormatTableEntry{
            mgr->formats[i].format,
            0u,
            mgr->formats[i].modifier,
        });
        indices.push_back(static_cast<uint16_t>(i));
    }

    if (!entries.empty()) {
        const size_t table_bytes = entries.size() * sizeof(FormatTableEntry);
        UniqueFd table_fd(memfd_create("wc-dmabuf-fmt", MFD_CLOEXEC));
        if (table_fd.valid()) {
            const auto* ptr = reinterpret_cast<const uint8_t*>(entries.data());
            size_t written = 0;
            bool write_ok = true;
            while (written < table_bytes) {
                const ssize_t n = write(table_fd.get(), ptr + written, table_bytes - written);
                if (n <= 0) {
                    write_ok = false;
                    break;
                }
                written += static_cast<size_t>(n);
            }
            if (write_ok && lseek(table_fd.get(), 0, SEEK_SET) == 0) {
                zwp_linux_dmabuf_feedback_v1_send_format_table(
                    fb_res, table_fd.get(), static_cast<uint32_t>(table_bytes));
            }
        }
    }

    dev_t rdev = makedev(226, 128);
    struct stat st {};
    if (stat("/dev/dri/renderD128", &st) == 0 && S_ISCHR(st.st_mode)) {
        rdev = st.st_rdev;
    }
    wl_array dev_arr{};
    dev_arr.size = sizeof(dev_t);
    dev_arr.alloc = sizeof(dev_t);
    dev_arr.data = &rdev;
    zwp_linux_dmabuf_feedback_v1_send_main_device(fb_res, &dev_arr);

    if (!indices.empty()) {
        zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(fb_res, &dev_arr);
        wl_array idx_arr{};
        idx_arr.size = indices.size() * sizeof(uint16_t);
        idx_arr.alloc = idx_arr.size;
        idx_arr.data = indices.data();
        zwp_linux_dmabuf_feedback_v1_send_tranche_formats(fb_res, &idx_arr);
        zwp_linux_dmabuf_feedback_v1_send_tranche_flags(fb_res, 0u);
        zwp_linux_dmabuf_feedback_v1_send_tranche_done(fb_res);
    }

    zwp_linux_dmabuf_feedback_v1_send_done(fb_res);
}

void DmabufManager::Impl::dmabuf_get_default_feedback(wl_client* client,
                                                      wl_resource* resource,
                                                      uint32_t id) noexcept {
    auto* mgr = static_cast<Impl*>(wl_resource_get_user_data(resource));
    const uint32_t ver = wl_resource_get_version(resource);
    wl_resource* fb_res = wl_resource_create(
        client, &zwp_linux_dmabuf_feedback_v1_interface, static_cast<int>(ver), id);
    if (fb_res == nullptr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(fb_res, &kFeedbackInterface, nullptr, nullptr);
    send_feedback_events(mgr, fb_res);
}

void DmabufManager::Impl::dmabuf_get_surface_feedback(wl_client* client,
                                                      wl_resource* resource,
                                                      uint32_t id,
                                                      wl_resource* /*surface*/) noexcept {
    auto* mgr = static_cast<Impl*>(wl_resource_get_user_data(resource));
    const uint32_t ver = wl_resource_get_version(resource);
    wl_resource* fb_res = wl_resource_create(
        client, &zwp_linux_dmabuf_feedback_v1_interface, static_cast<int>(ver), id);
    if (fb_res == nullptr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(fb_res, &kFeedbackInterface, nullptr, nullptr);
    send_feedback_events(mgr, fb_res);
}

void DmabufManager::Impl::create_buffer_common(wl_client* client,
                                               wl_resource* params_res,
                                               uint32_t buffer_id,
                                               int32_t width,
                                               int32_t height,
                                               uint32_t format,
                                               uint32_t flags,
                                               bool immediate) noexcept {
    auto* params = static_cast<BufferParams*>(wl_resource_get_user_data(params_res));
    if (params == nullptr || params->mgr == nullptr) {
        return;
    }
    if (width <= 0 || height <= 0 || params->num_planes == 0 || params->num_planes > 4) {
        if (immediate) {
            wl_resource_post_error(params_res,
                                   ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS,
                                   "invalid dmabuf dimensions or planes");
        } else {
            zwp_linux_buffer_params_v1_send_failed(params_res);
        }
        return;
    }

    /* Validate plane continuity, valid FDs, and non-zero strides. */
    for (uint32_t i = 0; i < params->num_planes; ++i) {
        if (!params->plane_set[i] || !params->planes[i].fd.valid()) {
            if (immediate) {
                wl_resource_post_error(params_res,
                                       ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INCOMPLETE,
                                       "missing dmabuf plane %u", i);
            } else {
                zwp_linux_buffer_params_v1_send_failed(params_res);
            }
            return;
        }
        if (params->planes[i].stride == 0U) {
            if (immediate) {
                wl_resource_post_error(params_res,
                                       ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS,
                                       "zero stride on dmabuf plane %u", i);
            } else {
                zwp_linux_buffer_params_v1_send_failed(params_res);
            }
            return;
        }
    }

    constexpr uint64_t kDrmFormatModLinear = 0ULL;
    constexpr uint64_t kDrmFormatModInvalid = 0x00ffffffffffffffULL;
    bool format_supported = false;
    if (format != 0u && params->modifier_set) {
        for (const auto& fm : params->mgr->formats) {
            if (fm.format == format &&
                (fm.modifier == params->modifier || params->modifier == kDrmFormatModInvalid)) {
                format_supported = true;
                break;
            }
        }
    }
    if (!format_supported || params->num_planes != 1U) {
        if (immediate) {
            wl_resource_post_error(params_res,
                                   ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                                   "Format 0x%x (planes=%u) is not supported",
                                   format, params->num_planes);
        } else {
            zwp_linux_buffer_params_v1_send_failed(params_res);
        }
        return;
    }

    /* For explicit linear layout, verify stride covers width * bpp and no overflow. */
    if (params->modifier == kDrmFormatModLinear) {
        uint64_t bpp = 0ULL;
        switch (format) {
            case 0x36314752u:  // RGB565
            case 0x36314742u:  // BGR565
                bpp = 2ULL;
                break;
            case 0x30334241u:  // ABGR2101010
            case 0x30334258u:  // XBGR2101010
            case 0x34324241u:  // ABGR8888
            case 0x34324258u:  // XBGR8888
            case 0x34325241u:  // ARGB8888
            case 0x34325258u:  // XRGB8888
                bpp = 4ULL;
                break;
            case 0x48344241u:  // ABGR16161616F
                bpp = 8ULL;
                break;
            default:
                bpp = 0ULL;
                break;
        }
        const uint64_t min_stride = static_cast<uint64_t>(width) * bpp;
        const uint64_t stride64 = static_cast<uint64_t>(params->planes[0].stride);
        const uint64_t offset64 = static_cast<uint64_t>(params->planes[0].offset);
        if (bpp == 0ULL || stride64 < min_stride ||
            stride64 > (UINT64_MAX - offset64) / static_cast<uint64_t>(height)) {
            if (immediate) {
                wl_resource_post_error(params_res,
                                       ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_OUT_OF_BOUNDS,
                                       "dmabuf plane 0 stride/offset out of bounds");
            } else {
                zwp_linux_buffer_params_v1_send_failed(params_res);
            }
            return;
        }
    }

    constexpr size_t kMaxDmabufBuffers = 512U;
    if (params->mgr->buffers.size() >= kMaxDmabufBuffers) {
        if (immediate) {
            wl_client_post_no_memory(client);
        } else {
            zwp_linux_buffer_params_v1_send_failed(params_res);
        }
        return;
    }

    auto* desc = new (std::nothrow) DmabufDesc();
    auto* udata = new (std::nothrow) BufferUserData();
    if (desc == nullptr || udata == nullptr) {
        delete desc;
        delete udata;
        wl_client_post_no_memory(client);
        return;
    }

    desc->uid = params->mgr->next_uid++;
    desc->width = static_cast<uint32_t>(width);
    desc->height = static_cast<uint32_t>(height);
    desc->format = format;
    desc->modifier = params->modifier;
    desc->num_planes = params->num_planes;
    desc->y_invert = (flags & ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT) != 0U;
    for (uint32_t i = 0; i < 4; ++i) {
        desc->planes[i] = std::move(params->planes[i]);
    }

    wl_resource* buf_res = wl_resource_create(client, &wl_buffer_interface, 1, buffer_id);
    if (buf_res == nullptr) {
        delete desc;
        delete udata;
        wl_client_post_no_memory(client);
        return;
    }
    desc->buffer_res = buf_res;
    udata->mgr = params->mgr;
    udata->desc = desc;
    params->mgr->buffers.push_back(desc);
    if (params->mgr->on_buffer_created != nullptr && desc->num_planes > 0U &&
        desc->planes[0].fd.valid()) {
        params->mgr->on_buffer_created(
            params->mgr->callback_ctx, desc->uid, desc->planes[0].fd.get());
    }

    wl_resource_set_implementation(buf_res, &kBufferInterface, udata,
                                   Impl::on_buffer_resource_destroy);
    if (!immediate) {
        zwp_linux_buffer_params_v1_send_created(params_res, buf_res);
    }
}

void DmabufManager::Impl::dmabuf_create_params(wl_client* client,
                                               wl_resource* resource,
                                               uint32_t params_id) noexcept {
    auto* mgr = static_cast<Impl*>(wl_resource_get_user_data(resource));
    uint32_t ver = wl_resource_get_version(resource);
    wl_resource* params_res = wl_resource_create(
        client, &zwp_linux_buffer_params_v1_interface, static_cast<int>(ver), params_id);
    if (params_res == nullptr) {
        wl_client_post_no_memory(client);
        return;
    }
    auto* params = new (std::nothrow) BufferParams();
    if (params == nullptr) {
        wl_resource_destroy(params_res);
        wl_client_post_no_memory(client);
        return;
    }
    params->mgr = mgr;
    wl_resource_set_implementation(params_res, &kParamsInterface, params,
                                   Impl::on_params_resource_destroy);
}

void DmabufManager::Impl::bind_dmabuf(wl_client* client,
                                      void* data,
                                      uint32_t version,
                                      uint32_t id) noexcept {
    auto* mgr = static_cast<Impl*>(data);
    uint32_t bound = version < 4 ? version : 4;
    wl_resource* res = wl_resource_create(
        client, &zwp_linux_dmabuf_v1_interface, static_cast<int>(bound), id);
    if (res == nullptr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &kDmabufInterface, mgr, nullptr);

    if (mgr != nullptr && bound < 4) {
        for (size_t i = 0; i < mgr->formats.size(); ++i) {
            const auto& fm = mgr->formats[i];
            if (bound >= ZWP_LINUX_DMABUF_V1_MODIFIER_SINCE_VERSION) {
                zwp_linux_dmabuf_v1_send_modifier(
                    res,
                    fm.format,
                    static_cast<uint32_t>(fm.modifier >> 32),
                    static_cast<uint32_t>(fm.modifier & 0xFFFFFFFFu));
            } else {
                bool dup = false;
                for (size_t j = 0; j < i; ++j) {
                    if (mgr->formats[j].format == fm.format) {
                        dup = true;
                        break;
                    }
                }
                if (!dup) {
                    zwp_linux_dmabuf_v1_send_format(res, fm.format);
                }
            }
        }
    }
}

DmabufManager::~DmabufManager() noexcept {
    if (impl_ != nullptr) {
        on_client_disconnected();
        if (impl_->dmabuf_global != nullptr) {
            wl_global_destroy(impl_->dmabuf_global);
        }
        delete impl_;
        impl_ = nullptr;
    }
}

bool DmabufManager::init(wl_display* display,
                         std::vector<FormatModifier> formats,
                         BufferCreateFn on_buffer_created,
                         BufferDestroyFn on_buffer_destroyed,
                         void* ctx) noexcept {
    if (display == nullptr) {
        return false;
    }
    auto* impl = new (std::nothrow) Impl();
    if (impl == nullptr) {
        return false;
    }
    impl->display = display;
    impl->on_buffer_created = on_buffer_created;
    impl->on_buffer_destroyed = on_buffer_destroyed;
    impl->callback_ctx = ctx;
    impl->formats = std::move(formats);
    impl->dmabuf_global = wl_global_create(
        display, &zwp_linux_dmabuf_v1_interface, 4, impl, Impl::bind_dmabuf);
    if (impl->dmabuf_global == nullptr) {
        delete impl;
        return false;
    }
    impl_ = impl;
    return true;
}

bool DmabufManager::copy_buffer_desc(wl_resource* buffer_res,
                                     DmabufDesc& out_desc) const noexcept {
    if (impl_ == nullptr || buffer_res == nullptr) {
        return false;
    }
    if (wl_resource_instance_of(buffer_res, &wl_buffer_interface, &Impl::kBufferInterface) == 0) {
        return false;
    }
    auto* udata = static_cast<Impl::BufferUserData*>(wl_resource_get_user_data(buffer_res));
    if (udata == nullptr || udata->mgr != impl_ || udata->desc == nullptr) {
        return false;
    }
    const DmabufDesc& src = *udata->desc;
    out_desc = DmabufDesc{};
    out_desc.uid = src.uid;
    out_desc.width = src.width;
    out_desc.height = src.height;
    out_desc.format = src.format;
    out_desc.modifier = src.modifier;
    out_desc.num_planes = src.num_planes;
    out_desc.y_invert = src.y_invert;
    out_desc.buffer_res = src.buffer_res;
    const uint32_t count = std::min<uint32_t>(src.num_planes, 4U);
    for (uint32_t i = 0; i < count; ++i) {
        out_desc.planes[i].offset = src.planes[i].offset;
        out_desc.planes[i].stride = src.planes[i].stride;
        if (src.planes[i].fd.valid()) {
            out_desc.planes[i].fd = src.planes[i].fd.dup_cloexec();
            if (!out_desc.planes[i].fd.valid()) {
                out_desc = DmabufDesc{};
                return false;
            }
        }
    }
    return true;
}

void DmabufManager::on_client_disconnected() noexcept {
    if (impl_ == nullptr) {
        return;
    }
    for (DmabufDesc* desc : impl_->buffers) {
        if (desc != nullptr) {
            if (desc->buffer_res != nullptr) {
                auto* udata = static_cast<Impl::BufferUserData*>(
                    wl_resource_get_user_data(desc->buffer_res));
                if (udata != nullptr) {
                    udata->mgr = nullptr;
                    udata->desc = nullptr;
                }
            }
            delete desc;
        }
    }
    impl_->buffers.clear();
}

}  // namespace wc
