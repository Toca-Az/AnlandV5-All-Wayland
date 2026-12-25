#include "../core/core_state.hpp"

#include "tablet-unstable-v2-server-protocol.h"

#include <algorithm>
#include <cstdint>
#include <new>
#include <vector>

namespace wc {

namespace {

constexpr uint32_t kTabletToolPen = 1U;
constexpr uint32_t kTabletToolEraser = 2U;
constexpr uint32_t kTabletCapPressure = 1U;
constexpr uint32_t kTabletCapTilt = 2U;
constexpr uint32_t kTabletCapDistance = 4U;
constexpr uint32_t kTabletFlagProximity = 1U;
constexpr uint32_t kTabletFlagTipDown = 2U;
constexpr uint32_t kTabletFlagCanceled = 4U;
constexpr uint32_t kTabletBtnPrimary = 1U;
constexpr uint32_t kTabletBtnSecondary = 2U;

constexpr uint32_t kLinuxBtnStylus = 0x14bU;
constexpr uint32_t kLinuxBtnStylus2 = 0x14cU;

uint32_t clamp_norm_u16(float v) noexcept {
    if (v <= 0.0f) {
        return 0U;
    }
    if (v >= 1.0f) {
        return 65535U;
    }
    return static_cast<uint32_t>(v * 65535.0f + 0.5f);
}

struct TabletSeatEntry {
    wl_resource* seat_res{nullptr};
    wl_resource* tablet_res{nullptr};
    wl_resource* pen_tool_res{nullptr};
    wl_resource* eraser_tool_res{nullptr};
};

}  // namespace

struct TabletManager::Impl {
    wl_display* display{nullptr};
    const OutputMetrics* metrics{nullptr};
    wl_global* manager_global{nullptr};

    std::vector<TabletSeatEntry> seats{};
    TrackedWlResource focused_surface{};

    static void on_focused_surface_destroy(void* ctx, wl_resource* /*res*/) noexcept {
        auto* self = static_cast<Impl*>(ctx);
        if (self != nullptr) {
            self->leave_proximity(0U);
        }
    }

    bool in_proximity{false};
    bool tip_down{false};
    uint32_t active_tool_type{kTabletToolPen};
    uint32_t buttons_down{0U};

    [[nodiscard]] uint32_t next_serial() const noexcept {
        return display != nullptr ? wl_display_next_serial(display) : 1U;
    }

    static wl_resource* tool_for_type(const TabletSeatEntry& entry,
                                      uint32_t tool_type) noexcept {
        return (tool_type == kTabletToolEraser) ? entry.eraser_tool_res
                                                : entry.pen_tool_res;
    }

    void send_button_diff(uint32_t new_buttons, uint32_t time_msec) noexcept {
        const uint32_t changed = buttons_down ^ new_buttons;
        if (changed == 0U) {
            return;
        }
        auto emit_btn = [&](uint32_t flag, uint32_t linux_code) noexcept {
            if ((changed & flag) == 0U) {
                return;
            }
            const uint32_t state = (new_buttons & flag) != 0U
                                       ? ZWP_TABLET_TOOL_V2_BUTTON_STATE_PRESSED
                                       : ZWP_TABLET_TOOL_V2_BUTTON_STATE_RELEASED;
            const uint32_t serial = next_serial();
            for (const auto& entry : seats) {
                wl_resource* tool = tool_for_type(entry, active_tool_type);
                if (tool != nullptr) {
                    zwp_tablet_tool_v2_send_button(tool, serial, linux_code, state);
                }
            }
        };
        emit_btn(kTabletBtnPrimary, kLinuxBtnStylus);
        emit_btn(kTabletBtnSecondary, kLinuxBtnStylus2);
        (void)time_msec;
        buttons_down = new_buttons;
    }

