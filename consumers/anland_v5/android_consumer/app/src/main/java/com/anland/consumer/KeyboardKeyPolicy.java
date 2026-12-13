package com.anland.consumer;

import android.content.SharedPreferences;

import java.util.ArrayList;
import java.util.Collection;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;

/**
 * Per-key policy for top-row media, brightness, and vendor function keys when
 * physical keyboards are exclusively grabbed.
 */
final class KeyboardKeyPolicy {
    static final String MODE_ANDROID = "android";
    static final String MODE_DESKTOP = "desktop";
    static final String MODE_BIND_PREFIX = "bind:";

    private static final String PREF_KEY_PREFIX = "kbd_key_policy_";
    private static final String PREF_CUSTOM_CODES = "kbd_custom_policy_codes";

    static final class KeySpec {
        final int evdevCode;
        final int labelRes;
        final String defaultMode;

        KeySpec(int evdevCode, int labelRes, String defaultMode) {
            this.evdevCode = evdevCode;
            this.labelRes = labelRes;
            this.defaultMode = defaultMode;
        }
    }

    static final class TargetSpec {
        final int evdevCode;
        final String label;

        TargetSpec(int evdevCode, String label) {
            this.evdevCode = evdevCode;
            this.label = label;
        }
    }

    static final KeySpec[] KNOWN_KEYS = {
        new KeySpec(224, R.string.kbd_key_brightness_down, MODE_ANDROID),
        new KeySpec(225, R.string.kbd_key_brightness_up, MODE_ANDROID),
        new KeySpec(597, R.string.kbd_key_brightness_menu, MODE_ANDROID),
        new KeySpec(113, R.string.kbd_key_mute, MODE_ANDROID),
        new KeySpec(114, R.string.kbd_key_volume_down, MODE_ANDROID),
        new KeySpec(115, R.string.kbd_key_volume_up, MODE_ANDROID),
        new KeySpec(164, R.string.kbd_key_play_pause, MODE_ANDROID),
        new KeySpec(165, R.string.kbd_key_prev_song, MODE_ANDROID),
        new KeySpec(163, R.string.kbd_key_next_song, MODE_ANDROID),
        new KeySpec(166, R.string.kbd_key_stop_cd, MODE_ANDROID),
        new KeySpec(580, R.string.kbd_key_app_select, MODE_ANDROID),
        new KeySpec(152, R.string.kbd_key_screen_lock, MODE_ANDROID),
        new KeySpec(142, R.string.kbd_key_sleep, MODE_ANDROID),
        new KeySpec(248, R.string.kbd_key_mic_mute, MODE_DESKTOP),
        new KeySpec(530, R.string.kbd_key_touchpad_toggle, MODE_DESKTOP),
        new KeySpec(99,  R.string.kbd_key_print_screen, MODE_DESKTOP),
        new KeySpec(217, R.string.kbd_key_search, MODE_DESKTOP),
        new KeySpec(172, R.string.kbd_key_homepage, MODE_DESKTOP),
        new KeySpec(158, R.string.kbd_key_back, MODE_DESKTOP),
        new KeySpec(140, R.string.kbd_key_calc, MODE_DESKTOP),
    };

    static final TargetSpec[] BIND_TARGETS = {
        new TargetSpec(99,  "Print (Screenshot)"),
        new TargetSpec(59,  "F1"),
        new TargetSpec(60,  "F2"),
        new TargetSpec(61,  "F3"),
        new TargetSpec(62,  "F4"),
        new TargetSpec(63,  "F5"),
        new TargetSpec(64,  "F6"),
        new TargetSpec(65,  "F7"),
        new TargetSpec(66,  "F8"),
        new TargetSpec(67,  "F9"),
        new TargetSpec(68,  "F10"),
        new TargetSpec(87,  "F11"),
        new TargetSpec(88,  "F12"),
        new TargetSpec(191, "XF86TouchpadToggle"),
        new TargetSpec(190, "XF86AudioMicMute"),
        new TargetSpec(113, "XF86AudioMute"),
        new TargetSpec(114, "XF86AudioLowerVolume"),
        new TargetSpec(115, "XF86AudioRaiseVolume"),
        new TargetSpec(164, "XF86AudioPlay"),
        new TargetSpec(165, "XF86AudioPrev"),
        new TargetSpec(163, "XF86AudioNext"),
        new TargetSpec(1,   "Escape"),
        new TargetSpec(125, "Super_L (Meta)"),
        new TargetSpec(111, "Delete"),
        new TargetSpec(102, "Home"),
        new TargetSpec(107, "End"),
    };

    private KeyboardKeyPolicy() {
    }

    static String defaultPolicyFor(int evdevCode) {
        for (KeySpec spec : KNOWN_KEYS) {
            if (spec.evdevCode == evdevCode)
                return spec.defaultMode;
        }
        return MODE_DESKTOP;
    }

