#include "../core/core_state.hpp"
#include "keymap_evdev.h"

#include "pointer-constraints-unstable-v1-server-protocol.h"
#include "relative-pointer-unstable-v1-server-protocol.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <linux/memfd.h>
#include <new>
#include <sys/syscall.h>
#include <unistd.h>
#include <vector>
#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace wc {

namespace {

constexpr uint32_t kKeyLeftShift = 42;
constexpr uint32_t kKeyRightShift = 54;
constexpr uint32_t kKeyCapsLock = 58;
constexpr uint32_t kKeyLeftCtrl = 29;
constexpr uint32_t kKeyRightCtrl = 97;
constexpr uint32_t kKeyLeftAlt = 56;
constexpr uint32_t kKeyRightAlt = 100;
constexpr uint32_t kKeyNumLock = 69;
constexpr uint32_t kKeyLeftMeta = 125;
constexpr uint32_t kKeyRightMeta = 126;
constexpr uint32_t kKeyF20 = 190;
constexpr uint32_t kKeyF21 = 191;
constexpr uint32_t kKeyF22 = 192;
constexpr uint32_t kKeyF23 = 193;
constexpr uint32_t kKeyMicMute = 248;
constexpr uint32_t kKeyFn = 464;
constexpr uint32_t kKeyTouchpadToggle = 530;
constexpr uint32_t kKeyTouchpadOn = 531;
constexpr uint32_t kKeyTouchpadOff = 532;
constexpr uint32_t kMaxXkbEvdevKeycode = 247;

struct FnMappingEntry {
    uint32_t raw;
    uint32_t target;
};

constexpr std::array<FnMappingEntry, 12> kFnMappings{{
    {2U, 59U},   /* KEY_1 -> KEY_F1 */
    {3U, 60U},   /* KEY_2 -> KEY_F2 */
    {4U, 61U},   /* KEY_3 -> KEY_F3 */
    {5U, 62U},   /* KEY_4 -> KEY_F4 */
    {6U, 63U},   /* KEY_5 -> KEY_F5 */
    {7U, 64U},   /* KEY_6 -> KEY_F6 */
    {8U, 65U},   /* KEY_7 -> KEY_F7 */
    {9U, 66U},   /* KEY_8 -> KEY_F8 */
    {10U, 67U},  /* KEY_9 -> KEY_F9 */
    {11U, 68U},  /* KEY_0 -> KEY_F10 */
    {12U, 87U},  /* KEY_MINUS -> KEY_F11 */
    {13U, 88U},  /* KEY_EQUAL -> KEY_F12 */
}};

[[nodiscard]] uint32_t map_extended_evdev_key(uint32_t code) noexcept {
    switch (code) {
        case kKeyMicMute:
            return kKeyF20;
        case kKeyTouchpadToggle:
            return kKeyF21;
        case kKeyTouchpadOn:
            return kKeyF22;
        case kKeyTouchpadOff:
            return kKeyF23;
        default:
            return code;
    }
}

/* Standard XKB modifier bitmasks matching evdev+aliases(qwerty) */
constexpr uint32_t kModShift = 1U << 0;
constexpr uint32_t kModLock = 1U << 1;
constexpr uint32_t kModCtrl = 1U << 2;
constexpr uint32_t kModAlt = 1U << 3;
constexpr uint32_t kModMod2 = 1U << 4;  /* NumLock */
constexpr uint32_t kModLogo = 1U << 6;  /* Super/Meta */

void erase_resource(std::vector<wl_resource*>& list, wl_resource* target) noexcept {
    auto it = std::remove(list.begin(), list.end(), target);
    list.erase(it, list.end());
}

bool write_all(int fd, const char* data, size_t len) noexcept {
    size_t written = 0;
    while (written < len) {
        ssize_t n = ::write(fd, data + written, len - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        written += static_cast<size_t>(n);
    }
    return true;
}

UniqueFd create_keymap_memfd(size_t* out_size) noexcept {
    const size_t len = std::strlen(k_keymap_evdev) + 1U;
    long raw = ::syscall(__NR_memfd_create, "wc-keymap",
                         static_cast<unsigned int>(MFD_CLOEXEC));
    if (raw < 0) {
        return UniqueFd{};
    }
    UniqueFd fd(static_cast<int>(raw));
    if (!write_all(fd.get(), k_keymap_evdev, len)) {
        return UniqueFd{};
    }
    if (::lseek(fd.get(), 0, SEEK_SET) < 0) {
        return UniqueFd{};
    }
    if (out_size != nullptr) {
        *out_size = len;
    }
    return fd;
}

}  // namespace

struct SeatManager::Impl {
    wl_display* display{nullptr};
    wc_core* core{nullptr};

    wl_global* seat_global{nullptr};
    wl_global* rel_pointer_global{nullptr};
    wl_global* pointer_constraints_global{nullptr};

    std::vector<wl_resource*> pointers{};
    std::vector<wl_resource*> keyboards{};
    std::vector<wl_resource*> touches{};
    std::vector<wl_resource*> rel_pointers{};

    wl_resource* locked_pointer{nullptr};
    wl_resource* confined_pointer{nullptr};

    wl_resource* focused_surface{nullptr};
    bool window_focused{true};
    bool keyboard_entered{false};
    bool pointer_entered{false};

    double pointer_x{0.0};
    double pointer_y{0.0};

    std::array<uint8_t, 32> keys_down{};
    std::vector<uint32_t> extended_keys_down{};
    uint32_t mods_depressed{0};
    uint32_t mods_locked{0};
    bool fn_f23_down{false};
    bool fn_ext_down{false};
    std::array<uint32_t, kFnMappings.size()> fn_active_targets{};