    void leave_proximity(uint32_t time_msec) noexcept {
        if (!in_proximity) {
            return;
        }
        if (buttons_down != 0U) {
            send_button_diff(0U, time_msec);
        }
        if (tip_down) {
            for (const auto& entry : seats) {
                wl_resource* tool = tool_for_type(entry, active_tool_type);
                if (tool != nullptr) {
                    zwp_tablet_tool_v2_send_up(tool);
                }
            }
            tip_down = false;
        }
        for (const auto& entry : seats) {
            wl_resource* tool = tool_for_type(entry, active_tool_type);
            if (tool != nullptr) {
                zwp_tablet_tool_v2_send_proximity_out(tool);
                zwp_tablet_tool_v2_send_frame(tool, time_msec);
            }
        }
        in_proximity = false;
    }

    void handle_frame(const wc_input_event_t& ev) noexcept {
        if (seats.empty()) {
            return;
        }
        const uint32_t tool_type = (ev.u.tablet.tool_type == kTabletToolEraser)
                                       ? kTabletToolEraser
                                       : kTabletToolPen;
        const uint32_t flags = ev.u.tablet.flags;
        const bool canceled = (flags & kTabletFlagCanceled) != 0U;
        const bool want_prox = !canceled && ((flags & kTabletFlagProximity) != 0U) &&
                               focused_surface.res != nullptr;
        const bool want_tip = want_prox && ((flags & kTabletFlagTipDown) != 0U);

        if (in_proximity && active_tool_type != tool_type) {
            leave_proximity(ev.time_msec);
        }

        if (!want_prox) {
            leave_proximity(ev.time_msec);
            return;
        }

        active_tool_type = tool_type;
        if (!in_proximity) {
            const uint32_t serial = next_serial();
            for (const auto& entry : seats) {
                wl_resource* tool = tool_for_type(entry, active_tool_type);
                if (tool != nullptr && entry.tablet_res != nullptr) {
                    zwp_tablet_tool_v2_send_proximity_in(
                        tool, serial, entry.tablet_res, focused_surface.res);
                }
            }
            in_proximity = true;
        }

        const double inv = metrics != nullptr ? metrics->inv_scale() : 1.0;
        const wl_fixed_t fx = wl_fixed_from_double(static_cast<double>(ev.u.tablet.x) * inv);
        const wl_fixed_t fy = wl_fixed_from_double(static_cast<double>(ev.u.tablet.y) * inv);
        const uint32_t pressure = clamp_norm_u16(ev.u.tablet.pressure);
        const uint32_t distance = clamp_norm_u16(ev.u.tablet.distance);
        const wl_fixed_t tx = wl_fixed_from_double(static_cast<double>(ev.u.tablet.tilt_x));
        const wl_fixed_t ty = wl_fixed_from_double(static_cast<double>(ev.u.tablet.tilt_y));

        for (const auto& entry : seats) {
            wl_resource* tool = tool_for_type(entry, active_tool_type);
            if (tool == nullptr) {
                continue;
            }
            zwp_tablet_tool_v2_send_motion(tool, fx, fy);
            if ((ev.u.tablet.capabilities & kTabletCapPressure) != 0U) {
                zwp_tablet_tool_v2_send_pressure(tool, want_tip ? pressure : 0U);
            }
            if ((ev.u.tablet.capabilities & kTabletCapDistance) != 0U) {
                zwp_tablet_tool_v2_send_distance(tool, want_tip ? 0U : distance);
            }
            if ((ev.u.tablet.capabilities & kTabletCapTilt) != 0U) {
                zwp_tablet_tool_v2_send_tilt(tool, tx, ty);
            }
        }

        if (want_tip && !tip_down) {
            const uint32_t serial = next_serial();
            for (const auto& entry : seats) {
                wl_resource* tool = tool_for_type(entry, active_tool_type);
                if (tool != nullptr) {
                    zwp_tablet_tool_v2_send_down(tool, serial);
                }
            }
            tip_down = true;
        } else if (!want_tip && tip_down) {
            for (const auto& entry : seats) {
                wl_resource* tool = tool_for_type(entry, active_tool_type);
                if (tool != nullptr) {
                    zwp_tablet_tool_v2_send_up(tool);
                }
            }
            tip_down = false;
        }

        send_button_diff(ev.u.tablet.buttons, ev.time_msec);

        for (const auto& entry : seats) {
            wl_resource* tool = tool_for_type(entry, active_tool_type);
            if (tool != nullptr) {
                zwp_tablet_tool_v2_send_frame(tool, ev.time_msec);
            }
        }
    }

