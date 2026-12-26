package com.wayshim.consumer;

import android.content.Context;
import android.content.SharedPreferences;

/**
 * Centralized, typed access to {@code wayshim_settings} {@link SharedPreferences}.
 * Eliminates scattered raw preference reads/writes across Activities and Services.
 */
public final class AppSettingsStore {
    public static final String PREFS_NAME = "wayshim_settings";

    // Display
    public static final String KEY_CUSTOM_WIDTH = "custom_width";
    public static final String KEY_CUSTOM_HEIGHT = "custom_height";
    public static final String KEY_AUTO_STRETCH = "auto_stretch";
    public static final String KEY_DISPLAY_SCALE_120 = "display_scale_120";
    public static final String KEY_HDR_ENABLED = "hdr_enabled";
    public static final String KEY_SECOND_WINDOW_SOCKET = "second_window_socket";
    public static final String KEY_OPLUS_REFRESH_RATE_LOCK = OplusRefreshRateLease.KEY_ENABLED;

    // Audio & Camera
    public static final String KEY_MIC_ENABLED = "mic_enabled";
    public static final String KEY_CAMERA_ENABLED = "camera_enabled";
    public static final String KEY_AUDIO_KEEPALIVE = "audio_keepalive";
    public static final String KEY_SPEAKER_LATENCY_MS = "speaker_latency_ms";
    public static final String KEY_MIC_LATENCY_MS = "mic_latency_ms";

    // Session & Performance
    public static final String KEY_TOPAPP_SCHEDULING = "topapp_scheduling";
    public static final String KEY_TOPAPP_STOPS = "topapp_stops";
    public static final String KEY_USE_ROOT = "use_root";
    public static final String KEY_SOCKET_PATH = "socket_path";
    public static final String KEY_KEEPALIVE_GUIDE_SHOWN = "keepalive_guide_shown";

    // Keyboard & HUD
    public static final String KEY_USE_HUD_OVERLAY = "use_hud_overlay";
    public static final String KEY_HUD_LAYOUT_PROFILE = "hud_layout_profile_v2";
    public static final String KEY_LANDSCAPE_SPLIT_ARC = VirtualKeyboardView.KEY_LANDSCAPE_SPLIT_ARC;
    public static final String KEY_KEYBOARD_HANDEDNESS = VirtualKeyboardView.KEY_KEYBOARD_HANDEDNESS;
    public static final String KEY_KEYBOARD_THEME = VirtualKeyboardView.KEY_KEYBOARD_THEME;
    public static final String KEY_HAPTIC_FEEDBACK = VirtualKeyboardView.KEY_HAPTIC_FEEDBACK;
    public static final String KEY_SPLIT_ARC_TOP_WINGS = VirtualKeyboardView.KEY_SPLIT_ARC_TOP_WINGS;

    // Touchpad & Mouse
    public static final String KEY_TOUCHPAD_MODE = "touchpad_mode";
    public static final String KEY_MOUSE_SPEED = "mouse_speed";
    public static final String KEY_EVDEV_MOUSE_SPEED = "evdev_mouse_speed";
    public static final float DEFAULT_EVDEV_MOUSE_SPEED = 1.5f;
    public static final String KEY_POINTER_CAPTURE = "pointer_capture";
    public static final String KEY_POINTER_ACCEL = "pointer_acceleration";
    public static final String KEY_SCROLL_SPEED = "scroll_speed";
    public static final String KEY_SCROLL_REVERSE = "scroll_reverse";
    public static final String KEY_SCROLL_THRESHOLD = "touchpad_scroll_threshold";
    public static final String KEY_MOVE_THRESHOLD = "touchpad_move_threshold";
    public static final String KEY_GESTURE_SCALE = "touchpad_gesture_scale";
    public static final String KEY_DISABLE_MULTI_FINGER_GESTURES = "disable_multi_finger_gestures";
    public static final String KEY_PAD_TAP = "pad_tap";
    public static final String KEY_PAD_SCROLL_GUARD_MS = "pad_scroll_guard_ms";

    // Immersive
    public static final String KEY_IMMERSIVE_ENABLED = ImmersiveMode.KEY_ENABLED;
    public static final String KEY_IMMERSIVE_KEYCODE = ImmersiveMode.KEY_KEYCODE;
    public static final String KEY_IMMERSIVE_SCANCODE = ImmersiveMode.KEY_SCANCODE;
    public static final String KEY_IMMERSIVE_HUD_TOUCH = ImmersiveMode.KEY_HUD_TOUCH;

    private final SharedPreferences prefs;

    public AppSettingsStore(Context context) {
        this.prefs = context.getApplicationContext()
                .getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
    }

    public static AppSettingsStore from(Context context) {
        return new AppSettingsStore(context);
    }

    public SharedPreferences raw() {
        return prefs;
    }

    public void registerListener(SharedPreferences.OnSharedPreferenceChangeListener listener) {
        prefs.registerOnSharedPreferenceChangeListener(listener);
    }

