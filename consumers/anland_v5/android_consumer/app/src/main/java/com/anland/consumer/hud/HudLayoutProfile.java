package com.anland.consumer.hud;

import org.json.JSONException;
import org.json.JSONObject;

/**
 * Root profile managing separate Portrait and Landscape layouts, persistence, and default factory presets.
 */
public final class HudLayoutProfile {
    public int version = 3;
    public String profileName = "Desktop WM Profile";
    public boolean firstTimeNoticeShown = false;

    public HudLayout portraitLayout = new HudLayout();
    public HudLayout landscapeLayout = new HudLayout();
    /**
     * Second HUD layer that shows while the virtual keyboard is up. Same kind
     * of widgets, separate layout, and deliberately empty by default: nothing
     * appears until the user puts something there.
     */
    public HudLayout keyboardPortraitLayout = new HudLayout();
    public HudLayout keyboardLandscapeLayout = new HudLayout();

    // Slot 2 has a built-in default; slot 3 starts empty.
    private final HudLayout[][] extraLayouts = {
            {new HudLayout(), new HudLayout(), new HudLayout(), new HudLayout()},
            {new HudLayout(), new HudLayout(), new HudLayout(), new HudLayout()}
    };

    public HudLayout getLayout(int slot, boolean landscape, boolean keyboard) {
        if (slot < 1 || slot > 2) {
            return keyboard ? (landscape ? keyboardLandscapeLayout : keyboardPortraitLayout)
                    : (landscape ? landscapeLayout : portraitLayout);
        }
        return extraLayouts[slot - 1][(keyboard ? 2 : 0) + (landscape ? 1 : 0)];
    }

    public HudLayoutProfile() {
        initDefaults();
    }

    private void initDefaults() {
        portraitLayout = createDefaultPortraitLayout();
        landscapeLayout = createSteamDeckLayout();
    }

    /**
     * User's actual live Portrait Layout:
     * - Right pill Super Gesture widget (Super+Left, Super+Right, Super+F, Toggle IME)
     * - Quick action buttons: Q (Super+Q), OV (Super+O / Overview), CP (Ctrl+Shift+V / Copy-Paste)
     */
    public static HudLayout createDefaultPortraitLayout() {
        HudLayout layout = new HudLayout();
        layout.dockEnabled = false;

        // 1. Super Gesture Bar
        HudButton gesture = new HudButton();
        gesture.widgetType = HudButton.WIDGET_SUPER_GESTURE;
        gesture.label = "";
        gesture.posXPercent = 0.817f;
        gesture.posYPercent = 0.397f;
        gesture.widthDp = 120;
        gesture.heightDp = 30;
        gesture.cornerRadiusDp = 0;
        gesture.opacity = 0.85f;
        gesture.action = HudAction.key(0);
        gesture.swipeLeftAction = HudAction.combo(125, 105);   // Super + Left
        gesture.swipeRightAction = HudAction.combo(125, 106);  // Super + Right
        gesture.swipeUpAction = HudAction.combo(125, 33);      // Super + F (Fullscreen)
        gesture.swipeDownAction = HudAction.system("toggle_ime"); // Toggle Soft Keyboard
        gesture.swipeThresholdDp = 30;
        layout.floatingButtons.add(gesture);

        // 2. Q button (Super + Q / Settings)
        HudButton btnQ = new HudButton();
        btnQ.label = "Q";
        btnQ.posXPercent = 0.919f;
        btnQ.posYPercent = 0.437f;
        btnQ.widthDp = 36;
        btnQ.heightDp = 36;
        btnQ.cornerRadiusDp = 0;
        btnQ.opacity = 0.85f;
        btnQ.action = HudAction.combo(125, 16); // Super + Q (Close window)
        btnQ.popupAction = HudAction.system("open_settings");
        btnQ.sendOnRelease = true;
        layout.floatingButtons.add(btnQ);

        // 3. OV button (Super + O / Enter)
        HudButton btnOv = new HudButton();
        btnOv.label = "OV";
        btnOv.posXPercent = 0.812f;
        btnOv.posYPercent = 0.437f;
        btnOv.widthDp = 36;
        btnOv.heightDp = 36;
        btnOv.cornerRadiusDp = 0;
        btnOv.opacity = 0.85f;
        btnOv.action = HudAction.combo(125, 24); // Super + O (Overview)
        btnOv.sendOnRelease = true;
        btnOv.popupAction = HudAction.key(28);   // Enter
        layout.floatingButtons.add(btnOv);

        // 4. CP button (Ctrl+Shift+V / Ctrl+Shift+C)
        HudButton btnCp = new HudButton();
        btnCp.label = "CP";
        btnCp.posXPercent = 0.715f;
        btnCp.posYPercent = 0.437f;
        btnCp.widthDp = 36;
        btnCp.heightDp = 36;
        btnCp.cornerRadiusDp = 0;
        btnCp.opacity = 0.85f;
        btnCp.action = HudAction.combo(29, 42, 47);      // Ctrl + Shift + V (Paste)
        btnCp.sendOnRelease = true;
        btnCp.popupAction = HudAction.combo(29, 42, 46); // Ctrl + Shift + C (Copy)
        layout.floatingButtons.add(btnCp);

        return layout;
    }