    static wl_resource* create_tool(wl_client* client,
                                    wl_resource* tablet_seat_res,
                                    int version,
                                    uint32_t zwp_type,
                                    uint32_t serial_lo,
                                    Impl* self) noexcept {
        wl_resource* tool = wl_resource_create(
            client, &zwp_tablet_tool_v2_interface, version, 0);
        if (tool == nullptr) {
            return nullptr;
        }
        wl_resource_set_implementation(
            tool, &kToolInterface, self, on_tool_destroy);
        zwp_tablet_seat_v2_send_tool_added(tablet_seat_res, tool);
        zwp_tablet_tool_v2_send_type(tool, zwp_type);
        zwp_tablet_tool_v2_send_hardware_serial(tool, 0U, serial_lo);
        zwp_tablet_tool_v2_send_capability(tool, ZWP_TABLET_TOOL_V2_CAPABILITY_PRESSURE);
        zwp_tablet_tool_v2_send_capability(tool, ZWP_TABLET_TOOL_V2_CAPABILITY_TILT);
        zwp_tablet_tool_v2_send_capability(tool, ZWP_TABLET_TOOL_V2_CAPABILITY_DISTANCE);
        zwp_tablet_tool_v2_send_done(tool);
        return tool;
    }

    static void on_tablet_seat_destroy(wl_resource* resource) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self == nullptr) {
            return;
        }
        auto it = std::remove_if(
            self->seats.begin(), self->seats.end(),
            [resource](const TabletSeatEntry& e) { return e.seat_res == resource; });
        self->seats.erase(it, self->seats.end());
    }

    static void on_tablet_destroy(wl_resource* resource) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self == nullptr) {
            return;
        }
        for (auto& e : self->seats) {
            if (e.tablet_res == resource) {
                e.tablet_res = nullptr;
            }
        }
    }

    static void on_tool_destroy(wl_resource* resource) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self == nullptr) {
            return;
        }
        for (auto& e : self->seats) {
            if (e.pen_tool_res == resource) {
                e.pen_tool_res = nullptr;
            }
            if (e.eraser_tool_res == resource) {
                e.eraser_tool_res = nullptr;
            }
        }
    }

    static void resource_destroy(wl_client* /*client*/, wl_resource* resource) noexcept {
        wl_resource_destroy(resource);
    }

    static void tool_set_cursor(wl_client* /*client*/,
                                wl_resource* /*resource*/,
                                uint32_t /*serial*/,
                                wl_resource* /*surface*/,
                                int32_t /*hotspot_x*/,
                                int32_t /*hotspot_y*/) noexcept {}

    static void manager_get_tablet_seat(wl_client* client,
                                        wl_resource* resource,
                                        uint32_t id,
                                        wl_resource* /*seat*/) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        const int ver = wl_resource_get_version(resource);
        wl_resource* tseat = wl_resource_create(
            client, &zwp_tablet_seat_v2_interface, ver, id);
        if (tseat == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(
            tseat, &kTabletSeatInterface, self, on_tablet_seat_destroy);

        TabletSeatEntry entry{};
        entry.seat_res = tseat;

        wl_resource* tab = wl_resource_create(client, &zwp_tablet_v2_interface, ver, 0);
        if (tab != nullptr) {
            wl_resource_set_implementation(
                tab, &kTabletInterface, self, on_tablet_destroy);
            zwp_tablet_seat_v2_send_tablet_added(tseat, tab);
            zwp_tablet_v2_send_name(tab, "Wayshim Stylus");
            zwp_tablet_v2_send_path(tab, "/dev/wayshim-stylus");
            zwp_tablet_v2_send_done(tab);
            entry.tablet_res = tab;
        }

        entry.pen_tool_res = create_tool(
            client, tseat, ver, ZWP_TABLET_TOOL_V2_TYPE_PEN, 1U, self);
        entry.eraser_tool_res = create_tool(
            client, tseat, ver, ZWP_TABLET_TOOL_V2_TYPE_ERASER, 2U, self);

        if (self != nullptr) {
            self->seats.push_back(entry);
        }
    }

    static void bind_manager(wl_client* client,
                             void* data,
                             uint32_t version,
                             uint32_t id) noexcept {
        const uint32_t bound_version = version < 1U ? version : 1U;
        wl_resource* res = wl_resource_create(
            client, &zwp_tablet_manager_v2_interface,
            static_cast<int>(bound_version), id);
        if (res == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(res, &kManagerInterface, data, nullptr);
    }

    static const struct zwp_tablet_manager_v2_interface kManagerInterface;
    static const struct zwp_tablet_seat_v2_interface kTabletSeatInterface;
    static const struct zwp_tablet_v2_interface kTabletInterface;
    static const struct zwp_tablet_tool_v2_interface kToolInterface;
};

