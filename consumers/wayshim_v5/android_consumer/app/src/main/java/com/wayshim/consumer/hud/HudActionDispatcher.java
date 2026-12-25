package com.wayshim.consumer.hud;

import android.view.View;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * Modifier latch state and {@link HudAction} dispatch for {@link HudOverlayView}.
 */
final class HudActionDispatcher {

    static final class ModState {
        int evdev;
        boolean active;
        boolean locked;
    }

    private final Map<Integer, ModState> mModifiers = new HashMap<>();

    boolean hasActiveModifier() {
        for (ModState m : mModifiers.values()) {
            if (m.active) return true;
        }
        return false;
    }

    void sendKeyComboFromExternal(HudOverlayView.HudHost host, int evdevScancode) {
        sendWithModifiers(host, () -> {
            if (host != null) {
                host.sendKey(0, evdevScancode);
                host.sendKey(1, evdevScancode);
            }
        });
    }

    void reset(HudOverlayView.HudHost host) {
        for (ModState m : mModifiers.values()) {
            if (m.active && host != null) host.sendKey(1, m.evdev);
            m.active = false;
            m.locked = false;
        }
    }

    void dispatch(View anchor, HudOverlayView.HudHost host, HudAction action,
                  boolean isEditMode, Runnable toggleHudHidden,
                  java.util.function.IntConsumer switchLayoutSlot) {
        if (action == null || host == null || isEditMode) return;

        if (HudAction.TYPE_KEY.equals(action.type)) {
            if (action.code <= 0) return;
            sendWithModifiers(host, () -> {
                host.sendKey(0, action.code);
                host.sendKey(1, action.code);
            });
        } else if (HudAction.TYPE_MODIFIER.equals(action.type)) {
            toggleModifier(action.code);
        } else if (HudAction.TYPE_COMBO.equals(action.type)) {
            HudAction.sendComboKeys(anchor, action.comboKeys,
                    (down, code) -> host.sendKey(down ? 0 : 1, code));
        } else if (HudAction.TYPE_TEXT.equals(action.type)) {
            sendWithModifiers(host, () -> host.sendTextInput(action.text.getBytes()));
        } else if (HudAction.TYPE_SYSTEM.equals(action.type)) {
            switch (action.systemCommand) {
                case "switch_layout_1": anchor.post(() -> switchLayoutSlot.accept(0)); break;
                case "switch_layout_2": anchor.post(() -> switchLayoutSlot.accept(1)); break;
                case "switch_layout_3": anchor.post(() -> switchLayoutSlot.accept(2)); break;
                case "toggle_vk": host.toggleVirtualKeyboard(); break;
                case "toggle_hud_hidden": toggleHudHidden.run(); break;
                case "open_settings": host.openSettings(); break;
                case "clipboard_push": host.pushClipboardToRemote(); break;
                case "clipboard_pull": host.pullClipboardFromRemote(); break;
                case "mouse_left": HudAction.sendMouseClick(anchor, 0x110, host::sendMouseButton); break;
                case "mouse_right": HudAction.sendMouseClick(anchor, 0x111, host::sendMouseButton); break;
                case "mouse_middle": HudAction.sendMouseClick(anchor, 0x112, host::sendMouseButton); break;
                default: break;
            }
        }
    }

    private void toggleModifier(int evdev) {
        ModState state = mModifiers.get(evdev);
        if (state == null) {
            state = new ModState();
            state.evdev = evdev;
            mModifiers.put(evdev, state);
        }
        setModifierActive(state, !state.active);
    }

    private void setModifierActive(ModState state, boolean active) {
        state.active = active;
        if (!active) state.locked = false;
    }

    private void sendWithModifiers(HudOverlayView.HudHost host, Runnable emit) {
        List<ModState> held = new ArrayList<>();
        for (ModState m : mModifiers.values()) {
            if (m.active) held.add(m);
        }
        for (ModState m : held) {
            if (host != null) host.sendKey(0, m.evdev);
        }
        emit.run();
        for (int i = held.size() - 1; i >= 0; i--) {
            if (host != null) host.sendKey(1, held.get(i).evdev);
        }
        for (ModState m : held) {
            if (!m.locked) setModifierActive(m, false);
        }
    }
}
