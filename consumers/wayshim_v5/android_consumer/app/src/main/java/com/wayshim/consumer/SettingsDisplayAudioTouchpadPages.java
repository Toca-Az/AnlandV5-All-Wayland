package com.wayshim.consumer;

import android.app.Activity;
import android.graphics.Rect;
import android.graphics.Typeface;
import android.text.Editable;
import android.text.InputType;
import android.text.TextWatcher;
import android.view.Gravity;
import android.view.LayoutInflater;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.AdapterView;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.SeekBar;
import android.widget.TextView;

/**
 * Page builders for Display (01), Audio & Camera (02), and Touchpad & Mouse (04)
 * extracted from {@link SettingsActivity}.
 */
final class SettingsDisplayAudioTouchpadPages {
    private static final int[] LATENCY_MS = {0, 16, 32, 48};
    private static final int[] DPI_SCALE_120_VALUES = {120, 150, 180, 210, 240, 300, 360};

    private SettingsDisplayAudioTouchpadPages() {}

    static void buildDisplayPage(Activity act, AppSettingsStore store, LinearLayout root) {
        EditorialUi.addSectionHeader(root, R.string.cat_display_title, "SECTION 01", true);

        final EditText widthInput = createCompactNumberInput(
                act, R.string.width_hint, String.valueOf(store.getCustomWidth()));
        widthInput.addTextChangedListener(new TextWatcher() {
            public void beforeTextChanged(CharSequence s, int a, int b, int c) {}
            public void onTextChanged(CharSequence s, int a, int b, int c) {}
            public void afterTextChanged(Editable s) {
                try {
                    store.putInt(AppSettingsStore.KEY_CUSTOM_WIDTH,
                            Integer.parseInt(s.toString().trim()));
                } catch (NumberFormatException ignored) {}
            }
        });

        final EditText heightInput = createCompactNumberInput(
                act, R.string.height_hint, String.valueOf(store.getCustomHeight()));
        heightInput.addTextChangedListener(new TextWatcher() {
            public void beforeTextChanged(CharSequence s, int a, int b, int c) {}
            public void onTextChanged(CharSequence s, int a, int b, int c) {}
            public void afterTextChanged(Editable s) {
                try {
                    store.putInt(AppSettingsStore.KEY_CUSTOM_HEIGHT,
                            Integer.parseInt(s.toString().trim()));
                } catch (NumberFormatException ignored) {}
            }
        });

        EditorialUi.addSpinnerRow(root, R.string.cat_display_title, R.string.resolution_hint,
                act.getResources().getStringArray(R.array.res_preset_labels), 0,
                new AdapterView.OnItemSelectedListener() {
                    @Override
                    public void onItemSelected(AdapterView<?> parent, View v, int pos, long id) {
                        int[] wh = resolvePreset(act, pos);
                        if (wh == null) return;
                        widthInput.setText(String.valueOf(wh[0]));
                        heightInput.setText(String.valueOf(wh[1]));
                    }
                    @Override public void onNothingSelected(AdapterView<?> parent) {}
                });

        LinearLayout whPair = new LinearLayout(act);
        whPair.setOrientation(LinearLayout.HORIZONTAL);
        whPair.setGravity(Gravity.CENTER_VERTICAL);
        whPair.addView(widthInput, new LinearLayout.LayoutParams(
                EditorialUi.dp(act, 74), ViewGroup.LayoutParams.WRAP_CONTENT));
        TextView times = new TextView(act);
        times.setText(" × ");
        times.setTypeface(Typeface.MONOSPACE);
        times.setTextColor(act.getColor(R.color.smoke));
        whPair.addView(times);
        whPair.addView(heightInput, new LinearLayout.LayoutParams(
                EditorialUi.dp(act, 74), ViewGroup.LayoutParams.WRAP_CONTENT));
        EditorialUi.addRow(root, act.getString(R.string.width_hint) + " × " + act.getString(R.string.height_hint),
                null, whPair);

        EditorialUi.addPrefSwitchRow(root, store, R.string.auto_stretch_switch, R.string.auto_stretch_hint,
                AppSettingsStore.KEY_AUTO_STRETCH, true);

        int curScale120 = store.getDisplayScale120();
        int scaleIdx = 0;
        for (int i = 0; i < DPI_SCALE_120_VALUES.length; i++) {
            if (DPI_SCALE_120_VALUES[i] == curScale120) {
                scaleIdx = i;
                break;
            }
        }
        EditorialUi.addSpinnerRow(root, R.string.dpi_scale_label, R.string.dpi_scale_hint,
                act.getResources().getStringArray(R.array.dpi_scale_labels), scaleIdx,
                new AdapterView.OnItemSelectedListener() {
                    @Override
                    public void onItemSelected(AdapterView<?> parent, View v, int pos, long id) {
                        if (pos >= 0 && pos < DPI_SCALE_120_VALUES.length) {
                            store.setDisplayScale120(DPI_SCALE_120_VALUES[pos]);
                        }
                    }
                    @Override public void onNothingSelected(AdapterView<?> parent) {}
                });

        EditorialUi.addSectionEndRule(root);
    }

