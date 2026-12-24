#include "../core/core_state.hpp"

#include "text-input-unstable-v3-server-protocol.h"

#include <algorithm>
#include <cstdint>
#include <new>
#include <string>
#include <vector>

namespace wc {

namespace {

struct TextInputEntry {
    wl_resource* resource{nullptr};
    bool pending_enabled{false};
    bool committed_enabled{false};
    uint32_t serial{0};
    bool entered{false};
};

}  // namespace

struct TextInputManager::Impl {
    wl_display* display{nullptr};
    TextInputStateFn on_text_input_state{nullptr};
    void* callback_ctx{nullptr};
    wl_global* manager_global{nullptr};

    std::vector<TextInputEntry> inputs{};
    TrackedWlResource focused_surface{};
    bool window_focused{true};
    bool last_reported_active{false};

    static void on_focused_surface_destroy(void* ctx, wl_resource* /*res*/) noexcept {
        auto* self = static_cast<Impl*>(ctx);
        if (self == nullptr) {
            return;
        }
        for (auto& entry : self->inputs) {
            entry.entered = false;
            entry.committed_enabled = false;
            entry.pending_enabled = false;
        }
        self->sync_active_callback();
    }

    [[nodiscard]] bool any_enabled() const noexcept {
        for (const auto& entry : inputs) {
            if (entry.committed_enabled) {
                return true;
            }
        }
        return false;
    }

    void sync_active_callback() noexcept {
        const bool active = window_focused && (focused_surface.res != nullptr) && any_enabled();
        if (active == last_reported_active) {
            return;
        }
        last_reported_active = active;
        if (on_text_input_state != nullptr) {
            on_text_input_state(callback_ctx, active);
        }
    }

    void enter_all() noexcept {
        if (focused_surface.res == nullptr || !window_focused) {
            return;
        }
        for (auto& entry : inputs) {
            if (!entry.entered && entry.resource != nullptr) {
                zwp_text_input_v3_send_enter(entry.resource, focused_surface.res);
                entry.entered = true;
            }
        }
    }

    void leave_all() noexcept {
        if (focused_surface.res == nullptr) {
            for (auto& entry : inputs) {
                entry.entered = false;
                entry.committed_enabled = false;
                entry.pending_enabled = false;
            }
            sync_active_callback();
            return;
        }
        for (auto& entry : inputs) {
            if (entry.entered && entry.resource != nullptr) {
                zwp_text_input_v3_send_leave(entry.resource, focused_surface.res);
                entry.entered = false;
            }
            entry.committed_enabled = false;
            entry.pending_enabled = false;
        }
        sync_active_callback();
    }

    TextInputEntry* find_entry(wl_resource* resource) noexcept {
        for (auto& entry : inputs) {
            if (entry.resource == resource) {
                return &entry;
            }
        }
        return nullptr;
    }

    static void on_text_input_destroy(wl_resource* resource) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self == nullptr) {
            return;
        }
        auto it = std::remove_if(
            self->inputs.begin(), self->inputs.end(),
            [resource](const TextInputEntry& e) { return e.resource == resource; });
        self->inputs.erase(it, self->inputs.end());
        self->sync_active_callback();
    }

    static void ti_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
        wl_resource_destroy(resource);
    }

    static void ti_enable(wl_client* /*client*/, wl_resource* resource) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self == nullptr) {
            return;
        }
        if (TextInputEntry* entry = self->find_entry(resource); entry != nullptr) {
            entry->pending_enabled = true;
        }
    }

    static void ti_disable(wl_client* /*client*/, wl_resource* resource) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self == nullptr) {
            return;
        }
        if (TextInputEntry* entry = self->find_entry(resource); entry != nullptr) {
            entry->pending_enabled = false;
        }
    }

    static void ti_set_surrounding_text(wl_client* /*client*/,
                                        wl_resource* /*resource*/,
                                        const char* /*text*/,
                                        int32_t /*cursor*/,
                                        int32_t /*anchor*/) noexcept {}

    static void ti_set_text_change_cause(wl_client* /*client*/,
                                         wl_resource* /*resource*/,
                                         uint32_t /*cause*/) noexcept {}

    static void ti_set_content_type(wl_client* /*client*/,
                                    wl_resource* /*resource*/,
                                    uint32_t /*hint*/,
                                    uint32_t /*purpose*/) noexcept {}

    static void ti_set_cursor_rectangle(wl_client* /*client*/,
                                        wl_resource* /*resource*/,
                                        int32_t /*x*/,
                                        int32_t /*y*/,
                                        int32_t /*width*/,
                                        int32_t /*height*/) noexcept {}

    static void ti_commit(wl_client* /*client*/, wl_resource* resource) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self == nullptr) {
            return;
        }
        if (TextInputEntry* entry = self->find_entry(resource); entry != nullptr) {
            entry->serial++;
            entry->committed_enabled = entry->pending_enabled;
            self->sync_active_callback();
        }
    }

    static void mgr_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
        wl_resource_destroy(resource);
    }

    static void mgr_get_text_input(wl_client* client,
                                   wl_resource* resource,
                                   uint32_t id,
                                   wl_resource* /*seat*/) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        wl_resource* ti = wl_resource_create(
            client, &zwp_text_input_v3_interface,
            wl_resource_get_version(resource), id);
        if (ti == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(
            ti, &kTextInputInterface, self, on_text_input_destroy);
        if (self != nullptr) {
            TextInputEntry entry{};
            entry.resource = ti;
            if (self->focused_surface.res != nullptr && self->window_focused) {
                zwp_text_input_v3_send_enter(ti, self->focused_surface.res);
                entry.entered = true;
            }
            self->inputs.push_back(entry);
        }
    }

    static void bind_manager(wl_client* client,
                             void* data,
                             uint32_t version,
                             uint32_t id) noexcept {
        const uint32_t bound_version = version < 1U ? version : 1U;
        wl_resource* res = wl_resource_create(
            client, &zwp_text_input_manager_v3_interface,
            static_cast<int>(bound_version), id);
        if (res == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(res, &kManagerInterface, data, nullptr);
    }

    static const struct zwp_text_input_v3_interface kTextInputInterface;
    static const struct zwp_text_input_manager_v3_interface kManagerInterface;
};

