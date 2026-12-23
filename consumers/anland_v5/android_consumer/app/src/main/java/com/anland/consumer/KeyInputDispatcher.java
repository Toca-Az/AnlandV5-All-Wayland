package com.anland.consumer;

import android.content.Context;
import android.content.SharedPreferences;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.View;
import android.widget.Toast;

import com.anland.consumer.hud.HudOverlayView;

import java.util.ArrayList;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;

/**
 * Handles keyboard forwarding, per-key Android passthrough policies,
 * local shortcut matching/execution, and Back-key pointer-capture release.
 */
final class KeyInputDispatcher {
    interface Host {
        Context getContext();
        SharedPreferences getPrefs();
        Native getNative();
        ImmersiveInputController getImmersive();
        Clipboard getClipboard();
        HudOverlayView getHudOverlay();
        View getRootView();
        void switchSessionIfNeeded();
        void applyHudVisibility();
        void releasePointerCaptureFromBack();
        boolean handlePointerCaptureBackKey(KeyEvent event);
        boolean isMouseKeyEvent(KeyEvent event);
        boolean superOnKeyDown(int keyCode, KeyEvent event);
        boolean superOnKeyUp(int keyCode, KeyEvent event);
        void runOnUiThread(Runnable action);
    }

    private static final String KEY_USE_HUD_OVERLAY = "use_hud_overlay";

    private final Host host;
    private final HashSet<Integer> consumedShortcutKeys = new HashSet<>();
    private boolean fnKeyHeld = false;

    /**
     * evdev codes this window forwarded through the ordinary path and has not
     * released.
     */
    private final LinkedHashSet<Integer> forwardedKeys = new LinkedHashSet<>();

    KeyInputDispatcher(Host host) {
        this.host = host;
    }

    boolean onKeyDown(int keyCode, KeyEvent event) {
        if (handleSourceAwareKey(event))
            return true;
        if (handleLocalShortcutKey(event))
            return true;
        if (event.getRepeatCount() > 0)
            return shouldPassThroughToAndroid(event)
                    ? host.superOnKeyDown(keyCode, event) : true;

        if (shouldPassThroughToAndroid(event))
            return host.superOnKeyDown(keyCode, event);

        forwardKeyToLinux(event);
        return true;
    }

    boolean onKeyUp(int keyCode, KeyEvent event) {
        if (handleSourceAwareKey(event))
            return true;
        if (handleLocalShortcutKey(event))
            return true;
        if (shouldPassThroughToAndroid(event))
            return host.superOnKeyUp(keyCode, event);
        forwardKeyToLinux(event);
        return true;
    }

    void onBackPressed() {
        HudOverlayView hud = host.getHudOverlay();
        if (hud != null && hud.isEditMode()) {
            hud.requestExit();
            return;
        }
        View root = host.getRootView();
        if (root != null && root.hasPointerCapture()) {
            host.releasePointerCaptureFromBack();
        }
    }

    void onLocalShortcut(int action) {
        host.runOnUiThread(() -> executeLocalShortcut(action));
    }

    /**
     * Releases every key this window forwarded and never saw released, in
     * reverse press order so a modifier is lifted after the key it modified.
     */
    void releaseAllForwardedKeys() {
        if (forwardedKeys.isEmpty())
            return;
        Native nativeHandle = host.getNative();
        if (nativeHandle != null) {
            List<Integer> held = new ArrayList<>(forwardedKeys);
            for (int index = held.size() - 1; index >= 0; index--)
                nativeHandle.sendKey(1, held.get(index));
        }
        forwardedKeys.clear();
        consumedShortcutKeys.clear();
        fnKeyHeld = false;
    }

    private boolean handleSourceAwareKey(KeyEvent event) {
        // First: the immersive toggle is the way out of a session that has taken
        // every input device, so nothing else may consume it.
        ImmersiveInputController immersive = host.getImmersive();
        if (immersive != null && immersive.handleKey(event))
            return true;
        InputDevice controller = event.getDevice();
        if (controller != null
                && (controller.supportsSource(InputDevice.SOURCE_GAMEPAD)
                    || controller.supportsSource(InputDevice.SOURCE_JOYSTICK)))
            return true; // Desktop reads /dev/input evdev directly; controller buttons/dpad must not become Wayland keys.
        if (host.handlePointerCaptureBackKey(event))
            return true;
        // Mouse Back is already forwarded as BTN_SIDE from the MotionEvent path.
        // Swallow Android's duplicate KEYCODE_BACK so it does not release capture.
        return event.getKeyCode() == KeyEvent.KEYCODE_BACK && host.isMouseKeyEvent(event);
    }