    static String getPolicy(SharedPreferences prefs, int evdevCode) {
        if (prefs == null)
            return defaultPolicyFor(evdevCode);
        String val = prefs.getString(PREF_KEY_PREFIX + evdevCode, null);
        if (val == null || val.isEmpty())
            return defaultPolicyFor(evdevCode);
        if (MODE_ANDROID.equals(val) || MODE_DESKTOP.equals(val))
            return val;
        if (parseBindTarget(val) > 0)
            return val;
        return defaultPolicyFor(evdevCode);
    }

    static void setPolicy(SharedPreferences prefs, int evdevCode, String policy) {
        if (prefs == null || evdevCode <= 0)
            return;
        prefs.edit().putString(PREF_KEY_PREFIX + evdevCode, policy).apply();
    }

    static int parseBindTarget(String policy) {
        if (policy == null || !policy.startsWith(MODE_BIND_PREFIX))
            return -1;
        try {
            int code = Integer.parseInt(policy.substring(MODE_BIND_PREFIX.length()).trim());
            return code > 0 ? code : -1;
        } catch (NumberFormatException e) {
            return -1;
        }
    }

    static List<Integer> customCodes(SharedPreferences prefs) {
        List<Integer> result = new ArrayList<>();
        if (prefs == null)
            return result;
        String raw = prefs.getString(PREF_CUSTOM_CODES, "");
        if (raw == null || raw.isEmpty())
            return result;
        Set<Integer> seen = new LinkedHashSet<>();
        for (KeySpec spec : KNOWN_KEYS)
            seen.add(spec.evdevCode);
        for (String part : raw.split(",")) {
            try {
                int code = Integer.parseInt(part.trim());
                if (code > 0 && seen.add(code))
                    result.add(code);
            } catch (NumberFormatException ignored) {
            }
        }
        return result;
    }

    static void addCustomCode(SharedPreferences prefs, int evdevCode) {
        if (prefs == null || evdevCode <= 0)
            return;
        for (KeySpec spec : KNOWN_KEYS) {
            if (spec.evdevCode == evdevCode)
                return;
        }
        List<Integer> existing = customCodes(prefs);
        if (existing.contains(evdevCode))
            return;
        existing.add(evdevCode);
        StringBuilder sb = new StringBuilder();
        for (int code : existing) {
            if (sb.length() > 0)
                sb.append(',');
            sb.append(code);
        }
        prefs.edit().putString(PREF_CUSTOM_CODES, sb.toString()).apply();
    }

    static void removeCustomCode(SharedPreferences prefs, int evdevCode) {
        if (prefs == null || evdevCode <= 0)
            return;
        List<Integer> existing = customCodes(prefs);
        if (!existing.remove(Integer.valueOf(evdevCode)))
            return;
        StringBuilder sb = new StringBuilder();
        for (int code : existing) {
            if (sb.length() > 0)
                sb.append(',');
            sb.append(code);
        }
        prefs.edit()
                .putString(PREF_CUSTOM_CODES, sb.toString())
                .remove(PREF_KEY_PREFIX + evdevCode)
                .apply();
    }

    static Set<Integer> androidPassthroughCodes(SharedPreferences prefs) {
        Set<Integer> codes = new TreeSet<>();
        for (KeySpec spec : KNOWN_KEYS) {
            if (MODE_ANDROID.equals(getPolicy(prefs, spec.evdevCode)))
                codes.add(spec.evdevCode);
        }
        for (int code : customCodes(prefs)) {
            if (MODE_ANDROID.equals(getPolicy(prefs, code)))
                codes.add(code);
        }
        return codes;
    }

    static Map<Integer, Integer> desktopBindings(SharedPreferences prefs) {
        Map<Integer, Integer> bindings = new LinkedHashMap<>();
        for (KeySpec spec : KNOWN_KEYS) {
            int target = parseBindTarget(getPolicy(prefs, spec.evdevCode));
            if (target > 0)
                bindings.put(spec.evdevCode, target);
        }
        for (int code : customCodes(prefs)) {
            int target = parseBindTarget(getPolicy(prefs, code));
            if (target > 0)
                bindings.put(code, target);
        }
        return bindings;
    }

    static String serializeAndroidKeysArg(Collection<Integer> codes) {
        if (codes == null || codes.isEmpty())
            return "";
        TreeSet<Integer> sorted = new TreeSet<>();
        for (Integer code : codes) {
            if (code != null && code > 0)
                sorted.add(code);
        }
        if (sorted.isEmpty())
            return "";
        StringBuilder sb = new StringBuilder("android_keys=");
        for (int code : sorted) {
            if (sb.length() > "android_keys=".length())
                sb.append(',');
            sb.append(code);
        }
        return sb.toString();
    }
}