    /**
     * Authentic Steam Deck Handheld Console Preset (Based on user-refined ergonomics):
     * - Left: keyboard D-pad and Settings.
     * - Right: horizontal scrollbar, touchpad and keyboard toggle.
     */
    /* Always the landscape handheld layout: this preset has no portrait
     * variant, so it takes no orientation argument. */
    public static HudLayout createSteamDeckLayout() {
        HudLayout layout = new HudLayout();
        layout.dockEnabled = false;

        // ===== Left Grip =====

        // 4. D-Pad (Sliding 3D Cross)
        HudButton dpad = new HudButton();
        dpad.widgetType = HudButton.WIDGET_DPAD;
        dpad.label = "D-PAD";
        dpad.widthDp = 124;
        dpad.heightDp = 124;
        dpad.cornerRadiusDp = 62;
        dpad.posXPercent = 0.07046875f;
        dpad.posYPercent = 0.6173611f;
        layout.floatingButtons.add(dpad);

        // 5. Bottom Left: Settings
        HudButton btnSettings = new HudButton();
        btnSettings.label = "⚙";
        btnSettings.action = HudAction.system("open_settings");
        btnSettings.widthDp = 42;
        btnSettings.heightDp = 30;
        btnSettings.cornerRadiusDp = 0;
        btnSettings.posXPercent = 0.1104688f;
        btnSettings.posYPercent = 0.9309028f;
        layout.floatingButtons.add(btnSettings);

        // ===== Right Grip =====

        // 4. Horizontal ScrollBar Widget (placed directly on top of Touchpad)
        HudButton deckScroll = new HudButton();
        deckScroll.widgetType = HudButton.WIDGET_SCROLLBAR;
        deckScroll.label = "☰";
        deckScroll.trackpointMode = "horizontal";
        deckScroll.trackpointSensitivity = 1.5f;
        deckScroll.trackpointDeadzoneDp = 4;
        deckScroll.widthDp = 92;
        deckScroll.heightDp = 22;
        deckScroll.cornerRadiusDp = 0;
        deckScroll.posXPercent = 0.9200000f;
        deckScroll.posYPercent = 0.6173611f;
        layout.floatingButtons.add(deckScroll);

        // 5. Dedicated Steam Deck Haptic Trackpad
        HudButton deckTrackpad = new HudButton();
        deckTrackpad.widgetType = HudButton.WIDGET_TOUCHPAD;
        deckTrackpad.label = "TOUCHPAD";
        deckTrackpad.trackpointMode = "mouse";
        deckTrackpad.trackpointSensitivity = 1.4f;
        deckTrackpad.trackpointDeadzoneDp = 4;
        deckTrackpad.widthDp = 92;
        deckTrackpad.heightDp = 92;
        deckTrackpad.cornerRadiusDp = 0;
        deckTrackpad.posXPercent = 0.9200000f;
        deckTrackpad.posYPercent = 0.7729167f;
        layout.floatingButtons.add(deckTrackpad);

        // 6. Bottom Right: KB and MENU
        HudButton btnVk = new HudButton();
        btnVk.label = "KB";
        btnVk.action = HudAction.system("toggle_vk");
        btnVk.sendOnRelease = true;
        btnVk.longPressAction = HudAction.system("toggle_hud_hidden");
        btnVk.widthDp = 42;
        btnVk.heightDp = 30;
        btnVk.cornerRadiusDp = 0;
        btnVk.posXPercent = 0.8926563f;
        btnVk.posYPercent = 0.9333333f;
        layout.floatingButtons.add(btnVk);

        return layout;
    }

    /** A portable file contains exactly one slot and its four layers. */
    public JSONObject exportSlot(int slot) throws JSONException {
        if (slot < 0 || slot > 2) throw new JSONException("Invalid layout slot");
        JSONObject result = new JSONObject();
        result.put("format", "anland-hud-layout");
        result.put("version", 1);
        JSONObject layouts = new JSONObject();
        layouts.put("portrait", getLayout(slot, false, false).toJSON());
        layouts.put("landscape", getLayout(slot, true, false).toJSON());
        layouts.put("keyboard_portrait", getLayout(slot, false, true).toJSON());
        layouts.put("keyboard_landscape", getLayout(slot, true, true).toJSON());
        result.put("layout", layouts);
        return result;
    }