    std::vector<uint32_t> buttons_down{};
    std::vector<int32_t> active_touches{};
    int32_t touch_fallback_slot{-1};
    bool tablet_fallback_tip_down{false};
    uint32_t tablet_fallback_buttons{0U};

    [[nodiscard]] uint32_t next_serial() const noexcept {
        return display != nullptr ? wl_display_next_serial(display) : 1U;
    }

    [[nodiscard]] bool is_key_down(uint32_t code) const noexcept {
        if (code >= 256U) {
            return std::find(extended_keys_down.begin(),
                             extended_keys_down.end(), code) !=
                   extended_keys_down.end();
        }
        return (keys_down[code >> 3U] & static_cast<uint8_t>(1U << (code & 7U))) != 0U;
    }

    void set_key_down(uint32_t code, bool pressed) noexcept {
        if (code >= 256U) {
            if (pressed) {
                if (std::find(extended_keys_down.begin(),
                              extended_keys_down.end(), code) ==
                    extended_keys_down.end()) {
                    extended_keys_down.push_back(code);
                }
            } else {
                auto it = std::remove(extended_keys_down.begin(),
                                      extended_keys_down.end(), code);
                extended_keys_down.erase(it, extended_keys_down.end());
            }
            return;
        }
        const uint8_t mask = static_cast<uint8_t>(1U << (code & 7U));
        if (pressed) {
            keys_down[code >> 3U] = static_cast<uint8_t>(keys_down[code >> 3U] | mask);
        } else {
            keys_down[code >> 3U] = static_cast<uint8_t>(keys_down[code >> 3U] & ~mask);
        }
    }

    [[nodiscard]] uint32_t compute_depressed_mods() const noexcept {
        uint32_t m = 0;
        if (is_key_down(kKeyLeftShift) || is_key_down(kKeyRightShift)) {
            m |= kModShift;
        }
        if (is_key_down(kKeyLeftCtrl) || is_key_down(kKeyRightCtrl)) {
            m |= kModCtrl;
        }
        if (is_key_down(kKeyLeftAlt) || is_key_down(kKeyRightAlt)) {
            m |= kModAlt;
        }
        if (is_key_down(kKeyLeftMeta) || is_key_down(kKeyRightMeta)) {
            m |= kModLogo;
        }
        return m;
    }

    [[nodiscard]] bool is_constraint_active() const noexcept {
        return locked_pointer != nullptr || confined_pointer != nullptr;
    }

    void notify_constraint_state(bool active) noexcept {
        if (core != nullptr && core->config.callbacks.on_pointer_constraint != nullptr) {
            core->config.callbacks.on_pointer_constraint(core->config.userdata, active);
        }
    }

    void send_keyboard_enter_to(wl_resource* kbd, wl_resource* surface) noexcept {
        if (kbd == nullptr || surface == nullptr) {
            return;
        }
        wl_array keys{};
        wl_array_init(&keys);
        for (uint32_t code = 0; code < 256U; ++code) {
            if (is_key_down(code)) {
                auto* slot = static_cast<uint32_t*>(wl_array_add(&keys, sizeof(uint32_t)));
                if (slot != nullptr) {
                    *slot = code;
                }
            }
        }
        const uint32_t serial = next_serial();
        wl_keyboard_send_enter(kbd, serial, surface, &keys);
        wl_array_release(&keys);
        wl_keyboard_send_modifiers(kbd, next_serial(), mods_depressed, 0U, mods_locked, 0U);
    }

    void send_pointer_enter_to(wl_resource* ptr, wl_resource* surface) noexcept {
        if (ptr == nullptr || surface == nullptr) {
            return;
        }
        const uint32_t serial = next_serial();
        wl_pointer_send_enter(
            ptr, serial, surface,
            wl_fixed_from_double(pointer_x),
            wl_fixed_from_double(pointer_y));
        if (wl_resource_get_version(ptr) >= WL_POINTER_FRAME_SINCE_VERSION) {
            wl_pointer_send_frame(ptr);
        }
    }

    void ensure_keyboard_focus() noexcept {
        if (focused_surface == nullptr || !window_focused || keyboard_entered) {
            return;
        }
        keyboard_entered = true;
        for (wl_resource* kbd : keyboards) {
            send_keyboard_enter_to(kbd, focused_surface);
        }
    }

    void ensure_pointer_focus() noexcept {
        if (focused_surface == nullptr || !window_focused || pointer_entered) {
            return;
        }
        pointer_entered = true;
        for (wl_resource* ptr : pointers) {
            send_pointer_enter_to(ptr, focused_surface);
        }
    }

    void leave_all_focus() noexcept {
        if (focused_surface == nullptr) {
            keyboard_entered = false;
            pointer_entered = false;
            return;
        }
        if (keyboard_entered) {
            const uint32_t serial = next_serial();
            for (wl_resource* kbd : keyboards) {
                wl_keyboard_send_leave(kbd, serial, focused_surface);
            }
            keyboard_entered = false;
        }
        if (pointer_entered) {
            const uint32_t serial = next_serial();
            for (wl_resource* ptr : pointers) {
                wl_pointer_send_leave(ptr, serial, focused_surface);
                if (wl_resource_get_version(ptr) >= WL_POINTER_FRAME_SINCE_VERSION) {
                    wl_pointer_send_frame(ptr);
                }
            }
            pointer_entered = false;
        }
    }