    static void buildAudioCameraPage(Activity act, AppSettingsStore store, LinearLayout root) {
        EditorialUi.addSectionHeader(root, R.string.cat_audio_camera_title, "SECTION 01", true);

        EditorialUi.addPrefSwitchRow(root, store, R.string.mic_switch, R.string.mic_hint,
                AppSettingsStore.KEY_MIC_ENABLED, false);
        EditorialUi.addPrefSwitchRow(root, store, R.string.camera_switch, R.string.camera_hint,
                AppSettingsStore.KEY_CAMERA_ENABLED, false);
        EditorialUi.addPrefSwitchRow(root, store, R.string.audio_keepalive_switch, R.string.audio_keepalive_hint,
                AppSettingsStore.KEY_AUDIO_KEEPALIVE, false);

        LinearLayout latAcc = EditorialUi.addAccordion(
                root, R.string.audio_latency_title, R.string.latency_hint, false);
        addLatencyRow(act, store, latAcc, R.string.latency_speaker_label, AppSettingsStore.KEY_SPEAKER_LATENCY_MS);
        addLatencyRow(act, store, latAcc, R.string.latency_mic_label, AppSettingsStore.KEY_MIC_LATENCY_MS);

        EditorialUi.addSectionEndRule(root);
    }

    static void buildTouchpadPage(Activity act, LayoutInflater inflater, AppSettingsStore store, LinearLayout root) {
        EditorialUi.addSectionHeader(root, R.string.touchpad_section_basic, "SECTION 01", true);

        EditorialUi.addPrefSwitchRow(root, store, R.string.touchpad_mode_switch, R.string.touchpad_hint,
                AppSettingsStore.KEY_TOUCHPAD_MODE, false);

        EditorialUi.addPrefSwitchRow(root, store, R.string.pointer_capture_switch, R.string.pointer_capture_hint,
                AppSettingsStore.KEY_POINTER_CAPTURE, false);

        EditorialUi.addFloatSliderRow(root, store, R.string.mouse_sensitivity_label, R.string.mouse_accel_value,
                null, AppSettingsStore.KEY_MOUSE_SPEED, 0.5f, 10.0f, 0.05f, 1.0f);

        EditorialUi.addFloatSliderRow(root, store, R.string.mouse_pointer_speed_title, R.string.mouse_accel_value,
                null, AppSettingsStore.KEY_EVDEV_MOUSE_SPEED, 0.5f, 10.0f, 0.05f, AppSettingsStore.DEFAULT_EVDEV_MOUSE_SPEED);

        EditorialUi.addPrefSwitchRow(root, store, R.string.pointer_accel_switch, R.string.pointer_accel_hint,
                AppSettingsStore.KEY_POINTER_ACCEL, false);
        EditorialUi.addSectionEndRule(root);

        EditorialUi.addSectionHeader(root, R.string.touchpad_section_scroll, "SECTION 02", false);

        EditorialUi.addPrefSwitchRow(root, store, R.string.pad_tap, R.string.pad_tip,
                AppSettingsStore.KEY_PAD_TAP, true);

        EditorialUi.addPrefSwitchRow(root, store, R.string.scroll_reverse_switch, R.string.scroll_reverse_hint,
                AppSettingsStore.KEY_SCROLL_REVERSE, false);

        EditorialUi.addFloatSliderRow(root, store, R.string.scroll_speed_label, R.string.scroll_speed_value,
                null, AppSettingsStore.KEY_SCROLL_SPEED, 0.05f, 3.0f, 0.05f, 0.5f);

        EditorialUi.addPrefSwitchRow(root, store, R.string.disable_multi_finger_switch, R.string.disable_multi_finger_hint,
                AppSettingsStore.KEY_DISABLE_MULTI_FINGER_GESTURES, false);

        LinearLayout advancedBox = EditorialUi.addAccordion(root, R.string.touchpad_section_advanced, null, false);

        View guardRow = inflater.inflate(R.layout.item_editorial_seekbar, advancedBox, false);
        TextView guardLabel = guardRow.findViewById(R.id.txt_seek_label);
        TextView guardValue = guardRow.findViewById(R.id.txt_seek_value);
        int guard = Math.max(0, Math.min(1000, store.getInt(AppSettingsStore.KEY_PAD_SCROLL_GUARD_MS, 0)));
        guardLabel.setText(act.getString(R.string.pad_guard, guard));
        guardValue.setText(guard + "ms");
        SeekBar guardSeek = guardRow.findViewById(R.id.sb_editorial);
        guardSeek.setMax(20);
        guardSeek.setProgress(Math.round(guard / 50f));
        guardSeek.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar bar, int progress, boolean fromUser) {
                int ms = progress * 50;
                guardLabel.setText(act.getString(R.string.pad_guard, ms));
                guardValue.setText(ms + "ms");
                if (fromUser) store.putInt(AppSettingsStore.KEY_PAD_SCROLL_GUARD_MS, ms);
            }
            @Override public void onStartTrackingTouch(SeekBar bar) {}
            @Override public void onStopTrackingTouch(SeekBar bar) {}
        });
        advancedBox.addView(guardRow);

        EditorialUi.addFloatSliderRow(advancedBox, store, R.string.scroll_threshold_label,
                R.string.threshold_factor_value, R.string.scroll_threshold_hint,
                AppSettingsStore.KEY_SCROLL_THRESHOLD, 0.05f, 3.0f, 0.05f, 0.5f);
        EditorialUi.addFloatSliderRow(advancedBox, store, R.string.move_threshold_label,
                R.string.threshold_factor_value, R.string.move_threshold_hint,
                AppSettingsStore.KEY_MOVE_THRESHOLD, 0.1f, 8.0f, 0.05f, 2.35f);
        EditorialUi.addFloatSliderRow(advancedBox, store, R.string.gesture_scale_label, R.string.gesture_scale_value,
                R.string.gesture_scale_hint,
                AppSettingsStore.KEY_GESTURE_SCALE, 100f, 3000f, 20f, 800f);

        EditorialUi.addSectionEndRule(root);
    }

    private static void addLatencyRow(Activity act, AppSettingsStore store, LinearLayout root, int labelRes, String key) {
        int cur = store.getInt(key, 0);
        int idx = 0;
        for (int i = 0; i < LATENCY_MS.length; i++) {
            if (LATENCY_MS[i] == cur) { idx = i; break; }
        }
        if (idx == 0 && cur > 0) {
            idx = cur <= 24 ? 1 : (cur <= 40 ? 2 : 3);
        }
        EditorialUi.addSpinnerRow(root, labelRes, null,
                act.getResources().getStringArray(R.array.latency_labels), idx,
                new AdapterView.OnItemSelectedListener() {
                    @Override public void onItemSelected(AdapterView<?> p, View v, int pos, long id) {
                        store.putInt(key, LATENCY_MS[pos]);
                    }
                    @Override public void onNothingSelected(AdapterView<?> p) {}
                });
    }

    private static EditText createCompactNumberInput(Activity act, int hintRes, String initialText) {
        EditText et = new EditText(act);
        et.setSingleLine(true);
        et.setInputType(InputType.TYPE_CLASS_NUMBER);
        et.setHint(hintRes);
        et.setText(initialText);
        et.setTextColor(act.getColor(R.color.ink));
        et.setTextSize(13);
        et.setTypeface(Typeface.MONOSPACE);
        et.setFontFeatureSettings("tnum");
        et.setGravity(Gravity.CENTER);
        et.setBackgroundResource(R.drawable.bg_editorial_input);
        et.setPadding(EditorialUi.dp(act, 8), EditorialUi.dp(act, 6),
                EditorialUi.dp(act, 8), EditorialUi.dp(act, 6));
        return et;
    }

    private static int[] resolvePreset(Activity act, int pos) {
        switch (pos) {
            case 1: return new int[]{0, 0};
            case 2: return new int[]{3840, 2160};
            case 3: return new int[]{2560, 1440};
            case 4: return new int[]{1920, 1080};
            case 5: return new int[]{1280, 720};
            case 6: return new int[]{854, 480};
            case 7: return scaleScreen(act, 1.0f);
            case 8: return scaleScreen(act, 0.8f);
            case 9: return scaleScreen(act, 0.75f);
            case 10: return scaleScreen(act, 0.5f);
            case 11: return scaleScreen(act, 0.25f);
            case 12: return new int[]{2560, 1600};
            case 13: return new int[]{1920, 1200};
            default: return null;
        }
    }

    private static int[] scaleScreen(Activity act, float f) {
        WindowManager wm = (WindowManager) act.getSystemService(Activity.WINDOW_SERVICE);
        Rect b = wm.getMaximumWindowMetrics().getBounds();
        int longSide = Math.max(b.width(), b.height());
        int shortSide = Math.min(b.width(), b.height());
        int w = Math.round(longSide * f) & ~1;
        int h = Math.round(shortSide * f) & ~1;
        return new int[]{w, h};
    }
}
