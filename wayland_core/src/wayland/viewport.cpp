#include "../core/core_state.hpp"

#include "fractional-scale-v1-server-protocol.h"
#include "viewporter-server-protocol.h"

#include <algorithm>
#include <cstdint>
#include <new>
#include <vector>

namespace wc {

struct ViewportManager::Impl {
    wl_display* display{nullptr};
    wc_core* core{nullptr};
    wl_global* viewporter_global{nullptr};
    wl_global* frac_scale_global{nullptr};

    std::vector<wl_resource*> frac_scales{};
    uint32_t preferred_scale_120{120U}; /* 1.0x native pixel scale (120 = 1.0) */

    static void resource_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
        wl_resource_destroy(resource);
    }

    static void viewport_set_source(wl_client* /*client*/,
                                    wl_resource* /*resource*/,
                                    wl_fixed_t /*x*/,
                                    wl_fixed_t /*y*/,
                                    wl_fixed_t /*width*/,
                                    wl_fixed_t /*height*/) noexcept {}

    static void viewport_set_destination(wl_client* /*client*/,
                                         wl_resource* /*resource*/,
                                         int32_t /*width*/,
                                         int32_t /*height*/) noexcept {}

    static void viewporter_get_viewport(wl_client* client,
                                        wl_resource* resource,
                                        uint32_t id,
                                        wl_resource* /*surface*/) noexcept {
        wl_resource* vp = wl_resource_create(
            client, &wp_viewport_interface, wl_resource_get_version(resource), id);
        if (vp == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(vp, &kViewportInterface, nullptr, nullptr);
    }

    static void bind_viewporter(wl_client* client,
                                void* data,
                                uint32_t version,
                                uint32_t id) noexcept {
        const uint32_t bound_version = version < 1U ? version : 1U;
        wl_resource* res = wl_resource_create(
            client, &wp_viewporter_interface, static_cast<int>(bound_version), id);
        if (res == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(res, &kViewporterInterface, data, nullptr);
    }

    static void on_frac_scale_destroy(wl_resource* resource) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self != nullptr) {
            auto it = std::remove(
                self->frac_scales.begin(), self->frac_scales.end(), resource);
            self->frac_scales.erase(it, self->frac_scales.end());
        }
    }

    static void frac_mgr_get_fractional_scale(wl_client* client,
                                              wl_resource* resource,
                                              uint32_t id,
                                              wl_resource* /*surface*/) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        wl_resource* fs = wl_resource_create(
            client, &wp_fractional_scale_v1_interface,
            wl_resource_get_version(resource), id);
        if (fs == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(
            fs, &kFracScaleInterface, self, on_frac_scale_destroy);
        if (self != nullptr) {
            self->frac_scales.push_back(fs);
            wp_fractional_scale_v1_send_preferred_scale(fs, self->preferred_scale_120);
        }
    }

    static void bind_frac_scale_mgr(wl_client* client,
                                    void* data,
                                    uint32_t version,
                                    uint32_t id) noexcept {
        const uint32_t bound_version = version < 1U ? version : 1U;
        wl_resource* res = wl_resource_create(
            client, &wp_fractional_scale_manager_v1_interface,
            static_cast<int>(bound_version), id);
        if (res == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(res, &kFracScaleMgrInterface, data, nullptr);
    }

    static const struct wp_viewport_interface kViewportInterface;
    static const struct wp_viewporter_interface kViewporterInterface;
    static const struct wp_fractional_scale_v1_interface kFracScaleInterface;
    static const struct wp_fractional_scale_manager_v1_interface kFracScaleMgrInterface;
};

const struct wp_viewport_interface ViewportManager::Impl::kViewportInterface = {
    ViewportManager::Impl::resource_destroy,
    ViewportManager::Impl::viewport_set_source,
    ViewportManager::Impl::viewport_set_destination,
};

const struct wp_viewporter_interface ViewportManager::Impl::kViewporterInterface = {
    ViewportManager::Impl::resource_destroy,
    ViewportManager::Impl::viewporter_get_viewport,
};

const struct wp_fractional_scale_v1_interface ViewportManager::Impl::kFracScaleInterface = {
    ViewportManager::Impl::resource_destroy,
};

const struct wp_fractional_scale_manager_v1_interface ViewportManager::Impl::kFracScaleMgrInterface = {
    ViewportManager::Impl::resource_destroy,
    ViewportManager::Impl::frac_mgr_get_fractional_scale,
};

ViewportManager::~ViewportManager() noexcept {
    if (impl_ != nullptr) {
        if (impl_->frac_scale_global != nullptr) {
            wl_global_destroy(impl_->frac_scale_global);
        }
        if (impl_->viewporter_global != nullptr) {
            wl_global_destroy(impl_->viewporter_global);
        }
        delete impl_;
        impl_ = nullptr;
    }
}

bool ViewportManager::init(wl_display* display, wc_core* core) noexcept {
    if (display == nullptr || core == nullptr) {
        return false;
    }
    auto* impl = new (std::nothrow) Impl();
    if (impl == nullptr) {
        return false;
    }
    impl->display = display;
    impl->core = core;
    impl->viewporter_global = wl_global_create(
        display, &wp_viewporter_interface, 1, impl, Impl::bind_viewporter);
    impl->frac_scale_global = wl_global_create(
        display, &wp_fractional_scale_manager_v1_interface, 1, impl,
        Impl::bind_frac_scale_mgr);
    if (impl->viewporter_global == nullptr || impl->frac_scale_global == nullptr) {
        if (impl->frac_scale_global != nullptr) {
            wl_global_destroy(impl->frac_scale_global);
        }
        if (impl->viewporter_global != nullptr) {
            wl_global_destroy(impl->viewporter_global);
        }
        delete impl;
        return false;
    }
    impl_ = impl;
    return true;
}

void ViewportManager::set_preferred_scale(uint32_t scale_120) noexcept {
    if (impl_ == nullptr) {
        return;
    }
    if (scale_120 < 60U) {
        scale_120 = 60U;
    } else if (scale_120 > 480U) {
        scale_120 = 480U;
    }
    if (impl_->preferred_scale_120 == scale_120) {
        return;
    }
    impl_->preferred_scale_120 = scale_120;
    for (wl_resource* fs : impl_->frac_scales) {
        if (fs != nullptr) {
            wp_fractional_scale_v1_send_preferred_scale(fs, scale_120);
        }
    }
}

void ViewportManager::on_client_disconnected() noexcept {
    if (impl_ != nullptr) {
        impl_->frac_scales.clear();
    }
}

}  // namespace wc