    void release_all_pressed_state() noexcept {
        bool any_key_released = false;
        for (uint32_t code = 0; code < 256U; ++code) {
            if (!is_key_down(code)) {
                continue;
            }
            set_key_down(code, false);
            any_key_released = true;
            if (keyboard_entered) {
                const uint32_t serial = next_serial();
                for (wl_resource* kbd : keyboards) {
                    wl_keyboard_send_key(
                        kbd, serial, 0U, code, WL_KEYBOARD_KEY_STATE_RELEASED);
                }
            }
        }
        if (!extended_keys_down.empty()) {
            for (uint32_t code : extended_keys_down) {
                any_key_released = true;
                if (keyboard_entered) {
                    const uint32_t serial = next_serial();
                    for (wl_resource* kbd : keyboards) {
                        wl_keyboard_send_key(
                            kbd, serial, 0U, code, WL_KEYBOARD_KEY_STATE_RELEASED);
                    }
                }
            }
            extended_keys_down.clear();
        }
        if (any_key_released || mods_depressed != 0U) {
            mods_depressed = 0U;
            if (keyboard_entered) {
                const uint32_t serial = next_serial();
                for (wl_resource* kbd : keyboards) {
                    wl_keyboard_send_modifiers(kbd, serial, 0U, 0U, mods_locked, 0U);
                }
            }
        }
        fn_f23_down = false;
        fn_ext_down = false;
        fn_active_targets.fill(0U);

        if (!buttons_down.empty()) {
            for (uint32_t btn : buttons_down) {
                if (pointer_entered) {
                    const uint32_t serial = next_serial();
                    for (wl_resource* ptr : pointers) {
                        wl_pointer_send_button(
                            ptr, serial, 0U, btn, WL_POINTER_BUTTON_STATE_RELEASED);
                    }
                }
            }
            buttons_down.clear();
            if (pointer_entered) {
                for (wl_resource* ptr : pointers) {
                    if (wl_resource_get_version(ptr) >= WL_POINTER_FRAME_SINCE_VERSION) {
                        wl_pointer_send_frame(ptr);
                    }
                }
            }
        }
        tablet_fallback_tip_down = false;
        tablet_fallback_buttons = 0U;
        touch_fallback_slot = -1;

        if (!active_touches.empty()) {
            active_touches.clear();
            for (wl_resource* t : touches) {
                wl_touch_send_cancel(t);
            }
        }
    }

    void clamp_pointer() noexcept {
        const double max_w = core != nullptr && core->output_width > 0U
                                 ? static_cast<double>(wc_core::logical_dim(
                                       core->output_width, core->output_scale_120))
                                 : 1920.0;
        const double max_h = core != nullptr && core->output_height > 0U
                                 ? static_cast<double>(wc_core::logical_dim(
                                       core->output_height, core->output_scale_120))
                                 : 1080.0;
        if (pointer_x < 0.0) {
            pointer_x = 0.0;
        } else if (pointer_x > max_w) {
            pointer_x = max_w;
        }
        if (pointer_y < 0.0) {
            pointer_y = 0.0;
        } else if (pointer_y > max_h) {
            pointer_y = max_h;
        }
    }

    [[nodiscard]] bool is_fn_down() const noexcept {
        return fn_f23_down || fn_ext_down;
    }

    [[nodiscard]] uint32_t resolve_fn_keycode(uint32_t raw_code, bool pressed) noexcept {
        for (size_t i = 0; i < kFnMappings.size(); ++i) {
            if (kFnMappings[i].raw != raw_code) {
                continue;
            }
            if (pressed) {
                if (fn_active_targets[i] != 0U) {
                    return fn_active_targets[i];
                }
                const uint32_t target = is_fn_down() ? kFnMappings[i].target : raw_code;
                fn_active_targets[i] = target;
                return target;
            }
            if (fn_active_targets[i] != 0U) {
                const uint32_t target = fn_active_targets[i];
                fn_active_targets[i] = 0U;
                return target;
            }
            return raw_code;
        }
        return raw_code;
    }

    void handle_key(const wc_input_event_t& ev) noexcept {
        const int32_t raw_code = (ev.type == WC_INPUT_GAMEPAD_BUTTON)
                                     ? ev.u.gamepad.code
                                     : ev.u.key.code;
        const int32_t raw_val = (ev.type == WC_INPUT_GAMEPAD_BUTTON)
                                    ? ev.u.gamepad.value
                                    : ev.u.key.value;
        if (raw_code < 0) {
            return;
        }
        const uint32_t raw_u32 = static_cast<uint32_t>(raw_code);
        const bool pressed = (raw_val != 0);
        if (raw_u32 == kKeyF23) {
            fn_f23_down = pressed;
            return;
        }
        if (raw_u32 == kKeyFn) {
            fn_ext_down = pressed;
            return;
        }
        uint32_t keycode = resolve_fn_keycode(raw_u32, pressed);
        keycode = map_extended_evdev_key(keycode);
        if (keycode > kMaxXkbEvdevKeycode) {
            return;
        }
        ensure_keyboard_focus();
        set_key_down(keycode, pressed);

        if (keyboard_entered) {
            const uint32_t serial = next_serial();
            const uint32_t state = pressed ? WL_KEYBOARD_KEY_STATE_PRESSED
                                           : WL_KEYBOARD_KEY_STATE_RELEASED;
            for (wl_resource* kbd : keyboards) {
                wl_keyboard_send_key(kbd, serial, ev.time_msec, keycode, state);
            }
        }

        uint32_t new_depressed = compute_depressed_mods();
        uint32_t new_locked = mods_locked;
        if (pressed && keycode == kKeyCapsLock) {
            new_locked ^= kModLock;
        } else if (pressed && keycode == kKeyNumLock) {
            new_locked ^= kModMod2;
        }
        if (new_depressed != mods_depressed || new_locked != mods_locked) {
            mods_depressed = new_depressed;
            mods_locked = new_locked;
            if (keyboard_entered) {
                const uint32_t serial = next_serial();
                for (wl_resource* kbd : keyboards) {
                    wl_keyboard_send_modifiers(
                        kbd, serial, mods_depressed, 0U, mods_locked, 0U);
                }
            }
        }
    }