    void pushClipboardToRemote() {
        Clipboard clipboard = host.getClipboard();
        if (clipboard != null && clipboard.forcePushClipboard()) {
            Toast.makeText(host.getContext(),
                    R.string.hud_clip_pushed, Toast.LENGTH_SHORT).show();
        } else {
            Toast.makeText(host.getContext(),
                    R.string.hud_clip_empty, Toast.LENGTH_SHORT).show();
        }
    }

    void pullClipboardFromRemote() {
        Clipboard clipboard = host.getClipboard();
        if (clipboard != null && clipboard.applyRemoteClipboard()) {
            Toast.makeText(host.getContext(),
                    R.string.hud_clip_pulled, Toast.LENGTH_SHORT).show();
        } else {
            Toast.makeText(host.getContext(),
                    R.string.hud_clip_remote_empty, Toast.LENGTH_SHORT).show();
        }
    }

    private void toggleHudOverlay() {
        host.switchSessionIfNeeded();
        SharedPreferences prefs = host.getPrefs();
        boolean next = !prefs.getBoolean(KEY_USE_HUD_OVERLAY, true);
        prefs.edit().putBoolean(KEY_USE_HUD_OVERLAY, next).apply();
        HudOverlayView hud = host.getHudOverlay();
        if (!next && hud != null && hud.isEditMode()) {
            hud.requestExit();
        }
        host.applyHudVisibility();
        Toast.makeText(host.getContext(),
                next ? R.string.hud_toggled_on : R.string.hud_toggled_off,
                Toast.LENGTH_SHORT).show();
    }

    private void executeLocalShortcut(int action) {
        switch (action) {
            case LocalShortcuts.ACTION_TOGGLE_HUD:
                toggleHudOverlay();
                break;
            case LocalShortcuts.ACTION_CLIP_UP:
                pushClipboardToRemote();
                break;
            case LocalShortcuts.ACTION_CLIP_DOWN:
                pullClipboardFromRemote();
                break;
            default:
                break;
        }
    }

    private boolean handleLocalShortcutKey(KeyEvent event) {
        int keyCode = event.getKeyCode();
        if (LocalShortcuts.isFnKey(keyCode, event.getScanCode())) {
            fnKeyHeld = event.getAction() == KeyEvent.ACTION_DOWN;
            return false;
        }
        if (event.getAction() == KeyEvent.ACTION_UP) {
            if (consumedShortcutKeys.remove(keyCode))
                return true;
            return LocalShortcuts.matchKeyEvent(
                    host.getPrefs(), event, fnKeyHeld)
                    != LocalShortcuts.ACTION_NONE;
        }
        host.switchSessionIfNeeded();
        SharedPreferences prefs = host.getPrefs();
        int action = LocalShortcuts.matchKeyEvent(prefs, event, fnKeyHeld);
        if (action == LocalShortcuts.ACTION_NONE)
            return false;
        if (event.getRepeatCount() == 0) {
            consumedShortcutKeys.add(keyCode);
            executeLocalShortcut(action);
        }
        return true;
    }

    private boolean shouldPassThroughToAndroid(KeyEvent event) {
        int evdev = KeyResolver.resolveEvdevCode(event.getKeyCode(), event.getScanCode(), false);
        if (evdev <= 0)
            return false;
        host.switchSessionIfNeeded();
        SharedPreferences prefs = host.getPrefs();
        return KeyboardKeyPolicy.MODE_ANDROID.equals(
                KeyboardKeyPolicy.getPolicy(prefs, evdev));
    }

    private boolean forwardKeyToLinux(KeyEvent event) {
        int evdev = KeyResolver.resolveEvdevCode(event.getKeyCode(), event.getScanCode(), false);
        if (evdev < 0)
            return false;
        host.switchSessionIfNeeded();
        SharedPreferences prefs = host.getPrefs();
        String policy = KeyboardKeyPolicy.getPolicy(prefs, evdev);
        if (KeyboardKeyPolicy.MODE_ANDROID.equals(policy))
            return false;
        int target = KeyboardKeyPolicy.parseBindTarget(policy);
        if (target > 0)
            evdev = target;
        if (event.getAction() == KeyEvent.ACTION_DOWN)
            forwardedKeys.add(evdev);
        else
            forwardedKeys.remove(evdev);
        Native nativeHandle = host.getNative();
        if (nativeHandle != null) {
            nativeHandle.sendKey(event.getAction() == KeyEvent.ACTION_DOWN ? 0 : 1, evdev);
        }
        return true;
    }
}
