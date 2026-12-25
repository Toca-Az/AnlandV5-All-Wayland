package com.wayshim.consumer;

import android.content.SharedPreferences;
import android.view.KeyEvent;

/**
 * User-configurable shortcuts (single key or modifier + key) handled locally
 * by the Android consumer (floating HUD toggle, clipboard push/pull) instead of
 * being forwarded to the Wayland desktop.
 */
final class LocalShortcuts {
    static final int ACTION_NONE = 0;
    static final int ACTION_TOGGLE_HUD = 1;
    static final int ACTION_CLIP_UP = 2;
    static final int ACTION_CLIP_DOWN = 3;

    static final int MOD_CTRL  = 1 << 0;
    static final int MOD_ALT   = 1 << 1;
    static final int MOD_SHIFT = 1 << 2;
    static final int MOD_META  = 1 << 3;
    static final int MOD_FN    = 1 << 4;

    static final String KEY_HUD_TOGGLE_KEYCODE = "hud_toggle_keycode";
    static final String KEY_HUD_TOGGLE_SCANCODE = "hud_toggle_scancode";
    static final String KEY_HUD_TOGGLE_MODS = "hud_toggle_mods";
    static final String KEY_CLIP_UP_KEYCODE = "clip_up_keycode";
    static final String KEY_CLIP_UP_SCANCODE = "clip_up_scancode";
    static final String KEY_CLIP_UP_MODS = "clip_up_mods";
    static final String KEY_CLIP_DOWN_KEYCODE = "clip_down_keycode";
    static final String KEY_CLIP_DOWN_SCANCODE = "clip_down_scancode";
    static final String KEY_CLIP_DOWN_MODS = "clip_down_mods";

    private LocalShortcuts() {
    }

    static boolean isFnKey(int keyCode, int scanCode) {
        return keyCode == KeyEvent.KEYCODE_FUNCTION
                || keyCode == KeyEvent.KEYCODE_F23
                || scanCode == 464
                || scanCode == 193;
    }

    static int modsFromKeyEvent(KeyEvent event, boolean fnHeld) {
        if (event == null)
            return fnHeld ? MOD_FN : 0;
        int mods = 0;
        if (event.isCtrlPressed())
            mods |= MOD_CTRL;
        if (event.isAltPressed())
            mods |= MOD_ALT;
        if (event.isShiftPressed())
            mods |= MOD_SHIFT;
        if (event.isMetaPressed())
            mods |= MOD_META;
        if (fnHeld || event.isFunctionPressed())
            mods |= MOD_FN;
        return mods;
    }

    static String formatCombo(int mods, String keyName) {
        if (mods == 0)
            return keyName;
        StringBuilder sb = new StringBuilder();
        if ((mods & MOD_CTRL) != 0)
            sb.append("Ctrl + ");
        if ((mods & MOD_ALT) != 0)
            sb.append("Alt + ");
        if ((mods & MOD_SHIFT) != 0)
            sb.append("Shift + ");
        if ((mods & MOD_META) != 0)
            sb.append("Super + ");
        if ((mods & MOD_FN) != 0)
            sb.append("Fn + ");
        sb.append(keyName);
        return sb.toString();
    }

    static int resolveEvdevCode(SharedPreferences prefs, String keyPref, String scanPref) {
        if (prefs == null)
            return -1;
        int scan = prefs.getInt(scanPref, -1);
        if (scan > 0)
            return scan;
        int keycode = prefs.getInt(keyPref, -1);
        if (keycode > 0) {
            int mapped = KeyCodeMapper.getScanCode(keycode);
            if (mapped > 0)
                return mapped;
        }
        return -1;
    }

    static int resolveMods(SharedPreferences prefs, String modsPref) {
        return prefs == null ? 0 : prefs.getInt(modsPref, 0);
    }

    static int matchKeyEvent(SharedPreferences prefs, KeyEvent event, boolean fnHeld) {
        if (prefs == null || event == null)
            return ACTION_NONE;
        if (matchesBinding(prefs, KEY_HUD_TOGGLE_KEYCODE, KEY_HUD_TOGGLE_SCANCODE,
                KEY_HUD_TOGGLE_MODS, event, fnHeld))
            return ACTION_TOGGLE_HUD;
        if (matchesBinding(prefs, KEY_CLIP_UP_KEYCODE, KEY_CLIP_UP_SCANCODE,
                KEY_CLIP_UP_MODS, event, fnHeld))
            return ACTION_CLIP_UP;
        if (matchesBinding(prefs, KEY_CLIP_DOWN_KEYCODE, KEY_CLIP_DOWN_SCANCODE,
                KEY_CLIP_DOWN_MODS, event, fnHeld))
            return ACTION_CLIP_DOWN;
        return ACTION_NONE;
    }

    private static boolean matchesBinding(SharedPreferences prefs, String keyPref,
                                          String scanPref, String modsPref,
                                          KeyEvent event, boolean fnHeld) {
        int boundKey = prefs.getInt(keyPref, -1);
        int boundScan = prefs.getInt(scanPref, -1);
        if (boundKey <= 0 && boundScan <= 0)
            return false;
        int boundMods = resolveMods(prefs, modsPref);
        int eventMods = modsFromKeyEvent(event, fnHeld);
        if (boundMods == 0 && (KeyEvent.isModifierKey(boundKey) || isFnKey(boundKey, boundScan))) {
            int selfBit = ownModifierBit(event);
            if ((eventMods & ~selfBit) != 0)
                return false;
        } else if (eventMods != boundMods) {
            return false;
        }
        int eventScan = event.getScanCode();
        if (boundScan > 0 && eventScan > 0)
            return boundScan == eventScan;
        int eventKey = event.getKeyCode();
        if (boundKey > 0 && eventKey > 0 && boundKey == eventKey)
            return true;
        int resolvedBound = resolveEvdevCode(prefs, keyPref, scanPref);
        int resolvedEvent = eventScan > 0 ? eventScan : KeyCodeMapper.getScanCode(eventKey);
        return resolvedBound > 0 && resolvedEvent > 0 && resolvedBound == resolvedEvent;
    }

    private static int ownModifierBit(KeyEvent event) {
        if (event == null)
            return 0;
        int keyCode = event.getKeyCode();
        if (isFnKey(keyCode, event.getScanCode()))
            return MOD_FN;
        switch (keyCode) {
            case KeyEvent.KEYCODE_CTRL_LEFT:
            case KeyEvent.KEYCODE_CTRL_RIGHT:
                return MOD_CTRL;
            case KeyEvent.KEYCODE_ALT_LEFT:
            case KeyEvent.KEYCODE_ALT_RIGHT:
                return MOD_ALT;
            case KeyEvent.KEYCODE_SHIFT_LEFT:
            case KeyEvent.KEYCODE_SHIFT_RIGHT:
                return MOD_SHIFT;
            case KeyEvent.KEYCODE_META_LEFT:
            case KeyEvent.KEYCODE_META_RIGHT:
                return MOD_META;
            default:
                return 0;
        }
    }
}