    void handle_pointer_motion(const wc_input_event_t& ev, bool is_abs) noexcept {
        ensure_pointer_focus();

        const double inv = core != nullptr ? core->inv_scale() : 1.0;
        const double dx = static_cast<double>(ev.u.motion.dx_unaccel) * inv;
        const double dy = static_cast<double>(ev.u.motion.dy_unaccel) * inv;
        if ((dx != 0.0 || dy != 0.0) && !rel_pointers.empty()) {
            const uint64_t utime = static_cast<uint64_t>(ev.time_msec) * 1000ULL;
            const uint32_t utime_hi = static_cast<uint32_t>(utime >> 32U);
            const uint32_t utime_lo = static_cast<uint32_t>(utime & 0xFFFFFFFFULL);
            const wl_fixed_t fdx = wl_fixed_from_double(dx);
            const wl_fixed_t fdy = wl_fixed_from_double(dy);
            for (wl_resource* rp : rel_pointers) {
                zwp_relative_pointer_v1_send_relative_motion(
                    rp, utime_hi, utime_lo, fdx, fdy, fdx, fdy);
            }
        }

        if (locked_pointer == nullptr) {
            if (is_abs) {
                pointer_x = static_cast<double>(ev.u.motion.x) * inv;
                pointer_y = static_cast<double>(ev.u.motion.y) * inv;
            } else {
                pointer_x += dx;
                pointer_y += dy;
            }
            clamp_pointer();

            if (pointer_entered) {
                const wl_fixed_t fx = wl_fixed_from_double(pointer_x);
                const wl_fixed_t fy = wl_fixed_from_double(pointer_y);
                for (wl_resource* ptr : pointers) {
                    wl_pointer_send_motion(ptr, ev.time_msec, fx, fy);
                    if (wl_resource_get_version(ptr) >= WL_POINTER_FRAME_SINCE_VERSION) {
                        wl_pointer_send_frame(ptr);
                    }
                }
            }
        }
    }

    void handle_pointer_button(const wc_input_event_t& ev) noexcept {
        if (ev.u.button.code < 0) {
            return;
        }
        ensure_pointer_focus();
        const uint32_t button = static_cast<uint32_t>(ev.u.button.code);
        const bool pressed = (ev.u.button.value != 0);
        if (pressed) {
            if (std::find(buttons_down.begin(), buttons_down.end(), button) == buttons_down.end()) {
                buttons_down.push_back(button);
            }
        } else {
            auto it = std::remove(buttons_down.begin(), buttons_down.end(), button);
            buttons_down.erase(it, buttons_down.end());
        }

        if (pointer_entered) {
            const uint32_t serial = next_serial();
            const uint32_t state = pressed ? WL_POINTER_BUTTON_STATE_PRESSED
                                           : WL_POINTER_BUTTON_STATE_RELEASED;
            for (wl_resource* ptr : pointers) {
                wl_pointer_send_button(ptr, serial, ev.time_msec, button, state);
                if (wl_resource_get_version(ptr) >= WL_POINTER_FRAME_SINCE_VERSION) {
                    wl_pointer_send_frame(ptr);
                }
            }
        }
    }

    void handle_pointer_axis(const wc_input_event_t& ev) noexcept {
        ensure_pointer_focus();
        if (!pointer_entered) {
            return;
        }
        const uint32_t axis = (ev.u.axis.axis == 1)
                                  ? WL_POINTER_AXIS_HORIZONTAL_SCROLL
                                  : WL_POINTER_AXIS_VERTICAL_SCROLL;
        const bool is_discrete = (ev.u.axis.discrete != 0);
        const bool is_stop = (!is_discrete && ev.u.axis.value == 0.0f);
        const wl_fixed_t val = wl_fixed_from_double(static_cast<double>(ev.u.axis.value));
        for (wl_resource* ptr : pointers) {
            const int ver = wl_resource_get_version(ptr);
            if (ver >= WL_POINTER_AXIS_SOURCE_SINCE_VERSION) {
                wl_pointer_send_axis_source(
                    ptr, is_discrete ? WL_POINTER_AXIS_SOURCE_WHEEL : WL_POINTER_AXIS_SOURCE_FINGER);
            }
            if (is_stop) {
                if (ver >= WL_POINTER_AXIS_STOP_SINCE_VERSION) {
                    wl_pointer_send_axis_stop(ptr, ev.time_msec, axis);
                }
            } else {
                if (is_discrete && ver >= WL_POINTER_AXIS_DISCRETE_SINCE_VERSION) {
                    wl_pointer_send_axis_discrete(ptr, axis, ev.u.axis.discrete);
                }
                wl_pointer_send_axis(ptr, ev.time_msec, axis, val);
            }
            if (ver >= WL_POINTER_FRAME_SINCE_VERSION) {
                wl_pointer_send_frame(ptr);
            }
        }
    }

