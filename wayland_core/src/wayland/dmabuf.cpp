#include "../core/core_state.hpp"
#include "linux-dmabuf-unstable-v1-server-protocol.h"

#include <algorithm>
#include <array>
#include <new>
#include <utility>

namespace wc {

struct DmabufManager::Impl {
    wl_display* display{nullptr};
    wl_global* dmabuf_global{nullptr};
    EglRenderer* renderer{nullptr};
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
            if (mgr->renderer != nullptr) {
                mgr->renderer->purge_buffer_uid(desc->uid);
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

    static void dmabuf_get_default_feedback(wl_client* client,
                                            wl_resource* /*resource*/,
                                            uint32_t /*id*/) noexcept {
        wl_client_post_no_memory(client);
    }

    static void dmabuf_get_surface_feedback(wl_client* client,
                                            wl_resource* /*resource*/,
                                            uint32_t /*id*/,
                                            wl_resource* /*surface*/) noexcept {
        wl_client_post_no_memory(client);
    }

    static void bind_dmabuf(wl_client* client,
                            void* data,
                            uint32_t version,
                            uint32_t id) noexcept;

    static const struct wl_buffer_interface kBufferInterface;
    static const struct zwp_linux_buffer_params_v1_interface kParamsInterface;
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

const struct zwp_linux_dmabuf_v1_interface DmabufManager::Impl::kDmabufInterface = {
    Impl::dmabuf_destroy,
    Impl::dmabuf_create_params,
    Impl::dmabuf_get_default_feedback,
    Impl::dmabuf_get_surface_feedback,
};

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
    if (width <= 0 || height <= 0 || params->num_planes == 0) {
        if (immediate) {
            wl_resource_post_error(params_res,
                                   ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_DIMENSIONS,
                                   "invalid dmabuf dimensions or planes");
        } else {
            zwp_linux_buffer_params_v1_send_failed(params_res);
        }
        return;
    }

    constexpr uint64_t kDrmFormatModInvalid = 0x00ffffffffffffffULL;
    bool format_supported = false;
    if (format != 0u) {
        for (const auto& fm : params->mgr->formats) {
            if (fm.format == format &&
                (fm.modifier == params->modifier || params->modifier == kDrmFormatModInvalid)) {
                format_supported = true;
                break;
            }
        }
    }
    if (!format_supported) {
        if (immediate) {
            wl_resource_post_error(params_res,
                                   ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_FORMAT,
                                   "Format 0x%x is not supported", format);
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
    if (params->mgr->renderer != nullptr && desc->num_planes > 0U &&
        desc->planes[0].fd.valid()) {
        params->mgr->renderer->register_dmabuf_uid(
            desc->uid, desc->planes[0].fd.get());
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
    uint32_t bound = version < 3 ? version : 3;
    wl_resource* res = wl_resource_create(
        client, &zwp_linux_dmabuf_v1_interface, static_cast<int>(bound), id);
    if (res == nullptr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(res, &kDmabufInterface, mgr, nullptr);

    if (mgr != nullptr) {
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
                         EglRenderer* renderer,
                         std::vector<FormatModifier> formats) noexcept {
    if (display == nullptr) {
        return false;
    }
    auto* impl = new (std::nothrow) Impl();
    if (impl == nullptr) {
        return false;
    }
    impl->display = display;
    impl->renderer = renderer;
    impl->formats = std::move(formats);
    impl->dmabuf_global = wl_global_create(
        display, &zwp_linux_dmabuf_v1_interface, 3, impl, Impl::bind_dmabuf);
    if (impl->dmabuf_global == nullptr) {
        delete impl;
        return false;
    }
    impl_ = impl;
    return true;
}

const DmabufDesc* DmabufManager::lookup_buffer(wl_resource* buffer_res) const noexcept {
    if (impl_ == nullptr || buffer_res == nullptr) {
        return nullptr;
    }
    if (wl_resource_instance_of(buffer_res, &wl_buffer_interface, &Impl::kBufferInterface) != 0) {
        auto* udata = static_cast<Impl::BufferUserData*>(wl_resource_get_user_data(buffer_res));
        if (udata != nullptr && udata->mgr == impl_) {
            return udata->desc;
        }
    }
    return nullptr;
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