const struct zwp_text_input_v3_interface TextInputManager::Impl::kTextInputInterface = {
    TextInputManager::Impl::ti_destroy,
    TextInputManager::Impl::ti_enable,
    TextInputManager::Impl::ti_disable,
    TextInputManager::Impl::ti_set_surrounding_text,
    TextInputManager::Impl::ti_set_text_change_cause,
    TextInputManager::Impl::ti_set_content_type,
    TextInputManager::Impl::ti_set_cursor_rectangle,
    TextInputManager::Impl::ti_commit,
};

const struct zwp_text_input_manager_v3_interface TextInputManager::Impl::kManagerInterface = {
    TextInputManager::Impl::mgr_destroy,
    TextInputManager::Impl::mgr_get_text_input,
};

TextInputManager::~TextInputManager() noexcept {
    if (impl_ != nullptr) {
        if (impl_->manager_global != nullptr) {
            wl_global_destroy(impl_->manager_global);
        }
        delete impl_;
        impl_ = nullptr;
    }
}

bool TextInputManager::init(wl_display* display,
                            TextInputStateFn on_text_input_state,
                            void* ctx) noexcept {
    if (display == nullptr) {
        return false;
    }
    auto* impl = new (std::nothrow) Impl();
    if (impl == nullptr) {
        return false;
    }
    impl->display = display;
    impl->on_text_input_state = on_text_input_state;
    impl->callback_ctx = ctx;
    impl->manager_global = wl_global_create(
        display, &zwp_text_input_manager_v3_interface, 1, impl, Impl::bind_manager);
    if (impl->manager_global == nullptr) {
        delete impl;
        return false;
    }
    impl_ = impl;
    return true;
}

void TextInputManager::on_surface_mapped(wl_resource* surface_res) noexcept {
    if (impl_ == nullptr || surface_res == nullptr) {
        return;
    }
    if (impl_->focused_surface.res != surface_res) {
        impl_->leave_all();
        impl_->focused_surface.set(
            surface_res, Impl::on_focused_surface_destroy, impl_);
    }
    impl_->enter_all();
    impl_->sync_active_callback();
}

void TextInputManager::set_window_focus(bool focused) noexcept {
    if (impl_ == nullptr || impl_->window_focused == focused) {
        return;
    }
    impl_->window_focused = focused;
    if (focused) {
        impl_->enter_all();
    } else {
        impl_->leave_all();
    }
    impl_->sync_active_callback();
}

void TextInputManager::commit_utf8(const std::string& utf8) noexcept {
    if (impl_ == nullptr || utf8.empty()) {
        return;
    }
    bool delivered = false;
    for (const auto& entry : impl_->inputs) {
        if (entry.resource != nullptr && entry.committed_enabled) {
            zwp_text_input_v3_send_commit_string(entry.resource, utf8.c_str());
            zwp_text_input_v3_send_done(entry.resource, entry.serial);
            delivered = true;
        }
    }
    /* Fallback: if client bound zwp_text_input_v3 and entered surface even without
     * explicit enable+commit, still deliver commit_string to entered resources. */
    if (!delivered) {
        for (const auto& entry : impl_->inputs) {
            if (entry.resource != nullptr && entry.entered) {
                zwp_text_input_v3_send_commit_string(entry.resource, utf8.c_str());
                zwp_text_input_v3_send_done(entry.resource, entry.serial);
            }
        }
    }
}

void TextInputManager::on_client_disconnected() noexcept {
    if (impl_ == nullptr) {
        return;
    }
    impl_->inputs.clear();
    impl_->focused_surface.reset();
    impl_->sync_active_callback();
}

}  // namespace wc