    void handle_tablet_pointer_fallback(const wc_input_event_t& ev) noexcept {
        constexpr uint32_t kFlagProximity = 1U;
        constexpr uint32_t kFlagTipDown = 2U;
        constexpr uint32_t kFlagCanceled = 4U;
        constexpr uint32_t kBtnPrimary = 1U;
        constexpr uint32_t kBtnSecondary = 2U;
        constexpr int32_t kLinuxBtnLeft = 0x110;
        constexpr int32_t kLinuxBtnRight = 0x111;
        constexpr int32_t kLinuxBtnMiddle = 0x112;

        const uint32_t flags = ev.u.tablet.flags;
        const bool canceled = (flags & kFlagCanceled) != 0U;
        const bool in_prox = !canceled && ((flags & kFlagProximity) != 0U);
        const bool want_tip = in_prox && ((flags & kFlagTipDown) != 0U);
        const uint32_t want_btns = in_prox ? ev.u.tablet.buttons : 0U;

        if (in_prox) {
            wc_input_event_t motion{};
            motion.type = WC_INPUT_POINTER_MOTION_ABS;
            motion.time_msec = ev.time_msec;
            motion.u.motion.x = ev.u.tablet.x;
            motion.u.motion.y = ev.u.tablet.y;
            handle_pointer_motion(motion, true);
        }

        if (want_tip != tablet_fallback_tip_down) {
            tablet_fallback_tip_down = want_tip;
            wc_input_event_t btn{};
            btn.type = WC_INPUT_POINTER_BUTTON;
            btn.time_msec = ev.time_msec;
            btn.u.button.code = kLinuxBtnLeft;
            btn.u.button.value = want_tip ? 1 : 0;
            handle_pointer_button(btn);
        }

        const uint32_t changed = tablet_fallback_buttons ^ want_btns;
        if ((changed & kBtnPrimary) != 0U) {
            wc_input_event_t btn{};
            btn.type = WC_INPUT_POINTER_BUTTON;
            btn.time_msec = ev.time_msec;
            btn.u.button.code = kLinuxBtnRight;
            btn.u.button.value = (want_btns & kBtnPrimary) != 0U ? 1 : 0;
            handle_pointer_button(btn);
        }
        if ((changed & kBtnSecondary) != 0U) {
            wc_input_event_t btn{};
            btn.type = WC_INPUT_POINTER_BUTTON;
            btn.time_msec = ev.time_msec;
            btn.u.button.code = kLinuxBtnMiddle;
            btn.u.button.value = (want_btns & kBtnSecondary) != 0U ? 1 : 0;
            handle_pointer_button(btn);
        }
        tablet_fallback_buttons = want_btns;
    }

    void handle_touch(const wc_input_event_t& ev) noexcept {
        constexpr int32_t kLinuxBtnLeft = 0x110;
        switch (ev.type) {
            case WC_INPUT_TOUCH_DOWN: {
                if (focused_surface == nullptr) {
                    return;
                }
                if (std::find(active_touches.begin(), active_touches.end(), ev.u.touch.slot) ==
                    active_touches.end()) {
                    active_touches.push_back(ev.u.touch.slot);
                }
                if (touches.empty()) {
                    if (touch_fallback_slot < 0) {
                        touch_fallback_slot = ev.u.touch.slot;
                        wc_input_event_t motion{};
                        motion.type = WC_INPUT_POINTER_MOTION_ABS;
                        motion.time_msec = ev.time_msec;
                        motion.u.motion.x = ev.u.touch.x;
                        motion.u.motion.y = ev.u.touch.y;
                        handle_pointer_motion(motion, true);

                        wc_input_event_t btn{};
                        btn.type = WC_INPUT_POINTER_BUTTON;
                        btn.time_msec = ev.time_msec;
                        btn.u.button.code = kLinuxBtnLeft;
                        btn.u.button.value = 1;
                        handle_pointer_button(btn);
                    }
                    break;
                }
                const uint32_t serial = next_serial();
                const double inv = core != nullptr ? core->inv_scale() : 1.0;
                const wl_fixed_t fx = wl_fixed_from_double(static_cast<double>(ev.u.touch.x) * inv);
                const wl_fixed_t fy = wl_fixed_from_double(static_cast<double>(ev.u.touch.y) * inv);
                for (wl_resource* t : touches) {
                    wl_touch_send_down(t, serial, ev.time_msec, focused_surface, ev.u.touch.slot, fx, fy);
                }
                break;
            }
            case WC_INPUT_TOUCH_MOTION: {
                if (touches.empty()) {
                    if (ev.u.touch.slot == touch_fallback_slot) {
                        wc_input_event_t motion{};
                        motion.type = WC_INPUT_POINTER_MOTION_ABS;
                        motion.time_msec = ev.time_msec;
                        motion.u.motion.x = ev.u.touch.x;
                        motion.u.motion.y = ev.u.touch.y;
                        handle_pointer_motion(motion, true);
                    }
                    break;
                }
                const double inv = core != nullptr ? core->inv_scale() : 1.0;
                const wl_fixed_t fx = wl_fixed_from_double(static_cast<double>(ev.u.touch.x) * inv);
                const wl_fixed_t fy = wl_fixed_from_double(static_cast<double>(ev.u.touch.y) * inv);
                for (wl_resource* t : touches) {
                    wl_touch_send_motion(t, ev.time_msec, ev.u.touch.slot, fx, fy);
                }
                break;
            }
            case WC_INPUT_TOUCH_UP: {
                auto it = std::remove(active_touches.begin(), active_touches.end(), ev.u.touch.slot);
                active_touches.erase(it, active_touches.end());
                if (ev.u.touch.slot == touch_fallback_slot) {
                    touch_fallback_slot = -1;
                    wc_input_event_t btn{};
                    btn.type = WC_INPUT_POINTER_BUTTON;
                    btn.time_msec = ev.time_msec;
                    btn.u.button.code = kLinuxBtnLeft;
                    btn.u.button.value = 0;
                    handle_pointer_button(btn);
                }
                if (touches.empty()) {
                    break;
                }
                const uint32_t serial = next_serial();
                for (wl_resource* t : touches) {
                    wl_touch_send_up(t, serial, ev.time_msec, ev.u.touch.slot);
                }
                break;
            }
            case WC_INPUT_TOUCH_FRAME: {
                for (wl_resource* t : touches) {
                    wl_touch_send_frame(t);
                }
                break;
            }
            case WC_INPUT_TOUCH_CANCEL: {
                active_touches.clear();
                if (touch_fallback_slot >= 0) {
                    touch_fallback_slot = -1;
                    wc_input_event_t btn{};
                    btn.type = WC_INPUT_POINTER_BUTTON;
                    btn.time_msec = ev.time_msec;
                    btn.u.button.code = kLinuxBtnLeft;
                    btn.u.button.value = 0;
                    handle_pointer_button(btn);
                }
                for (wl_resource* t : touches) {
                    wl_touch_send_cancel(t);
                }
                break;
            }
            default:
                break;
        }
    }