const struct zwp_tablet_manager_v2_interface TabletManager::Impl::kManagerInterface = {
    TabletManager::Impl::manager_get_tablet_seat,
    TabletManager::Impl::resource_destroy,
};

const struct zwp_tablet_seat_v2_interface TabletManager::Impl::kTabletSeatInterface = {
    TabletManager::Impl::resource_destroy,
};

const struct zwp_tablet_v2_interface TabletManager::Impl::kTabletInterface = {
    TabletManager::Impl::resource_destroy,
};

const struct zwp_tablet_tool_v2_interface TabletManager::Impl::kToolInterface = {
    TabletManager::Impl::tool_set_cursor,
    TabletManager::Impl::resource_destroy,
};

TabletManager::~TabletManager() noexcept {
    if (impl_ != nullptr) {
        if (impl_->manager_global != nullptr) {
            wl_global_destroy(impl_->manager_global);
        }
        delete impl_;
        impl_ = nullptr;
    }
}

bool TabletManager::init(wl_display* display,
                         const OutputMetrics* metrics) noexcept {
    if (display == nullptr) {
        return false;
    }
    auto* impl = new (std::nothrow) Impl();
    if (impl == nullptr) {
        return false;
    }
    impl->display = display;
    impl->metrics = metrics;
    impl->manager_global = wl_global_create(
        display, &zwp_tablet_manager_v2_interface, 1, impl, Impl::bind_manager);
    if (impl->manager_global == nullptr) {
        delete impl;
        return false;
    }
    impl_ = impl;
    return true;
}

void TabletManager::on_surface_mapped(wl_resource* surface_res) noexcept {
    if (impl_ != nullptr) {
        impl_->focused_surface.set(
            surface_res, Impl::on_focused_surface_destroy, impl_);
    }
}

bool TabletManager::has_bound_seat() const noexcept {
    return impl_ != nullptr && !impl_->seats.empty();
}

void TabletManager::handle_tablet_frame(const wc_input_event_t& ev) noexcept {
    if (impl_ != nullptr) {
        impl_->handle_frame(ev);
    }
}

void TabletManager::reset_input_state() noexcept {
    if (impl_ != nullptr) {
        impl_->leave_proximity(0U);
    }
}

void TabletManager::on_client_disconnected() noexcept {
    if (impl_ == nullptr) {
        return;
    }
    impl_->seats.clear();
    impl_->focused_surface.reset();
    impl_->in_proximity = false;
    impl_->tip_down = false;
    impl_->buttons_down = 0U;
}

}  // namespace wc