    /** Imports one slot from a portable file or an older full-profile export. */
    public void importSlot(JSONObject document, int source, int destination) throws JSONException {
        if (source < 0 || source > 2 || destination < 0 || destination > 2)
            throw new JSONException("Invalid layout slot");
        boolean portable = "anland-hud-layout".equals(document.optString("format"));
        if (document.has("format") && !portable) throw new JSONException("Unknown layout format");
        JSONObject layouts = portable ? document.getJSONObject("layout")
                : source == 0 ? document : document.getJSONObject("layout_" + (source + 1));
        String[] keys = portable || source != 0
                ? new String[]{"portrait", "landscape", "keyboard_portrait", "keyboard_landscape"}
                : new String[]{"portrait_layout", "landscape_layout", "keyboard_portrait_layout", "keyboard_landscape_layout"};
        HudLayout[] parsed = new HudLayout[4];
        for (int i = 0; i < keys.length; i++) {
            // Old profiles may predate keyboard layers; those start empty.
            if (!portable && source == 0 && i >= 2 && !layouts.has(keys[i])) {
                parsed[i] = new HudLayout();
                continue;
            }
            JSONObject item = layouts.getJSONObject(keys[i]);
            if (item.has("floating_buttons") && item.optJSONArray("floating_buttons") == null ||
                    item.has("dock_items") && item.optJSONArray("dock_items") == null)
                throw new JSONException("Invalid layout controls");
            parsed[i] = HudLayout.fromJSON(item);
        }
        if (destination == 0) {
            portraitLayout = parsed[0];
            landscapeLayout = parsed[1];
            keyboardPortraitLayout = parsed[2];
            keyboardLandscapeLayout = parsed[3];
        } else {
            System.arraycopy(parsed, 0, extraLayouts[destination - 1], 0, parsed.length);
        }
    }

    public JSONObject toJSON() throws JSONException {
        JSONObject obj = new JSONObject();
        obj.put("version", version);
        obj.put("profile_name", profileName);
        obj.put("first_time_notice_shown", firstTimeNoticeShown);
        obj.put("portrait_layout", portraitLayout.toJSON());
        obj.put("landscape_layout", landscapeLayout.toJSON());
        obj.put("keyboard_portrait_layout", keyboardPortraitLayout.toJSON());
        obj.put("keyboard_landscape_layout", keyboardLandscapeLayout.toJSON());
        for (int slot = 1; slot <= 2; slot++) {
            JSONObject extra = new JSONObject();
            extra.put("portrait", getLayout(slot, false, false).toJSON());
            extra.put("landscape", getLayout(slot, true, false).toJSON());
            extra.put("keyboard_portrait", getLayout(slot, false, true).toJSON());
            extra.put("keyboard_landscape", getLayout(slot, true, true).toJSON());
            obj.put("layout_" + (slot + 1), extra);
        }
        return obj;
    }

    public static HudLayoutProfile fromJSON(String jsonStr) {
        if (jsonStr == null || jsonStr.trim().isEmpty()) {
            return new HudLayoutProfile();
        }
        try {
            JSONObject obj = new JSONObject(jsonStr);
            HudLayoutProfile p = new HudLayoutProfile();
            p.version = obj.optInt("version", 2);
            p.profileName = obj.optString("profile_name", "Desktop WM Profile");
            p.firstTimeNoticeShown = obj.optBoolean("first_time_notice_shown", false);
            if (obj.has("portrait_layout")) {
                p.portraitLayout = HudLayout.fromJSON(obj.optJSONObject("portrait_layout"));
            }
            if (obj.has("landscape_layout")) {
                p.landscapeLayout = HudLayout.fromJSON(obj.optJSONObject("landscape_layout"));
            }
            // The keyboard layer never falls back to a preset: empty is a
            // perfectly valid layout there, and that is the default.
            if (obj.has("keyboard_portrait_layout")) {
                HudLayout kb = HudLayout.fromJSON(obj.optJSONObject("keyboard_portrait_layout"));
                if (kb != null) p.keyboardPortraitLayout = kb;
            }
            if (obj.has("keyboard_landscape_layout")) {
                HudLayout kb = HudLayout.fromJSON(obj.optJSONObject("keyboard_landscape_layout"));
                if (kb != null) p.keyboardLandscapeLayout = kb;
            }
            String[] keys = {"portrait", "landscape", "keyboard_portrait", "keyboard_landscape"};
            for (int slot = 1; slot <= 2; slot++) {
                JSONObject extra = obj.optJSONObject("layout_" + (slot + 1));
                if (extra == null) continue;
                for (int i = 0; i < keys.length; i++) {
                    JSONObject layout = extra.optJSONObject(keys[i]);
                    if (layout != null) p.extraLayouts[slot - 1][i] = HudLayout.fromJSON(layout);
                }
            }
            p.version = 3;
            return p;
        } catch (Exception e) {
            return new HudLayoutProfile();
        }
    }

    /** Apply Flat Pewter UI styling across all layouts in this profile, preserving positions, sizes, and actions. */
    public void applyFlatPewterTheme() {
        applyToLayout(portraitLayout);
        applyToLayout(landscapeLayout);
        applyToLayout(keyboardPortraitLayout);
        applyToLayout(keyboardLandscapeLayout);
        for (HudLayout[] slotLayouts : extraLayouts) {
            for (HudLayout l : slotLayouts) {
                applyToLayout(l);
            }
        }
    }

    private static void applyToLayout(HudLayout layout) {
        if (layout == null) return;
        if (layout.floatingButtons != null) {
            for (HudButton b : layout.floatingButtons) {
                HudButton.applyFlatPewterStyle(b);
            }
        }
        if (layout.dockItems != null) {
            for (HudButton b : layout.dockItems) {
                HudButton.applyFlatPewterStyle(b);
            }
        }
    }
}