    /* ---- Wayland callbacks ---- */

    static void on_pointer_destroy(wl_resource* resource) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self != nullptr) {
            erase_resource(self->pointers, resource);
        }
    }

    static void on_keyboard_destroy(wl_resource* resource) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self != nullptr) {
            erase_resource(self->keyboards, resource);
        }
    }

    static void on_touch_destroy(wl_resource* resource) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self != nullptr) {
            erase_resource(self->touches, resource);
        }
    }

    static void on_rel_pointer_destroy(wl_resource* resource) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self != nullptr) {
            erase_resource(self->rel_pointers, resource);
        }
    }

    static void on_locked_pointer_destroy(wl_resource* resource) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self != nullptr && self->locked_pointer == resource) {
            self->locked_pointer = nullptr;
            if (!self->is_constraint_active()) {
                self->notify_constraint_state(false);
            }
        }
    }

    static void on_confined_pointer_destroy(wl_resource* resource) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        if (self != nullptr && self->confined_pointer == resource) {
            self->confined_pointer = nullptr;
            if (!self->is_constraint_active()) {
                self->notify_constraint_state(false);
            }
        }
    }

    static void resource_release(wl_client* /*client*/, wl_resource* resource) noexcept {
        wl_resource_destroy(resource);
    }

    static void pointer_set_cursor(wl_client* /*client*/,
                                   wl_resource* /*resource*/,
                                   uint32_t /*serial*/,
                                   wl_resource* /*surface*/,
                                   int32_t /*hotspot_x*/,
                                   int32_t /*hotspot_y*/) noexcept {
        /* Nested compositor (e.g. Niri) renders its own cursor into its framebuffer. */
    }

    static void seat_get_pointer(wl_client* client,
                                 wl_resource* resource,
                                 uint32_t id) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        wl_resource* ptr = wl_resource_create(
            client, &wl_pointer_interface, wl_resource_get_version(resource), id);
        if (ptr == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(ptr, &kPointerInterface, self, on_pointer_destroy);
        if (self != nullptr) {
            self->pointers.push_back(ptr);
            if (self->focused_surface != nullptr && self->window_focused) {
                self->pointer_entered = true;
                self->send_pointer_enter_to(ptr, self->focused_surface);
            }
        }
    }

    static void seat_get_keyboard(wl_client* client,
                                  wl_resource* resource,
                                  uint32_t id) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        const int ver = wl_resource_get_version(resource);
        wl_resource* kbd = wl_resource_create(client, &wl_keyboard_interface, ver, id);
        if (kbd == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(kbd, &kKeyboardInterface, self, on_keyboard_destroy);

        size_t keymap_size = 0U;
        UniqueFd keymap_fd = create_keymap_memfd(&keymap_size);
        if (keymap_fd.valid()) {
            wl_keyboard_send_keymap(
                kbd, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1,
                keymap_fd.get(), static_cast<uint32_t>(keymap_size));
        }
        if (ver >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION) {
            wl_keyboard_send_repeat_info(kbd, 25, 600);
        }

        if (self != nullptr) {
            self->keyboards.push_back(kbd);
            if (self->focused_surface != nullptr && self->window_focused) {
                self->keyboard_entered = true;
                self->send_keyboard_enter_to(kbd, self->focused_surface);
            }
        }
    }

    static void seat_get_touch(wl_client* client,
                               wl_resource* resource,
                               uint32_t id) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        wl_resource* touch = wl_resource_create(
            client, &wl_touch_interface, wl_resource_get_version(resource), id);
        if (touch == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(touch, &kTouchInterface, self, on_touch_destroy);
        if (self != nullptr) {
            self->touches.push_back(touch);
        }
    }

    static void bind_seat(wl_client* client,
                          void* data,
                          uint32_t version,
                          uint32_t id) noexcept {
        const uint32_t bound_version = version < 5U ? version : 5U;
        wl_resource* resource = wl_resource_create(
            client, &wl_seat_interface, static_cast<int>(bound_version), id);
        if (resource == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(resource, &kSeatInterface, data, nullptr);
        wl_seat_send_capabilities(
            resource,
            WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD |
                WL_SEAT_CAPABILITY_TOUCH);
        if (bound_version >= WL_SEAT_NAME_SINCE_VERSION) {
            wl_seat_send_name(resource, "seat0");
        }
    }

    /* ---- zwp_relative_pointer_manager_v1 ---- */

    static void rel_mgr_get_relative_pointer(wl_client* client,
                                             wl_resource* resource,
                                             uint32_t id,
                                             wl_resource* /*pointer*/) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        wl_resource* rp = wl_resource_create(
            client, &zwp_relative_pointer_v1_interface,
            wl_resource_get_version(resource), id);
        if (rp == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(
            rp, &kRelPointerInterface, self, on_rel_pointer_destroy);
        if (self != nullptr) {
            self->rel_pointers.push_back(rp);
        }
    }

    static void bind_rel_pointer_mgr(wl_client* client,
                                     void* data,
                                     uint32_t version,
                                     uint32_t id) noexcept {
        const uint32_t bound_version = version < 1U ? version : 1U;
        wl_resource* resource = wl_resource_create(
            client, &zwp_relative_pointer_manager_v1_interface,
            static_cast<int>(bound_version), id);
        if (resource == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(resource, &kRelPointerMgrInterface, data, nullptr);
    }

    /* ---- zwp_pointer_constraints_v1 ---- */

    static void locked_pointer_set_cursor_position_hint(wl_client* /*client*/,
                                                        wl_resource* /*resource*/,
                                                        wl_fixed_t /*surface_x*/,
                                                        wl_fixed_t /*surface_y*/) noexcept {}

    static void constraint_set_region(wl_client* /*client*/,
                                      wl_resource* /*resource*/,
                                      wl_resource* /*region*/) noexcept {}

    static void constraints_lock_pointer(wl_client* client,
                                         wl_resource* resource,
                                         uint32_t id,
                                         wl_resource* /*surface*/,
                                         wl_resource* /*pointer*/,
                                         wl_resource* /*region*/,
                                         uint32_t /*lifetime*/) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        wl_resource* lp = wl_resource_create(
            client, &zwp_locked_pointer_v1_interface,
            wl_resource_get_version(resource), id);
        if (lp == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(
            lp, &kLockedPointerInterface, self, on_locked_pointer_destroy);
        if (self != nullptr) {
            const bool was_active = self->is_constraint_active();
            self->locked_pointer = lp;
            zwp_locked_pointer_v1_send_locked(lp);
            if (!was_active) {
                self->notify_constraint_state(true);
            }
        }
    }

    static void constraints_confine_pointer(wl_client* client,
                                            wl_resource* resource,
                                            uint32_t id,
                                            wl_resource* /*surface*/,
                                            wl_resource* /*pointer*/,
                                            wl_resource* /*region*/,
                                            uint32_t /*lifetime*/) noexcept {
        auto* self = static_cast<Impl*>(wl_resource_get_user_data(resource));
        wl_resource* cp = wl_resource_create(
            client, &zwp_confined_pointer_v1_interface,
            wl_resource_get_version(resource), id);
        if (cp == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(
            cp, &kConfinedPointerInterface, self, on_confined_pointer_destroy);
        if (self != nullptr) {
            const bool was_active = self->is_constraint_active();
            self->confined_pointer = cp;
            zwp_confined_pointer_v1_send_confined(cp);
            if (!was_active) {
                self->notify_constraint_state(true);
            }
        }
    }

    static void bind_pointer_constraints(wl_client* client,
                                         void* data,
                                         uint32_t version,
                                         uint32_t id) noexcept {
        const uint32_t bound_version = version < 1U ? version : 1U;
        wl_resource* resource = wl_resource_create(
            client, &zwp_pointer_constraints_v1_interface,
            static_cast<int>(bound_version), id);
        if (resource == nullptr) {
            wl_client_post_no_memory(client);
            return;
        }
        wl_resource_set_implementation(
            resource, &kPointerConstraintsInterface, data, nullptr);
    }

    static const struct wl_pointer_interface kPointerInterface;
    static const struct wl_keyboard_interface kKeyboardInterface;
    static const struct wl_touch_interface kTouchInterface;
    static const struct wl_seat_interface kSeatInterface;
    static const struct zwp_relative_pointer_v1_interface kRelPointerInterface;
    static const struct zwp_relative_pointer_manager_v1_interface kRelPointerMgrInterface;
    static const struct zwp_locked_pointer_v1_interface kLockedPointerInterface;
    static const struct zwp_confined_pointer_v1_interface kConfinedPointerInterface;
    static const struct zwp_pointer_constraints_v1_interface kPointerConstraintsInterface;
};

const struct wl_pointer_interface SeatManager::Impl::kPointerInterface = {
    SeatManager::Impl::pointer_set_cursor,
    SeatManager::Impl::resource_release,
};

const struct wl_keyboard_interface SeatManager::Impl::kKeyboardInterface = {
    SeatManager::Impl::resource_release,
};

const struct wl_touch_interface SeatManager::Impl::kTouchInterface = {
    SeatManager::Impl::resource_release,
};

const struct wl_seat_interface SeatManager::Impl::kSeatInterface = {
    SeatManager::Impl::seat_get_pointer,
    SeatManager::Impl::seat_get_keyboard,
    SeatManager::Impl::seat_get_touch,
    SeatManager::Impl::resource_release,
};

const struct zwp_relative_pointer_v1_interface SeatManager::Impl::kRelPointerInterface = {
    SeatManager::Impl::resource_release,
};

const struct zwp_relative_pointer_manager_v1_interface SeatManager::Impl::kRelPointerMgrInterface = {
    SeatManager::Impl::resource_release,
    SeatManager::Impl::rel_mgr_get_relative_pointer,
};

const struct zwp_locked_pointer_v1_interface SeatManager::Impl::kLockedPointerInterface = {
    SeatManager::Impl::resource_release,
    SeatManager::Impl::locked_pointer_set_cursor_position_hint,
    SeatManager::Impl::constraint_set_region,
};

const struct zwp_confined_pointer_v1_interface SeatManager::Impl::kConfinedPointerInterface = {
    SeatManager::Impl::resource_release,
    SeatManager::Impl::constraint_set_region,
};

const struct zwp_pointer_constraints_v1_interface SeatManager::Impl::kPointerConstraintsInterface = {
    SeatManager::Impl::resource_release,
    SeatManager::Impl::constraints_lock_pointer,
    SeatManager::Impl::constraints_confine_pointer,
};

SeatManager::~SeatManager() noexcept {
    if (impl_ != nullptr) {
        if (impl_->pointer_constraints_global != nullptr) {
            wl_global_destroy(impl_->pointer_constraints_global);
        }
        if (impl_->rel_pointer_global != nullptr) {
            wl_global_destroy(impl_->rel_pointer_global);
        }
        if (impl_->seat_global != nullptr) {
            wl_global_destroy(impl_->seat_global);
        }
        delete impl_;
        impl_ = nullptr;
    }
}

bool SeatManager::init(wl_display* display, wc_core* core) noexcept {
    if (display == nullptr || core == nullptr) {
        return false;
    }
    auto* impl = new (std::nothrow) Impl();
    if (impl == nullptr) {
        return false;
    }
    impl->display = display;
    impl->core = core;
    impl->pointer_x = static_cast<double>(
        wc_core::logical_dim(core->output_width, core->output_scale_120)) * 0.5;
    impl->pointer_y = static_cast<double>(
        wc_core::logical_dim(core->output_height, core->output_scale_120)) * 0.5;

    impl->seat_global = wl_global_create(
        display, &wl_seat_interface, 5, impl, Impl::bind_seat);
    impl->rel_pointer_global = wl_global_create(
        display, &zwp_relative_pointer_manager_v1_interface, 1, impl,
        Impl::bind_rel_pointer_mgr);
    impl->pointer_constraints_global = wl_global_create(
        display, &zwp_pointer_constraints_v1_interface, 1, impl,
        Impl::bind_pointer_constraints);

    if (impl->seat_global == nullptr ||
        impl->rel_pointer_global == nullptr ||
        impl->pointer_constraints_global == nullptr) {
        if (impl->pointer_constraints_global != nullptr) {
            wl_global_destroy(impl->pointer_constraints_global);
        }
        if (impl->rel_pointer_global != nullptr) {
            wl_global_destroy(impl->rel_pointer_global);
        }
        if (impl->seat_global != nullptr) {
            wl_global_destroy(impl->seat_global);
        }
        delete impl;
        return false;
    }
    impl_ = impl;
    return true;
}

void SeatManager::on_surface_mapped(wl_resource* surface_res) noexcept {
    if (impl_ == nullptr || surface_res == nullptr) {
        return;
    }
    if (impl_->focused_surface != surface_res) {
        impl_->leave_all_focus();
        impl_->focused_surface = surface_res;
    }
    if (impl_->window_focused) {
        impl_->ensure_keyboard_focus();
        impl_->ensure_pointer_focus();
    }
}

void SeatManager::on_surface_destroyed(wl_resource* surface_res) noexcept {
    if (impl_ == nullptr || impl_->focused_surface != surface_res) {
        return;
    }
    impl_->release_all_pressed_state();
    impl_->focused_surface = nullptr;
    impl_->keyboard_entered = false;
    impl_->pointer_entered = false;
}

void SeatManager::handle_input(const wc_input_event_t& ev) noexcept {
    if (impl_ == nullptr) {
        return;
    }
    switch (ev.type) {
        case WC_INPUT_KEY:
        case WC_INPUT_GAMEPAD_BUTTON:
            impl_->handle_key(ev);
            break;
        case WC_INPUT_POINTER_MOTION:
            impl_->handle_pointer_motion(ev, false);
            break;
        case WC_INPUT_POINTER_MOTION_ABS:
            impl_->handle_pointer_motion(ev, true);
            break;
        case WC_INPUT_POINTER_BUTTON:
            impl_->handle_pointer_button(ev);
            break;
        case WC_INPUT_POINTER_AXIS:
            impl_->handle_pointer_axis(ev);
            break;
        case WC_INPUT_TOUCH_DOWN:
        case WC_INPUT_TOUCH_UP:
        case WC_INPUT_TOUCH_MOTION:
        case WC_INPUT_TOUCH_FRAME:
        case WC_INPUT_TOUCH_CANCEL:
            impl_->handle_touch(ev);
            break;
        case WC_INPUT_FOCUS: {
            const bool focused = (ev.u.focus.focused != 0);
            if (focused == impl_->window_focused) {
                break;
            }
            impl_->window_focused = focused;
            if (!focused) {
                impl_->release_all_pressed_state();
                impl_->leave_all_focus();
            } else {
                impl_->ensure_keyboard_focus();
                impl_->ensure_pointer_focus();
            }
            break;
        }
        case WC_INPUT_TABLET_FRAME:
            impl_->handle_tablet_pointer_fallback(ev);
            break;
        case WC_INPUT_GAMEPAD_AXIS:
        default:
            break;
    }
}

void SeatManager::reset_input_state() noexcept {
    if (impl_ == nullptr) {
        return;
    }
    impl_->release_all_pressed_state();
}

void SeatManager::on_client_disconnected() noexcept {
    if (impl_ == nullptr) {
        return;
    }
    const bool had_constraint = impl_->is_constraint_active();
    impl_->pointers.clear();
    impl_->keyboards.clear();
    impl_->touches.clear();
    impl_->rel_pointers.clear();
    impl_->locked_pointer = nullptr;
    impl_->confined_pointer = nullptr;
    impl_->focused_surface = nullptr;
    impl_->keyboard_entered = false;
    impl_->pointer_entered = false;
    impl_->keys_down.fill(0U);
    impl_->extended_keys_down.clear();
    impl_->mods_depressed = 0U;
    impl_->mods_locked = 0U;
    impl_->buttons_down.clear();
    impl_->active_touches.clear();
    impl_->tablet_fallback_tip_down = false;
    impl_->tablet_fallback_buttons = 0U;
    if (had_constraint) {
        impl_->notify_constraint_state(false);
    }
}

}  // namespace wc