    public void unregisterListener(SharedPreferences.OnSharedPreferenceChangeListener listener) {
        prefs.unregisterOnSharedPreferenceChangeListener(listener);
    }

    // ---- Generic helpers ----

    public boolean getBoolean(String key, boolean defValue) {
        return prefs.getBoolean(key, defValue);
    }

    public void putBoolean(String key, boolean value) {
        prefs.edit().putBoolean(key, value).apply();
    }

    public int getInt(String key, int defValue) {
        return prefs.getInt(key, defValue);
    }

    public void putInt(String key, int value) {
        prefs.edit().putInt(key, value).apply();
    }

    public float getFloat(String key, float defValue) {
        return prefs.getFloat(key, defValue);
    }

    public void putFloat(String key, float value) {
        prefs.edit().putFloat(key, value).apply();
    }

    public String getString(String key, String defValue) {
        return prefs.getString(key, defValue);
    }

    public void putString(String key, String value) {
        prefs.edit().putString(key, value).apply();
    }

    // ---- Domain accessors ----

    public int getCustomWidth() {
        return prefs.getInt(KEY_CUSTOM_WIDTH, 0);
    }

    public int getCustomHeight() {
        return prefs.getInt(KEY_CUSTOM_HEIGHT, 0);
    }

    public void setCustomResolution(int width, int height) {
        prefs.edit()
                .putInt(KEY_CUSTOM_WIDTH, Math.max(0, width))
                .putInt(KEY_CUSTOM_HEIGHT, Math.max(0, height))
                .apply();
    }

    public boolean isAutoStretch() {
        return prefs.getBoolean(KEY_AUTO_STRETCH, true);
    }

    public void setAutoStretch(boolean enabled) {
        putBoolean(KEY_AUTO_STRETCH, enabled);
    }

    public int getDisplayScale120() {
        return prefs.getInt(KEY_DISPLAY_SCALE_120, 120);
    }

    public void setDisplayScale120(int scale120) {
        putInt(KEY_DISPLAY_SCALE_120, scale120);
    }

    public boolean isHdrEnabled() {
        return prefs.getBoolean(KEY_HDR_ENABLED, false);
    }

    public boolean isOplusRefreshRateLockEnabled() {
        return prefs.getBoolean(KEY_OPLUS_REFRESH_RATE_LOCK, OplusRefreshRateLease.DEFAULT_ENABLED);
    }

    public String getSecondWindowSocket() {
        return prefs.getString(KEY_SECOND_WINDOW_SOCKET, "");
    }

    public void setSecondWindowSocket(String socketPath) {
        putString(KEY_SECOND_WINDOW_SOCKET, socketPath != null ? socketPath : "");
    }

    public boolean isMicEnabled() {
        return prefs.getBoolean(KEY_MIC_ENABLED, false);
    }

    public boolean isCameraEnabled() {
        return prefs.getBoolean(KEY_CAMERA_ENABLED, false);
    }

    public boolean isAudioKeepalive() {
        return prefs.getBoolean(KEY_AUDIO_KEEPALIVE, false);
    }

    public int getSpeakerLatencyMs() {
        return prefs.getInt(KEY_SPEAKER_LATENCY_MS, 0);
    }

    public int getMicLatencyMs() {
        return prefs.getInt(KEY_MIC_LATENCY_MS, 0);
    }

    public boolean isTopAppScheduling() {
        if (!prefs.contains(KEY_TOPAPP_SCHEDULING) && prefs.contains("topapp")) {
            boolean legacy = prefs.getBoolean("topapp", false);
            prefs.edit().putBoolean(KEY_TOPAPP_SCHEDULING, legacy).remove("topapp").apply();
            return legacy;
        }
        return prefs.getBoolean(KEY_TOPAPP_SCHEDULING, false);
    }

    public String getTopAppStops() {
        String s = prefs.getString(KEY_TOPAPP_STOPS, "");
        return s != null ? s.trim() : "";
    }

    public boolean isUseRoot() {
        return prefs.getBoolean(KEY_USE_ROOT, true);
    }

    public boolean isKeepaliveGuideShown() {
        return prefs.getBoolean(KEY_KEEPALIVE_GUIDE_SHOWN, false);
    }

    public void setKeepaliveGuideShown(boolean shown) {
        putBoolean(KEY_KEEPALIVE_GUIDE_SHOWN, shown);
    }

    public boolean isUseHudOverlay() {
        return prefs.getBoolean(KEY_USE_HUD_OVERLAY, true);
    }

    public boolean isTouchpadMode() {
        return prefs.getBoolean(KEY_TOUCHPAD_MODE, false);
    }

    public boolean isImmersiveHudTouch() {
        return prefs.getBoolean(KEY_IMMERSIVE_HUD_TOUCH, ImmersiveMode.DEFAULT_HUD_TOUCH);
    }
}
