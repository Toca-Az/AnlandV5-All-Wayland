package com.anland.consumer;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.ServiceConnection;
import android.content.SharedPreferences;
import android.graphics.Insets;
import android.graphics.Rect;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Bundle;
import android.os.CountDownTimer;
import android.os.IBinder;
import android.os.PowerManager;
import android.provider.Settings;
import android.text.Editable;
import android.text.InputType;
import android.text.TextWatcher;
import android.util.Log;
import android.view.ContextThemeWrapper;
import android.view.Gravity;
import android.view.KeyEvent;
import android.view.LayoutInflater;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.widget.AdapterView;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.SeekBar;
import android.widget.Spinner;
import android.widget.Switch;
import android.widget.TextView;
import android.widget.Toast;

import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * Settings host styled with the Economist Editorial layout system:
 * indentation-driven hierarchy, rule weight differentiation (4dp / 2dp / 1dp),
 * borderless text actions and compact discrete buttons, zero corner radius,
 * zero elevation. All preference I/O goes through {@link AppSettingsStore}.
 */
public class SettingsActivity extends Activity {
    private static final String TAG = "AnlandSettings";

    public static final String KEY_DISPLAY_SCALE_120 = AppSettingsStore.KEY_DISPLAY_SCALE_120;
    private static final int[] DPI_SCALE_120_VALUES = {120, 150, 180, 210, 240, 300, 360};
    private static final int UNBOUND = -1;
    private static final int[] LATENCY_MS = {0, 16, 32, 48};

    private enum Page {
        HOME, DISPLAY, AUDIO_CAMERA, KEYBOARD, TOUCHPAD,
        IMMERSIVE, SESSION_PERF, GENERAL
    }

    private Page currentPage = Page.HOME;
    private AppSettingsStore store;
    private LayoutInflater inflater;

    private LinearLayout settingsRoot;
    private LinearLayout settingsContent;
    private TextView txtKicker;
    private TextView txtPageTitle;
    private TextView btnBack;
    private TextView btnLanguage;
    private TextView txtVersion;

    private KeyBinding listeningBinding;
    private boolean fnKeyHeld;
    private Runnable stopCustomKeyCapture;
    private java.util.function.IntConsumer customKeyConsumer;

    private static final int REQ_EXPORT_HUD_LAYOUT = 2002;
    private static final int REQ_IMPORT_HUD_LAYOUT = 2003;
    private String pendingHudExport;

    private DisplaySessionService mSessionService;
    private boolean mSessionBound = false;
    private LinearLayout mSessionSectionRoot;
    private final ServiceConnection mSessionConnection = new ServiceConnection() {
        @Override
        public void onServiceConnected(ComponentName name, IBinder service) {
            mSessionService = ((DisplaySessionService.LocalBinder) service).getService();
            mSessionService.setSessionStateListener(SettingsActivity.this::refreshSessionPageIfVisible);
            mSessionService.syncConfiguredSessions();
            refreshSessionPageIfVisible();
        }

        @Override
        public void onServiceDisconnected(ComponentName name) {
            if (mSessionService != null) {
                mSessionService.setSessionStateListener(null);
            }
            mSessionService = null;
        }
    };

    @Override
    protected void attachBaseContext(Context newBase) {
        super.attachBaseContext(LocaleHelper.wrap(newBase));
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        store = AppSettingsStore.from(this);
        inflater = LayoutInflater.from(this);
        if (savedInstanceState != null) {
            pendingHudExport = savedInstanceState.getString("pending_hud_export");
        }

        setContentView(R.layout.activity_settings);
        settingsRoot = findViewById(R.id.settings_root);
        settingsContent = findViewById(R.id.settings_content);
        txtKicker = findViewById(R.id.txt_kicker);
        txtPageTitle = findViewById(R.id.txt_page_title);
        btnBack = findViewById(R.id.btn_back);
        btnLanguage = findViewById(R.id.btn_language);
        txtVersion = findViewById(R.id.txt_version);

        // Constrain reading column width on wide tablets (like code.html max-width: 780px)
        int screenW = getResources().getDisplayMetrics().widthPixels;
        int maxW = dp(780);
        ViewGroup.LayoutParams rootLp = settingsRoot.getLayoutParams();
        if (rootLp != null) {
            rootLp.width = Math.min(screenW, maxW);
            settingsRoot.setLayoutParams(rootLp);
        }

        btnBack.setOnClickListener(v -> showHome());
        btnLanguage.setOnClickListener(v -> showLanguagePickerDialog());

        getWindow().setDecorFitsSystemWindows(false);
        final int padH = dp(24);
        final int padTop = dp(20);
        final int padBottom = dp(40);
        settingsRoot.setOnApplyWindowInsetsListener((v, insets) -> {
            Insets in = insets.getInsets(
                    WindowInsets.Type.systemBars() | WindowInsets.Type.ime());
            v.setPadding(padH + in.left, padTop + in.top,
                    padH + in.right, padBottom + in.bottom);
            return insets;
        });

        showHome();
    }

    @Override
    protected void onStart() {
        super.onStart();
        Intent intent = new Intent(this, DisplaySessionService.class);
        startForegroundService(intent);
        mSessionBound = bindService(intent, mSessionConnection, Context.BIND_AUTO_CREATE);
    }

    @Override
    protected void onStop() {
        if (mSessionService != null) {
            mSessionService.setSessionStateListener(null);
        }
        if (mSessionBound) {
            unbindService(mSessionConnection);
            mSessionBound = false;
        }
        mSessionService = null;
        super.onStop();
    }

    private void refreshSessionPageIfVisible() {
        if (currentPage == Page.SESSION_PERF && mSessionSectionRoot != null) {
            mSessionSectionRoot.removeAllViews();
            addSessionPerformanceSection(mSessionSectionRoot);
        }
    }

    @Override
    protected void onSaveInstanceState(Bundle outState) {
        super.onSaveInstanceState(outState);
        outState.putString("pending_hud_export", pendingHudExport);
    }

    // ============================================================
    // Navigation
    // ============================================================

    private void preparePage(Page page, String kicker, int titleRes) {
        stopListening();
        mSessionSectionRoot = null;
        currentPage = page;
        settingsContent.removeAllViews();
        txtKicker.setText(kicker);
        txtPageTitle.setText(titleRes);

        boolean isHome = (page == Page.HOME);
        btnBack.setVisibility(isHome ? View.GONE : View.VISIBLE);
        btnLanguage.setVisibility(isHome ? View.VISIBLE : View.GONE);
        txtVersion.setVisibility(isHome ? View.VISIBLE : View.GONE);
    }

    private void showHome() {
        preparePage(Page.HOME, "ANLAND // EDITION", R.string.settings_title);

        String[] langOptions = getResources().getStringArray(R.array.language_options);
        int curLangIdx = LocaleHelper.indexOf(LocaleHelper.getSavedLanguage(this));
        btnLanguage.setText(langOptions[curLangIdx] + " ▾");

        addCategoryRow("01", R.string.cat_display_title, R.string.cat_display_subtitle, this::showDisplayPage);
        addCategoryRow("02", R.string.cat_audio_camera_title, R.string.cat_audio_camera_subtitle, this::showAudioCameraPage);
        addCategoryRow("03", R.string.cat_keyboard_title, R.string.cat_keyboard_subtitle, this::showKeyboardPage);
        addCategoryRow("04", R.string.cat_touchpad_title, R.string.cat_touchpad_subtitle, this::showTouchpadPage);
        addCategoryRow("05", R.string.cat_immersive_title, R.string.cat_immersive_subtitle, this::showImmersivePage);
        addCategoryRow("06", R.string.cat_session_perf_title, R.string.cat_session_perf_subtitle, this::showSessionPerfPage);
        addCategoryRow("07", R.string.cat_general_title, R.string.cat_general_subtitle, this::showGeneralPage);

        txtVersion.setText(BuildConfig.VERSION_NAME + " (" + BuildConfig.VERSION_CODE + ")");
    }

    private void addCategoryRow(String chapterNum, int titleRes, int subtitleRes, Runnable onClick) {
        View row = inflater.inflate(R.layout.item_editorial_category, settingsContent, false);
        ((TextView) row.findViewById(R.id.txt_chapter_num)).setText(chapterNum);
        ((TextView) row.findViewById(R.id.txt_cat_title)).setText(titleRes);
        ((TextView) row.findViewById(R.id.txt_cat_subtitle)).setText(subtitleRes);
        row.setOnClickListener(v -> onClick.run());
        settingsContent.addView(row);
    }

    private void showDisplayPage() {
        preparePage(Page.DISPLAY, "01 // DISPLAY", R.string.cat_display_title);
        addResolutionSection(settingsContent);
    }

    private void showAudioCameraPage() {
        preparePage(Page.AUDIO_CAMERA, "02 // AUDIO & CAMERA", R.string.cat_audio_camera_title);
        addAudioCameraSection(settingsContent);
    }

    private void showKeyboardPage() {
        preparePage(Page.KEYBOARD, "03 // KEYBOARD & HUD", R.string.cat_keyboard_title);
        buildVirtualKeyboardSection(settingsContent);
        buildLocalShortcutsAndPolicySection(settingsContent);
    }

    private void showTouchpadPage() {
        preparePage(Page.TOUCHPAD, "04 // TOUCHPAD & MOUSE", R.string.cat_touchpad_title);
        buildTouchpadSection(settingsContent);
    }

    private void showImmersivePage() {
        preparePage(Page.IMMERSIVE, "05 // IMMERSIVE", R.string.cat_immersive_title);

        addSectionHeader(settingsContent, R.string.section_immersive_inputs_source, "SECTION 01", true);

        ImmersiveInputSource source = ImmersiveInputSource.read(store.raw());
        final ImmersiveInputSource[] sources = {
                ImmersiveInputSource.KEYBOARD_AND_POINTER,
                ImmersiveInputSource.DIRECT_EVENT_NODES,
        };
        int selectedIndex = (source == ImmersiveInputSource.KEYBOARD_AND_POINTER) ? 0 : 1;

        String[] allSourceLabels = getResources().getStringArray(R.array.immersive_source_options);
        String[] sourceLabels = new String[sources.length];
        for (int i = 0; i < sources.length; i++) {
            int idx = sources[i].menuIndex();
            sourceLabels[i] = (idx >= 0 && idx < allSourceLabels.length)
                    ? allSourceLabels[idx]
                    : sources[i].name();
        }

        addSpinnerRow(settingsContent, R.string.section_immersive_inputs_source,
                sourceHintFor(source), sourceLabels, selectedIndex,
                new AdapterView.OnItemSelectedListener() {
                    @Override
                    public void onItemSelected(AdapterView<?> parent, View view, int position, long id) {
                        if (position < 0 || position >= sources.length) return;
                        ImmersiveInputSource picked = sources[position];
                        if (picked == ImmersiveInputSource.read(store.raw())) return;
                        store.putString(ImmersiveInputSource.KEY_PREFERENCE, picked.preferenceValue);
                        showImmersivePage();
                    }
                    @Override public void onNothingSelected(AdapterView<?> parent) {}
                });

        if (source.isLightweightDirect()) {
            addPrefSwitchRow(settingsContent, R.string.immersive_auto_enter,
                    R.string.immersive_keyboard_pointer_auto_hint,
                    ImmersiveInputController.KEY_AUTO_ENTER, true);
        } else {
            addPrefSwitchRow(settingsContent, R.string.immersive_switch, R.string.immersive_hint,
                    AppSettingsStore.KEY_IMMERSIVE_ENABLED, false);
        }

        new KeyBinding(settingsContent, AppSettingsStore.KEY_IMMERSIVE_KEYCODE,
                AppSettingsStore.KEY_IMMERSIVE_SCANCODE, R.string.bind_immersive_key_button);

        if (!source.isLightweightDirect()) {
            addPrefSwitchRow(settingsContent, R.string.immersive_hud_touch_switch,
                    R.string.immersive_hud_touch_hint,
                    AppSettingsStore.KEY_IMMERSIVE_HUD_TOUCH, ImmersiveMode.DEFAULT_HUD_TOUCH);
        }
        addSectionEndRule(settingsContent);

        addSectionHeader(settingsContent, R.string.section_immersive_compat, "SECTION 02", false);
        addPrefSwitchRow(settingsContent, R.string.immersive_oplus_refresh_rate_switch,
                R.string.immersive_oplus_refresh_rate_hint,
                AppSettingsStore.KEY_OPLUS_REFRESH_RATE_LOCK, OplusRefreshRateLease.DEFAULT_ENABLED);
        addSectionEndRule(settingsContent);
    }

    private void showSessionPerfPage() {
        preparePage(Page.SESSION_PERF, "06 // SESSION & PERF", R.string.cat_session_perf_title);
        addSessionPerformanceSection(settingsContent);
    }

    private void showGeneralPage() {
        preparePage(Page.GENERAL, "07 // GENERAL", R.string.cat_general_title);
        buildLanguageSection(settingsContent);
        buildKeepaliveSection(settingsContent);
    }

    private int sourceHintFor(ImmersiveInputSource source) {
        if (source == ImmersiveInputSource.KEYBOARD_AND_POINTER) {
            return R.string.immersive_inputs_keyboard_pointer_hint;
        }
        return R.string.immersive_inputs_direct_blurb;
    }

    @Override
    public void onBackPressed() {
        if (listeningBinding != null) return;
        if (currentPage != Page.HOME) {
            showHome();
        } else {
            super.onBackPressed();
        }
    }

    // ============================================================
    // Editorial Component Builders (2-Column Grid & Indentation)
    // ============================================================

    private void addSectionHeader(LinearLayout root, int titleRes, String indexLabel, boolean primary) {
        View v = inflater.inflate(R.layout.item_editorial_section, root, false);
        View rule = v.findViewById(R.id.section_top_rule);
        rule.setBackgroundColor(getColor(primary ? R.color.violet : R.color.rule_strong));
        ((TextView) v.findViewById(R.id.txt_section_title)).setText(titleRes);
        ((TextView) v.findViewById(R.id.txt_section_index)).setText(indexLabel);
        root.addView(v);
    }

    private void addSectionEndRule(LinearLayout root) {
        View rule = new View(this);
        rule.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(1))));
        rule.setBackgroundColor(getColor(R.color.rule));
        root.addView(rule);
    }

    private View addRow(LinearLayout root, CharSequence title, CharSequence desc, View control) {
        View row = inflater.inflate(R.layout.item_editorial_row, root, false);
        ((TextView) row.findViewById(R.id.txt_row_title)).setText(title);
        TextView descTv = row.findViewById(R.id.txt_row_desc);
        if (desc != null && desc.length() > 0) {
            descTv.setText(desc);
            descTv.setVisibility(View.VISIBLE);
        }
        FrameLayout slot = row.findViewById(R.id.row_control_slot);
        if (control != null) {
            slot.addView(control);
        } else {
            slot.setVisibility(View.GONE);
        }
        root.addView(row);
        return row;
    }

    private void addPrefSwitchRow(LinearLayout root, int labelRes, Integer hintRes,
                                  final String key, boolean defValue) {
        Switch sw = new Switch(
                new ContextThemeWrapper(this, R.style.EditorialSwitch),
                null, 0, R.style.EditorialSwitch);
        sw.setChecked(store.getBoolean(key, defValue));
        sw.setOnCheckedChangeListener((v, checked) -> store.putBoolean(key, checked));
        addRow(root, getString(labelRes), hintRes != null ? getString(hintRes) : null, sw);
    }

    private Spinner createEditorialSpinner(String[] items, int selection) {
        Spinner sp = new Spinner(this);
        ArrayAdapter<String> adapter = new ArrayAdapter<>(
                this, R.layout.item_editorial_spinner, items);
        adapter.setDropDownViewResource(R.layout.item_editorial_spinner_dropdown);
        sp.setAdapter(adapter);
        sp.setPopupBackgroundResource(R.drawable.bg_editorial_popup);
        sp.setSelection(Math.max(0, Math.min(items.length - 1, selection)), false);
        sp.setBackgroundResource(R.drawable.bg_editorial_card);
        sp.setPadding(dp(10), dp(6), dp(10), dp(6));
        return sp;
    }

    private void addSpinnerRow(LinearLayout root, int labelRes, Integer hintRes,
                               String[] items, int selection,
                               AdapterView.OnItemSelectedListener listener) {
        Spinner sp = createEditorialSpinner(items, selection);
        sp.setOnItemSelectedListener(listener);
        addRow(root, getString(labelRes), hintRes != null ? getString(hintRes) : null, sp);
    }

    private void addTextActionRow(LinearLayout root, int titleRes, Integer descRes,
                                  int actionTextRes, View.OnClickListener onClick) {
        TextView action = new TextView(
                new ContextThemeWrapper(this, R.style.EditorialTextAction),
                null, 0, R.style.EditorialTextAction);
        action.setText(getString(actionTextRes) + " ›");
        action.setClickable(true);
        action.setOnClickListener(onClick);
        View row = addRow(root, getString(titleRes), descRes != null ? getString(descRes) : null, action);
        row.setOnClickListener(onClick);
    }

    private Button createCompactButton(String text, int styleRes) {
        Button b = new Button(new ContextThemeWrapper(this, styleRes), null, 0, styleRes);
        b.setText(text);
        b.setStateListAnimator(null);
        return b;
    }

    private void addCompactButtonRow(LinearLayout root, int titleRes, Integer descRes,
                                     int btnTextRes, int styleRes, View.OnClickListener onClick) {
        Button b = createCompactButton(getString(btnTextRes), styleRes);
        b.setOnClickListener(onClick);
        addRow(root, getString(titleRes), descRes != null ? getString(descRes) : null, b);
    }

    private void addFloatSliderRow(LinearLayout root, int labelRes, int valueFormatRes,
                                   Integer hintRes, final String key,
                                   final float min, float max, final float step,
                                   float defValue) {
        View row = inflater.inflate(R.layout.item_editorial_seekbar, root, false);
        ((TextView) row.findViewById(R.id.txt_seek_label)).setText(labelRes);
        final TextView valueTv = row.findViewById(R.id.txt_seek_value);
        TextView hintTv = row.findViewById(R.id.txt_seek_hint);
        if (hintRes != null) {
            hintTv.setText(hintRes);
            hintTv.setVisibility(View.VISIBLE);
        }
        SeekBar seek = row.findViewById(R.id.sb_editorial);
        seek.setMax(Math.round((max - min) / step));
        float cur = Math.max(min, Math.min(max, store.getFloat(key, defValue)));
        seek.setProgress(Math.round((cur - min) / step));
        valueTv.setText(getString(valueFormatRes, cur));
        seek.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                float val = min + progress * step;
                valueTv.setText(getString(valueFormatRes, val));
                if (fromUser) store.putFloat(key, val);
            }
            @Override public void onStartTrackingTouch(SeekBar seekBar) {}
            @Override public void onStopTrackingTouch(SeekBar seekBar) {}
        });
        root.addView(row);
    }

    private LinearLayout addAccordion(LinearLayout root, int titleRes, Integer descRes, boolean initiallyOpen) {
        View view = inflater.inflate(R.layout.item_editorial_accordion, root, false);
        View header = view.findViewById(R.id.accordion_header);
        TextView titleTv = view.findViewById(R.id.txt_accordion_title);
        TextView descTv = view.findViewById(R.id.txt_accordion_desc);
        TextView glyphTv = view.findViewById(R.id.txt_accordion_glyph);
        View bodyWrapper = view.findViewById(R.id.accordion_body_wrapper);
        LinearLayout body = view.findViewById(R.id.accordion_body);

        titleTv.setText(titleRes);
        if (descRes != null) {
            descTv.setText(descRes);
            descTv.setVisibility(View.VISIBLE);
        }

        Runnable syncState = () -> {
            boolean open = bodyWrapper.getVisibility() == View.VISIBLE;
            glyphTv.setText(open ? "−" : "+");
            glyphTv.setTextColor(getColor(open ? R.color.violet : R.color.smoke));
            if (open) {
                header.setBackgroundResource(R.drawable.bg_accordion_open);
                header.setPadding(dp(14), dp(14), dp(14), dp(14));
            } else {
                header.setBackgroundResource(R.drawable.bg_editorial_row_selector);
                header.setPadding(0, dp(14), 0, dp(14));
            }
        };
        bodyWrapper.setVisibility(initiallyOpen ? View.VISIBLE : View.GONE);
        syncState.run();

        header.setOnClickListener(v -> {
            boolean next = bodyWrapper.getVisibility() != View.VISIBLE;
            bodyWrapper.setVisibility(next ? View.VISIBLE : View.GONE);
            syncState.run();
        });

        root.addView(view);
        return body;
    }

    private EditText createCompactNumberInput(int hintRes, String initialText) {
        EditText et = new EditText(this);
        et.setSingleLine(true);
        et.setInputType(InputType.TYPE_CLASS_NUMBER);
        et.setHint(hintRes);
        et.setText(initialText);
        et.setTextColor(getColor(R.color.ink));
        et.setTextSize(13);
        et.setTypeface(Typeface.MONOSPACE);
        et.setFontFeatureSettings("tnum");
        et.setGravity(Gravity.CENTER);
        et.setBackgroundResource(R.drawable.bg_editorial_input);
        et.setPadding(dp(8), dp(6), dp(8), dp(6));
        return et;
    }

    // ============================================================
    // 03: Keyboard & HUD
    // ============================================================

    private void buildVirtualKeyboardSection(LinearLayout root) {
        addSectionHeader(root, R.string.section_virtual_keyboard, "SECTION 01", true);

        addPrefSwitchRow(root, R.string.landscape_split_keyboard,
                R.string.landscape_split_keyboard_hint,
                AppSettingsStore.KEY_LANDSCAPE_SPLIT_ARC, true);

        addTextActionRow(root, R.string.customize_keyboard_wings, null,
                R.string.customize_keyboard_wings,
                v -> KeyboardWingsDialog.show(this, null));

        addSpinnerRow(root, R.string.keyboard_handedness, null,
                getResources().getStringArray(R.array.keyboard_handedness_options),
                "right".equals(store.getString(AppSettingsStore.KEY_KEYBOARD_HANDEDNESS, "left")) ? 1 : 0,
                new AdapterView.OnItemSelectedListener() {
                    @Override public void onItemSelected(AdapterView<?> p, View v, int pos, long id) {
                        store.putString(AppSettingsStore.KEY_KEYBOARD_HANDEDNESS, pos == 1 ? "right" : "left");
                    }
                    @Override public void onNothingSelected(AdapterView<?> p) {}
                });

        int themeSel = Math.max(VirtualKeyboardView.THEME_FILLED,
                Math.min(VirtualKeyboardView.THEME_TRANSPARENT_FULL,
                        store.getInt(AppSettingsStore.KEY_KEYBOARD_THEME, VirtualKeyboardView.THEME_FILLED)));
        addSpinnerRow(root, R.string.keyboard_theme, null,
                getResources().getStringArray(R.array.keyboard_theme_options), themeSel,
                new AdapterView.OnItemSelectedListener() {
                    @Override public void onItemSelected(AdapterView<?> p, View v, int pos, long id) {
                        store.putInt(AppSettingsStore.KEY_KEYBOARD_THEME, pos);
                    }
                    @Override public void onNothingSelected(AdapterView<?> p) {}
                });

        addPrefSwitchRow(root, R.string.keyboard_haptic_feedback, null,
                AppSettingsStore.KEY_HAPTIC_FEEDBACK, true);
        addSectionEndRule(root);

        addSectionHeader(root, R.string.hud_controls_switch, "SECTION 02", false);
        addPrefSwitchRow(root, R.string.hud_controls_switch, R.string.hud_controls_hint,
                AppSettingsStore.KEY_USE_HUD_OVERLAY, true);

        addCompactButtonRow(root, R.string.hud_edit_layout, null,
                R.string.hud_edit_layout, R.style.EditorialButtonPrimary, v -> {
                    store.putBoolean(AppSettingsStore.KEY_USE_HUD_OVERLAY, true);
                    startActivity(new Intent(this, HudEditorActivity.class));
                });

        LinearLayout ioAcc = addAccordion(root, R.string.hud_export_layout, null, false);
        addTextActionRow(ioAcc, R.string.hud_export_layout, null, R.string.hud_export_layout, v -> exportHudLayout());
        addTextActionRow(ioAcc, R.string.hud_import_layout, null, R.string.hud_import_layout, v -> importHudLayout());
        addSectionEndRule(root);
    }

    private void buildLocalShortcutsAndPolicySection(LinearLayout root) {
        addSectionHeader(root, R.string.section_local_shortcuts, "SECTION 03", false);

        LinearLayout scAcc = addAccordion(root, R.string.section_local_shortcuts,
                R.string.local_shortcuts_hint, true);
        new KeyBinding(scAcc, LocalShortcuts.KEY_HUD_TOGGLE_KEYCODE,
                LocalShortcuts.KEY_HUD_TOGGLE_SCANCODE, LocalShortcuts.KEY_HUD_TOGGLE_MODS,
                R.string.bind_hud_toggle_button, true);
        new KeyBinding(scAcc, LocalShortcuts.KEY_CLIP_UP_KEYCODE,
                LocalShortcuts.KEY_CLIP_UP_SCANCODE, LocalShortcuts.KEY_CLIP_UP_MODS,
                R.string.bind_clip_up_button, true);
        new KeyBinding(scAcc, LocalShortcuts.KEY_CLIP_DOWN_KEYCODE,
                LocalShortcuts.KEY_CLIP_DOWN_SCANCODE, LocalShortcuts.KEY_CLIP_DOWN_MODS,
                R.string.bind_clip_down_button, true);

        LinearLayout policyAcc = addAccordion(root, R.string.section_kbd_key_policy,
                R.string.kbd_key_policy_hint, false);
        final LinearLayout list = new LinearLayout(this);
        list.setOrientation(LinearLayout.VERTICAL);

        final Button captureBtn = createCompactButton(
                getString(R.string.kbd_key_add_custom), R.style.EditorialButtonDark);
        captureBtn.setOnClickListener(v -> {
            stopListening();
            captureBtn.setText(R.string.kbd_key_capturing);
            final CountDownTimer timer = new CountDownTimer(5000, 1000) {
                @Override public void onTick(long millisUntilFinished) {}
                @Override public void onFinish() {
                    stopCustomKeyCapture = null;
                    customKeyConsumer = null;
                    captureBtn.setText(R.string.kbd_key_add_custom);
                }
            };
            stopCustomKeyCapture = () -> {
                timer.cancel();
                captureBtn.setText(R.string.kbd_key_add_custom);
            };
            customKeyConsumer = scanCode -> {
                timer.cancel();
                stopCustomKeyCapture = null;
                customKeyConsumer = null;
                captureBtn.setText(R.string.kbd_key_add_custom);
                if (scanCode > 0) {
                    KeyboardKeyPolicy.addCustomCode(store.raw(), scanCode);
                    populateKeyboardKeyPolicyRows(list);
                }
            };
            timer.start();
        });
        addRow(policyAcc, getString(R.string.kbd_key_add_custom), null, captureBtn);
        policyAcc.addView(list);
        populateKeyboardKeyPolicyRows(list);

        addSectionEndRule(root);
    }

    private final class KeyBinding {
        private final String keyPref;
        private final String scanPref;
        private final String modsPref;
        private final int buttonLabelRes;
        private final Button button;
        private final TextView clearAction;
        private final TextView status;
        private CountDownTimer timer;

        KeyBinding(LinearLayout root, String keyPref, String scanPref, int buttonLabelRes) {
            this(root, keyPref, scanPref, null, buttonLabelRes, false);
        }

        KeyBinding(LinearLayout root, String keyPref, String scanPref,
                   String modsPref, int buttonLabelRes, boolean allowClear) {
            this.keyPref = keyPref;
            this.scanPref = scanPref;
            this.modsPref = modsPref;
            this.buttonLabelRes = buttonLabelRes;

            LinearLayout controls = new LinearLayout(SettingsActivity.this);
            controls.setOrientation(LinearLayout.HORIZONTAL);
            controls.setGravity(Gravity.CENTER_VERTICAL);

            button = createCompactButton(getString(buttonLabelRes), R.style.EditorialButtonSecondary);
            button.setOnClickListener(v -> startListening());
            controls.addView(button);

            if (allowClear) {
                clearAction = new TextView(
                        new ContextThemeWrapper(SettingsActivity.this, R.style.EditorialTextAction),
                        null, 0, R.style.EditorialTextAction);
                clearAction.setText(R.string.clear_key_binding);
                clearAction.setTextColor(getColor(R.color.smoke));
                clearAction.setOnClickListener(v -> bind(UNBOUND, UNBOUND, 0));
                LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                        ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                clp.setMarginStart(dp(10));
                controls.addView(clearAction, clp);
            } else {
                clearAction = null;
            }

            View row = addRow(root, getString(buttonLabelRes), " ", controls);
            status = row.findViewById(R.id.txt_row_desc);
            status.setTypeface(Typeface.MONOSPACE);
            status.setFontFeatureSettings("tnum");

            updateStatus();
        }

        private void startListening() {
            if (listeningBinding == this) return;
            stopListening();
            listeningBinding = this;
            button.setText(getString(R.string.listening_countdown, 5));
            timer = new CountDownTimer(5000, 1000) {
                @Override
                public void onTick(long millisUntilFinished) {
                    button.setText(getString(R.string.listening_countdown,
                            (int) (millisUntilFinished / 1000)));
                }
                @Override
                public void onFinish() {
                    bind(UNBOUND, UNBOUND, 0);
                }
            }.start();
        }

        void cancel() {
            fnKeyHeld = false;
            if (timer != null) {
                timer.cancel();
                timer = null;
            }
            button.setText(buttonLabelRes);
        }

        boolean supportsCombos() {
            return modsPref != null;
        }

        void bind(int keycode, int scancode, int mods) {
            cancel();
            listeningBinding = null;
            SharedPreferences.Editor edit = store.raw().edit();
            edit.putInt(keyPref, keycode);
            if (scanPref != null) edit.putInt(scanPref, scancode);
            if (modsPref != null) edit.putInt(modsPref, mods);
            edit.apply();
            updateStatus();
        }

        void updateStatus() {
            int bound = store.getInt(keyPref, UNBOUND);
            int scan = scanPref == null ? UNBOUND : store.getInt(scanPref, UNBOUND);
            int mods = modsPref == null ? 0 : store.getInt(modsPref, 0);
            if (clearAction != null) {
                boolean hasBound = (bound != UNBOUND || scan > 0);
                clearAction.setVisibility(hasBound ? View.VISIBLE : View.GONE);
            }
            if (bound == UNBOUND && scan <= 0) {
                status.setText(R.string.status_current_none);
                status.setTextColor(getColor(R.color.smoke));
                return;
            }
            String name = LocalShortcuts.formatCombo(
                    mods, KeyCodeMapper.keyName(SettingsActivity.this, bound, scan));
            if (scanPref != null && resolveEvdev(bound, scan) <= 0) {
                status.setText(getString(R.string.status_current_no_scancode, name));
                status.setTextColor(getColor(R.color.violet));
                return;
            }
            status.setText(getString(R.string.status_current, name));
            status.setTextColor(getColor(R.color.ink));
        }

        private int resolveEvdev(int keycode, int scancode) {
            return scancode > 0 ? scancode
                    : (keycode == UNBOUND ? -1 : KeyCodeMapper.getScanCode(keycode));
        }
    }

    // ============================================================
    // 07: General (Language & Keepalive)
    // ============================================================

    private void showEditorialListDialog(int titleRes, String[] items, int checkedIndex,
                                         java.util.function.IntConsumer onSelected) {
        View view = inflater.inflate(R.layout.dialog_editorial_list, null);
        ((TextView) view.findViewById(R.id.txt_list_dialog_title)).setText(titleRes);
        LinearLayout container = view.findViewById(R.id.list_dialog_items);

        AlertDialog dialog = new AlertDialog.Builder(this)
                .setView(view)
                .create();

        for (int i = 0; i < items.length; i++) {
            final int idx = i;
            LinearLayout row = new LinearLayout(this);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(Gravity.CENTER_VERTICAL);
            row.setBackgroundResource(R.drawable.bg_editorial_row_selector);
            row.setPadding(dp(4), dp(12), dp(4), dp(12));

            if (checkedIndex >= 0) {
                TextView mark = new TextView(this);
                mark.setTypeface(Typeface.MONOSPACE);
                mark.setTextSize(13);
                boolean selected = (i == checkedIndex);
                mark.setText(selected ? "■ " : "□ ");
                mark.setTextColor(getColor(selected ? R.color.violet : R.color.smoke));
                row.addView(mark);
            }

            TextView label = new TextView(this);
            label.setText(items[i]);
            label.setTextSize(14);
            boolean selected = (i == checkedIndex);
            label.setTypeface(null, selected ? Typeface.BOLD : Typeface.NORMAL);
            label.setTextColor(getColor(selected ? R.color.violet : R.color.ink));
            row.addView(label);

            row.setOnClickListener(v -> {
                dialog.dismiss();
                onSelected.accept(idx);
            });
            container.addView(row);

            View divider = new View(this);
            divider.setLayoutParams(new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(1))));
            divider.setBackgroundColor(getColor(R.color.rule));
            container.addView(divider);
        }

        view.findViewById(R.id.btn_list_dialog_cancel).setOnClickListener(v -> dialog.dismiss());
        dialog.show();
        if (dialog.getWindow() != null) {
            dialog.getWindow().setBackgroundDrawableResource(R.drawable.bg_editorial_popup);
        }
    }

    private void showLanguagePickerDialog() {
        String[] langOptions = getResources().getStringArray(R.array.language_options);
        int curIdx = LocaleHelper.indexOf(LocaleHelper.getSavedLanguage(this));
        showEditorialListDialog(R.string.section_language, langOptions, curIdx, which -> {
            if (which >= 0 && which < LocaleHelper.LANGUAGE_VALUES.length && which != curIdx) {
                store.putString(LocaleHelper.KEY_APP_LANGUAGE, LocaleHelper.LANGUAGE_VALUES[which]);
                recreate();
            }
        });
    }

    private void buildLanguageSection(LinearLayout root) {
        addSectionHeader(root, R.string.section_language, "SECTION 01", true);

        String saved = LocaleHelper.getSavedLanguage(this);
        final int currentIdx = LocaleHelper.indexOf(saved);

        addSpinnerRow(root, R.string.language_label, R.string.language_hint,
                getResources().getStringArray(R.array.language_options), currentIdx,
                new AdapterView.OnItemSelectedListener() {
                    @Override
                    public void onItemSelected(AdapterView<?> parent, View v, int pos, long id) {
                        if (pos < 0 || pos >= LocaleHelper.LANGUAGE_VALUES.length || pos == currentIdx) return;
                        store.putString(LocaleHelper.KEY_APP_LANGUAGE, LocaleHelper.LANGUAGE_VALUES[pos]);
                        recreate();
                    }
                    @Override public void onNothingSelected(AdapterView<?> parent) {}
                });
        addSectionEndRule(root);
    }

    private void buildKeepaliveSection(LinearLayout root) {
        addSectionHeader(root, R.string.section_keepalive, "SECTION 02", false);

        PowerManager pm = getSystemService(PowerManager.class);
        boolean ignoring = pm != null && pm.isIgnoringBatteryOptimizations(getPackageName());

        TextView badge = new TextView(this);
        badge.setText(ignoring ? R.string.keepalive_battery_status_granted
                : R.string.keepalive_battery_status_denied);
        badge.setTypeface(Typeface.MONOSPACE);
        badge.setTextSize(11);
        badge.setTextColor(getColor(ignoring ? R.color.ink : R.color.violet));
        addRow(root, getString(R.string.section_keepalive), getString(R.string.keepalive_hint), badge);

        addTextActionRow(root, R.string.keepalive_btn_app_details, null,
                R.string.keepalive_btn_app_details, v -> {
                    Intent intent = new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS);
                    intent.setData(Uri.parse("package:" + getPackageName()));
                    startActivity(intent);
                });
        addTextActionRow(root, R.string.keepalive_btn_guide, null,
                R.string.keepalive_btn_guide, v -> showKeepaliveGuideDialog(this, null));
        addSectionEndRule(root);
    }

    static void showKeepaliveGuideDialog(Activity activity, Runnable onDone) {
        if (activity == null || activity.isFinishing() || activity.isDestroyed()) {
            return;
        }
        PowerManager pm = activity.getSystemService(PowerManager.class);
        boolean ignoringBattery =
                pm != null && pm.isIgnoringBatteryOptimizations(activity.getPackageName());

        String statusLine = activity.getString(ignoringBattery
                ? R.string.keepalive_battery_status_granted
                : R.string.keepalive_battery_status_denied);
        String msg = statusLine + "\n\n" + activity.getString(R.string.keepalive_hint);

        View dialogView = LayoutInflater.from(activity).inflate(R.layout.dialog_editorial_info, null);
        ((TextView) dialogView.findViewById(R.id.txt_dialog_title)).setText(R.string.keepalive_dialog_title);
        ((TextView) dialogView.findViewById(R.id.txt_dialog_message)).setText(msg);

        Button primaryBtn = dialogView.findViewById(R.id.btn_dialog_primary);
        Button secondaryBtn = dialogView.findViewById(R.id.btn_dialog_secondary);
        primaryBtn.setText(R.string.keepalive_dialog_got_it);
        secondaryBtn.setVisibility(View.VISIBLE);
        secondaryBtn.setText(ignoringBattery ? R.string.keepalive_btn_app_details : R.string.keepalive_btn_battery);

        AlertDialog dialog = new AlertDialog.Builder(activity)
                .setView(dialogView)
                .setOnCancelListener(d -> {
                    if (onDone != null) onDone.run();
                })
                .create();

        primaryBtn.setOnClickListener(v -> {
            dialog.dismiss();
            if (onDone != null) onDone.run();
        });
        secondaryBtn.setOnClickListener(v -> {
            dialog.dismiss();
            if (onDone != null) onDone.run();
            try {
                Intent intent = new Intent(ignoringBattery
                        ? Settings.ACTION_APPLICATION_DETAILS_SETTINGS
                        : Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS);
                intent.setData(Uri.parse("package:" + activity.getPackageName()));
                activity.startActivity(intent);
            } catch (Exception ignored) {
            }
        });
        dialog.show();
        if (dialog.getWindow() != null) {
            dialog.getWindow().setBackgroundDrawableResource(R.drawable.bg_editorial_popup);
        }
    }

    // ============================================================
    // 04: Touchpad & Mouse
    // ============================================================

    private void buildTouchpadSection(LinearLayout root) {
        addSectionHeader(root, R.string.touchpad_section_basic, "SECTION 01", true);

        addPrefSwitchRow(root, R.string.touchpad_mode_switch, R.string.touchpad_hint,
                AppSettingsStore.KEY_TOUCHPAD_MODE, false);

        addPrefSwitchRow(root, R.string.pointer_capture_switch, R.string.pointer_capture_hint,
                AppSettingsStore.KEY_POINTER_CAPTURE, false);

        addFloatSliderRow(root, R.string.mouse_sensitivity_label, R.string.mouse_accel_value,
                null, AppSettingsStore.KEY_MOUSE_SPEED, 0.5f, 10.0f, 0.05f, 1.0f);

        addFloatSliderRow(root, R.string.mouse_pointer_speed_title, R.string.mouse_accel_value,
                null, AppSettingsStore.KEY_EVDEV_MOUSE_SPEED, 0.5f, 10.0f, 0.05f, MainActivity.DEFAULT_EVDEV_MOUSE_SPEED);

        addPrefSwitchRow(root, R.string.pointer_accel_switch, R.string.pointer_accel_hint,
                AppSettingsStore.KEY_POINTER_ACCEL, false);
        addSectionEndRule(root);

        addSectionHeader(root, R.string.touchpad_section_scroll, "SECTION 02", false);

        addPrefSwitchRow(root, R.string.pad_tap, R.string.pad_tip,
                AppSettingsStore.KEY_PAD_TAP, true);

        addPrefSwitchRow(root, R.string.scroll_reverse_switch, R.string.scroll_reverse_hint,
                AppSettingsStore.KEY_SCROLL_REVERSE, false);

        addFloatSliderRow(root, R.string.scroll_speed_label, R.string.scroll_speed_value,
                null, AppSettingsStore.KEY_SCROLL_SPEED, 0.05f, 3.0f, 0.05f, 0.5f);

        addPrefSwitchRow(root, R.string.disable_multi_finger_switch, R.string.disable_multi_finger_hint,
                AppSettingsStore.KEY_DISABLE_MULTI_FINGER_GESTURES, false);

        LinearLayout advancedBox = addAccordion(root, R.string.touchpad_section_advanced, null, false);

        View guardRow = inflater.inflate(R.layout.item_editorial_seekbar, advancedBox, false);
        TextView guardLabel = guardRow.findViewById(R.id.txt_seek_label);
        TextView guardValue = guardRow.findViewById(R.id.txt_seek_value);
        int guard = Math.max(0, Math.min(1000, store.getInt(AppSettingsStore.KEY_PAD_SCROLL_GUARD_MS, 0)));
        guardLabel.setText(getString(R.string.pad_guard, guard));
        guardValue.setText(guard + "ms");
        SeekBar guardSeek = guardRow.findViewById(R.id.sb_editorial);
        guardSeek.setMax(20);
        guardSeek.setProgress(Math.round(guard / 50f));
        guardSeek.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar bar, int progress, boolean fromUser) {
                int ms = progress * 50;
                guardLabel.setText(getString(R.string.pad_guard, ms));
                guardValue.setText(ms + "ms");
                if (fromUser) store.putInt(AppSettingsStore.KEY_PAD_SCROLL_GUARD_MS, ms);
            }
            @Override public void onStartTrackingTouch(SeekBar bar) {}
            @Override public void onStopTrackingTouch(SeekBar bar) {}
        });
        advancedBox.addView(guardRow);

        addFloatSliderRow(advancedBox, R.string.scroll_threshold_label,
                R.string.threshold_factor_value, R.string.scroll_threshold_hint,
                AppSettingsStore.KEY_SCROLL_THRESHOLD, 0.05f, 3.0f, 0.05f, 0.5f);
        addFloatSliderRow(advancedBox, R.string.move_threshold_label,
                R.string.threshold_factor_value, R.string.move_threshold_hint,
                AppSettingsStore.KEY_MOVE_THRESHOLD, 0.1f, 8.0f, 0.05f, 2.35f);
        addFloatSliderRow(advancedBox, R.string.gesture_scale_label, R.string.gesture_scale_value,
                R.string.gesture_scale_hint,
                AppSettingsStore.KEY_GESTURE_SCALE, 100f, 3000f, 20f, 800f);

        addSectionEndRule(root);
    }

    // ============================================================
    // 02: Audio & Camera
    // ============================================================

    private void addAudioCameraSection(LinearLayout root) {
        addSectionHeader(root, R.string.cat_audio_camera_title, "SECTION 01", true);

        addPrefSwitchRow(root, R.string.mic_switch, R.string.mic_hint,
                AppSettingsStore.KEY_MIC_ENABLED, false);
        addPrefSwitchRow(root, R.string.camera_switch, R.string.camera_hint,
                AppSettingsStore.KEY_CAMERA_ENABLED, false);
        addPrefSwitchRow(root, R.string.audio_keepalive_switch, R.string.audio_keepalive_hint,
                AppSettingsStore.KEY_AUDIO_KEEPALIVE, false);

        LinearLayout latAcc = addAccordion(root, R.string.audio_latency_title, R.string.latency_hint, false);
        addLatencyRow(latAcc, R.string.latency_speaker_label, AppSettingsStore.KEY_SPEAKER_LATENCY_MS);
        addLatencyRow(latAcc, R.string.latency_mic_label, AppSettingsStore.KEY_MIC_LATENCY_MS);

        addSectionEndRule(root);
    }

    private void addLatencyRow(LinearLayout root, int labelRes, final String key) {
        int cur = store.getInt(key, 0);
        int idx = 0;
        for (int i = 0; i < LATENCY_MS.length; i++) {
            if (LATENCY_MS[i] == cur) { idx = i; break; }
        }
        if (idx == 0 && cur > 0) {
            idx = cur <= 24 ? 1 : (cur <= 40 ? 2 : 3);
        }
        addSpinnerRow(root, labelRes, null,
                getResources().getStringArray(R.array.latency_labels), idx,
                new AdapterView.OnItemSelectedListener() {
                    @Override public void onItemSelected(AdapterView<?> p, View v, int pos, long id) {
                        store.putInt(key, LATENCY_MS[pos]);
                    }
                    @Override public void onNothingSelected(AdapterView<?> p) {}
                });
    }

    // ============================================================
    // 06: Session & Performance
    // ============================================================

    private void addSessionPerformanceSection(LinearLayout root) {
        mSessionSectionRoot = root;
        addSectionHeader(root, R.string.section_session_multiwindow, "SECTION 01", true);

        final List<String> containers = (mSessionService != null)
                ? mSessionService.getConnectedContainerIdsByPriority(this)
                : new ArrayList<>();
        String activeId = containers.isEmpty() ? "" : containers.get(0);

        if (containers.isEmpty()) {
            addRow(root, getString(R.string.container_switcher_label),
                    getString(R.string.container_empty_hint), null);
        } else {
            String[] spinnerLabels = new String[containers.size()];
            for (int i = 0; i < containers.size(); i++) {
                String cid = containers.get(i);
                spinnerLabels[i] = cid + " — " + formatContainerStatus(cid);
            }
            addSpinnerRow(root, R.string.container_switcher_label, R.string.container_switcher_hint,
                    spinnerLabels, 0, new AdapterView.OnItemSelectedListener() {
                        private boolean initialized = false;

                        @Override
                        public void onItemSelected(AdapterView<?> parent, View view, int pos, long id) {
                            if (!initialized) {
                                initialized = true;
                                return;
                            }
                            if (pos <= 0 || pos >= containers.size()) return;
                            String chosen = containers.get(pos);
                            ContainerSessionStore.setActiveContainerId(SettingsActivity.this, chosen);
                            if (mSessionService != null) {
                                mSessionService.promoteSession(
                                        ContainerSessionStore.resolveSocketPath(SettingsActivity.this, chosen));
                                mSessionService.syncConfiguredSessions();
                            }
                            root.removeAllViews();
                            addSessionPerformanceSection(root);
                        }

                        @Override public void onNothingSelected(AdapterView<?> parent) {}
                    });

            LinearLayout keepAliveAcc = addAccordion(root, R.string.container_keepalive_label, null, true);
            for (final String cid : containers) {
                LinearLayout controls = new LinearLayout(this);
                controls.setOrientation(LinearLayout.HORIZONTAL);
                controls.setGravity(Gravity.CENTER_VERTICAL);

                Switch keepSwitch = new Switch(
                        new ContextThemeWrapper(this, R.style.EditorialSwitch),
                        null, 0, R.style.EditorialSwitch);
                boolean isActive = cid.equals(activeId);
                keepSwitch.setChecked(ContainerSessionStore.isContainerEnabled(this, cid));
                keepSwitch.setEnabled(!isActive);
                keepSwitch.setOnCheckedChangeListener((v, checked) -> {
                    ContainerSessionStore.setContainerEnabled(SettingsActivity.this, cid, checked);
                    if (mSessionService != null) {
                        mSessionService.syncConfiguredSessions();
                    }
                });
                controls.addView(keepSwitch);

                if (!isActive) {
                    TextView removeLink = new TextView(
                            new ContextThemeWrapper(this, R.style.EditorialTextAction),
                            null, 0, R.style.EditorialTextAction);
                    removeLink.setText(R.string.container_remove_btn);
                    removeLink.setTextColor(getColor(R.color.smoke));
                    removeLink.setOnClickListener(v -> {
                        ContainerSessionStore.removeContainer(SettingsActivity.this, cid);
                        if (mSessionService != null) {
                            mSessionService.syncConfiguredSessions();
                        }
                        root.removeAllViews();
                        addSessionPerformanceSection(root);
                    });
                    LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                    rlp.setMarginStart(dp(10));
                    controls.addView(removeLink, rlp);
                }

                View row = addRow(keepAliveAcc, cid, formatContainerStatus(cid), controls);
                TextView statusTv = row.findViewById(R.id.txt_row_desc);
                statusTv.setTypeface(Typeface.MONOSPACE);
                statusTv.setFontFeatureSettings("tnum");
            }
        }
        addSectionEndRule(root);

        addSectionHeader(root, R.string.section_performance, "SECTION 02", false);

        final List<String> secTargetIds = new ArrayList<>();
        final List<String> secTargetLabels = new ArrayList<>();
        secTargetIds.add("");
        secTargetLabels.add(getString(R.string.second_window_default_target));
        for (String cid : containers) {
            if (ContainerSessionStore.DEFAULT_CONTAINER_ID.equals(cid)) continue;
            secTargetIds.add(cid);
            secTargetLabels.add(cid);
        }

        String savedSecSock = store.getSecondWindowSocket();
        int secSelIdx = 0;
        for (int i = 1; i < secTargetIds.size(); i++) {
            String sp = ContainerSessionStore.resolveSocketPath(this, secTargetIds.get(i));
            if (sp.equals(savedSecSock)) {
                secSelIdx = i;
                break;
            }
        }

        final Spinner secTargetSpinner = createEditorialSpinner(
                secTargetLabels.toArray(new String[0]), secSelIdx);
        secTargetSpinner.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            private boolean initialized = false;

            @Override
            public void onItemSelected(AdapterView<?> parent, View view, int pos, long id) {
                if (!initialized) {
                    initialized = true;
                    return;
                }
                String targetId = (pos >= 0 && pos < secTargetIds.size()) ? secTargetIds.get(pos) : "";
                String sockPath = targetId.isEmpty()
                        ? ""
                        : ContainerSessionStore.resolveSocketPath(SettingsActivity.this, targetId);
                store.setSecondWindowSocket(sockPath);
            }

            @Override public void onNothingSelected(AdapterView<?> parent) {}
        });
        addRow(root, getString(R.string.second_window_label), null, secTargetSpinner);

        addCompactButtonRow(root, R.string.second_window_open, null,
                R.string.second_window_open, R.style.EditorialButtonDark, v -> {
                    Intent i = new Intent(this, SecondaryActivity.class);
                    int pos = secTargetSpinner.getSelectedItemPosition();
                    String targetId = (pos >= 0 && pos < secTargetIds.size()) ? secTargetIds.get(pos) : "";
                    String sp = targetId.isEmpty()
                            ? ""
                            : ContainerSessionStore.resolveSocketPath(SettingsActivity.this, targetId);
                    if (!targetId.isEmpty()) {
                        ContainerSessionStore.setContainerEnabled(SettingsActivity.this, targetId, true);
                        if (mSessionService != null) {
                            mSessionService.syncConfiguredSessions();
                        }
                    }
                    if (!sp.isEmpty()) i.putExtra(MainActivity.EXTRA_SOCKET_PATH, sp);
                    if (!targetId.isEmpty()) i.putExtra(MainActivity.EXTRA_WINDOW_NAME, targetId);
                    i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_MULTIPLE_TASK);
                    startActivity(i);
                });

        boolean topappEnabled = store.isTopAppScheduling();
        addPrefSwitchRow(root, R.string.topapp_switch, R.string.topapp_hint,
                AppSettingsStore.KEY_TOPAPP_SCHEDULING, topappEnabled);

        addSectionEndRule(root);
    }

    private String formatContainerStatus(String containerId) {
        if (mSessionService == null) {
            return getString(R.string.container_status_stopped);
        }
        String sockPath = ContainerSessionStore.resolveSocketPath(this, containerId);
        int status = mSessionService.getSessionClientStatus(sockPath);
        if (status > 1) {
            return getString(R.string.container_status_connected, status);
        }
        if (status == 1) {
            return getString(R.string.container_status_waiting);
        }
        return getString(R.string.container_status_stopped);
    }

    // ============================================================
    // 01: Display
    // ============================================================

    private void addResolutionSection(LinearLayout root) {
        addSectionHeader(root, R.string.cat_display_title, "SECTION 01", true);

        final EditText widthInput = createCompactNumberInput(
                R.string.width_hint, String.valueOf(store.getCustomWidth()));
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
                R.string.height_hint, String.valueOf(store.getCustomHeight()));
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

        addSpinnerRow(root, R.string.cat_display_title, R.string.resolution_hint,
                getResources().getStringArray(R.array.res_preset_labels), 0,
                new AdapterView.OnItemSelectedListener() {
                    @Override
                    public void onItemSelected(AdapterView<?> parent, View v, int pos, long id) {
                        int[] wh = resolvePreset(pos);
                        if (wh == null) return;
                        widthInput.setText(String.valueOf(wh[0]));
                        heightInput.setText(String.valueOf(wh[1]));
                    }
                    @Override public void onNothingSelected(AdapterView<?> parent) {}
                });

        LinearLayout whPair = new LinearLayout(this);
        whPair.setOrientation(LinearLayout.HORIZONTAL);
        whPair.setGravity(Gravity.CENTER_VERTICAL);
        whPair.addView(widthInput, new LinearLayout.LayoutParams(dp(74), ViewGroup.LayoutParams.WRAP_CONTENT));
        TextView times = new TextView(this);
        times.setText(" × ");
        times.setTypeface(Typeface.MONOSPACE);
        times.setTextColor(getColor(R.color.smoke));
        whPair.addView(times);
        whPair.addView(heightInput, new LinearLayout.LayoutParams(dp(74), ViewGroup.LayoutParams.WRAP_CONTENT));
        addRow(root, getString(R.string.width_hint) + " × " + getString(R.string.height_hint),
                null, whPair);

        addPrefSwitchRow(root, R.string.auto_stretch_switch, R.string.auto_stretch_hint,
                AppSettingsStore.KEY_AUTO_STRETCH, true);

        int curScale120 = store.getDisplayScale120();
        int scaleIdx = 0;
        for (int i = 0; i < DPI_SCALE_120_VALUES.length; i++) {
            if (DPI_SCALE_120_VALUES[i] == curScale120) {
                scaleIdx = i;
                break;
            }
        }
        addSpinnerRow(root, R.string.dpi_scale_label, R.string.dpi_scale_hint,
                getResources().getStringArray(R.array.dpi_scale_labels), scaleIdx,
                new AdapterView.OnItemSelectedListener() {
                    @Override
                    public void onItemSelected(AdapterView<?> parent, View v, int pos, long id) {
                        if (pos >= 0 && pos < DPI_SCALE_120_VALUES.length) {
                            store.setDisplayScale120(DPI_SCALE_120_VALUES[pos]);
                        }
                    }
                    @Override public void onNothingSelected(AdapterView<?> parent) {}
                });

        addSectionEndRule(root);
    }

    private int[] resolvePreset(int pos) {
        switch (pos) {
            case 1: return new int[]{0, 0};
            case 2: return new int[]{3840, 2160};
            case 3: return new int[]{2560, 1440};
            case 4: return new int[]{1920, 1080};
            case 5: return new int[]{1280, 720};
            case 6: return new int[]{854, 480};
            case 7: return scaleScreen(1.0f);
            case 8: return scaleScreen(0.8f);
            case 9: return scaleScreen(0.75f);
            case 10: return scaleScreen(0.5f);
            case 11: return scaleScreen(0.25f);
            case 12: return new int[]{2560, 1600};
            case 13: return new int[]{1920, 1200};
            default: return null;
        }
    }

    private int[] scaleScreen(float f) {
        WindowManager wm = (WindowManager) getSystemService(WINDOW_SERVICE);
        Rect b = wm.getMaximumWindowMetrics().getBounds();
        int longSide = Math.max(b.width(), b.height());
        int shortSide = Math.min(b.width(), b.height());
        int w = Math.round(longSide * f) & ~1;
        int h = Math.round(shortSide * f) & ~1;
        return new int[]{w, h};
    }

    // ============================================================
    // Shortcuts & Key Policy helpers
    // ============================================================

    private void stopListening() {
        if (listeningBinding != null) {
            listeningBinding.cancel();
            listeningBinding = null;
        }
        if (stopCustomKeyCapture != null) {
            stopCustomKeyCapture.run();
            stopCustomKeyCapture = null;
        }
        customKeyConsumer = null;
    }

    private void populateKeyboardKeyPolicyRows(LinearLayout list) {
        list.removeAllViews();

        final List<String> optionLabels = new ArrayList<>();
        final List<String> optionValues = new ArrayList<>();
        optionLabels.add(getString(R.string.kbd_key_policy_android));
        optionValues.add(KeyboardKeyPolicy.MODE_ANDROID);
        optionLabels.add(getString(R.string.kbd_key_policy_desktop));
        optionValues.add(KeyboardKeyPolicy.MODE_DESKTOP);
        for (KeyboardKeyPolicy.TargetSpec target : KeyboardKeyPolicy.BIND_TARGETS) {
            optionLabels.add(getString(R.string.kbd_key_policy_bind_prefix, target.resolveLabel(this)));
            optionValues.add(KeyboardKeyPolicy.MODE_BIND_PREFIX + target.evdevCode);
        }

        for (KeyboardKeyPolicy.KeySpec spec : KeyboardKeyPolicy.KNOWN_KEYS) {
            addKeyboardKeyPolicyRow(list, spec.evdevCode,
                    getString(spec.labelRes), false, optionLabels, optionValues);
        }
        for (int customCode : KeyboardKeyPolicy.customCodes(store.raw())) {
            addKeyboardKeyPolicyRow(list, customCode,
                    getString(R.string.kbd_key_custom_label, customCode),
                    true, optionLabels, optionValues);
        }
    }

    private void addKeyboardKeyPolicyRow(LinearLayout list, int evdevCode, String title,
                                         boolean isCustom, List<String> optionLabels,
                                         List<String> optionValues) {
        LinearLayout controls = new LinearLayout(this);
        controls.setOrientation(LinearLayout.HORIZONTAL);
        controls.setGravity(Gravity.CENTER_VERTICAL);

        String current = KeyboardKeyPolicy.getPolicy(store.raw(), evdevCode);
        int selected = optionValues.indexOf(current);
        if (selected < 0) selected = 1;
        Spinner spinner = createEditorialSpinner(optionLabels.toArray(new String[0]), selected);
        spinner.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            @Override
            public void onItemSelected(AdapterView<?> parent, View view, int pos, long id) {
                if (pos >= 0 && pos < optionValues.size()) {
                    KeyboardKeyPolicy.setPolicy(store.raw(), evdevCode, optionValues.get(pos));
                }
            }
            @Override public void onNothingSelected(AdapterView<?> parent) {}
        });
        controls.addView(spinner);

        if (isCustom) {
            TextView removeLink = new TextView(
                    new ContextThemeWrapper(this, R.style.EditorialTextAction),
                    null, 0, R.style.EditorialTextAction);
            removeLink.setText("✕");
            removeLink.setTextColor(getColor(R.color.smoke));
            removeLink.setOnClickListener(v -> {
                KeyboardKeyPolicy.removeCustomCode(store.raw(), evdevCode);
                populateKeyboardKeyPolicyRows(list);
            });
            LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            rlp.setMarginStart(dp(6));
            controls.addView(removeLink, rlp);
        }

        String labelText = isCustom ? title : (title + " (" + evdevCode + ")");
        addRow(list, labelText, null, controls);
    }

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        if (customKeyConsumer != null) {
            int scan = event.getScanCode();
            if (scan <= 0 && keyCode != KeyEvent.KEYCODE_UNKNOWN) {
                scan = KeyCodeMapper.getScanCode(keyCode);
            }
            if (scan > 0) {
                customKeyConsumer.accept(scan);
                return true;
            }
            return true;
        }
        if (listeningBinding == null) return super.onKeyDown(keyCode, event);
        if (keyCode == KeyEvent.KEYCODE_UNKNOWN) return true;
        if (listeningBinding.supportsCombos()) {
            if (LocalShortcuts.isFnKey(keyCode, event.getScanCode())) {
                fnKeyHeld = true;
                return true;
            }
            if (KeyEvent.isModifierKey(keyCode)) return true;
        }

        int mods = listeningBinding.supportsCombos()
                ? LocalShortcuts.modsFromKeyEvent(event, fnKeyHeld) : 0;
        listeningBinding.bind(keyCode, event.getScanCode(), mods);
        Log.i(TAG, "Bound keycode: " + keyCode + " scancode: " + event.getScanCode()
                + " mods: " + mods);
        return true;
    }

    @Override
    public boolean onKeyUp(int keyCode, KeyEvent event) {
        if (LocalShortcuts.isFnKey(keyCode, event.getScanCode())) {
            fnKeyHeld = false;
        }
        return super.onKeyUp(keyCode, event);
    }

    // ============================================================
    // HUD layout export / import
    // ============================================================

    private void chooseHudSlot(int title, java.util.function.IntConsumer onSelected) {
        String[] labels = {
                getString(R.string.hud_slot_1),
                getString(R.string.hud_slot_2),
                getString(R.string.hud_slot_3)
        };
        showEditorialListDialog(title, labels, -1, onSelected);
    }

    private void exportHudLayout() {
        chooseHudSlot(R.string.hud_export_choose, slot -> {
            try {
                String json = store.getString(AppSettingsStore.KEY_HUD_LAYOUT_PROFILE, null);
                pendingHudExport = com.anland.consumer.hud.HudLayoutProfile.fromJSON(json)
                        .exportSlot(slot).toString();
                Intent intent = new Intent(Intent.ACTION_CREATE_DOCUMENT);
                intent.addCategory(Intent.CATEGORY_OPENABLE);
                intent.setType("application/json");
                intent.putExtra(Intent.EXTRA_TITLE, "anland-hud-layout-" + (slot + 1) + ".json");
                startActivityForResult(intent, REQ_EXPORT_HUD_LAYOUT);
            } catch (android.content.ActivityNotFoundException e) {
                Toast.makeText(this, R.string.toast_no_picker, Toast.LENGTH_SHORT).show();
            } catch (Exception e) {
                Log.w(TAG, "HUD export preparation failed", e);
                Toast.makeText(this, R.string.hud_export_failed, Toast.LENGTH_SHORT).show();
            }
        });
    }

    private void importHudLayout() {
        Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        intent.addCategory(Intent.CATEGORY_OPENABLE);
        intent.setType("*/*");
        intent.putExtra(Intent.EXTRA_MIME_TYPES, new String[]{"application/json", "text/plain"});
        try {
            startActivityForResult(intent, REQ_IMPORT_HUD_LAYOUT);
        } catch (android.content.ActivityNotFoundException e) {
            Toast.makeText(this, R.string.toast_no_picker, Toast.LENGTH_SHORT).show();
        }
    }

    private void writeTextToUri(Uri uri, String text) {
        try (java.io.OutputStream out = getContentResolver().openOutputStream(uri, "wt")) {
            if (out == null) throw new java.io.IOException("no output stream");
            out.write(text.getBytes(StandardCharsets.UTF_8));
            out.flush();
            Toast.makeText(this, R.string.hud_export_done, Toast.LENGTH_SHORT).show();
        } catch (Exception e) {
            Log.w(TAG, "writeTextToUri failed", e);
            Toast.makeText(this, R.string.hud_export_failed, Toast.LENGTH_SHORT).show();
        }
    }

    private void applyImportedHudLayout(JSONObject document, int source, int destination) {
        try {
            com.anland.consumer.hud.HudLayoutProfile profile =
                    com.anland.consumer.hud.HudLayoutProfile.fromJSON(
                            store.getString(AppSettingsStore.KEY_HUD_LAYOUT_PROFILE, null));
            profile.importSlot(document, source, destination);
            store.raw().edit()
                    .putString(AppSettingsStore.KEY_HUD_LAYOUT_PROFILE, profile.toJSON().toString())
                    .putBoolean(AppSettingsStore.KEY_USE_HUD_OVERLAY, true)
                    .apply();
            Toast.makeText(this, R.string.hud_import_done, Toast.LENGTH_SHORT).show();
        } catch (Exception e) {
            Log.w(TAG, "Invalid HUD layout import", e);
            Toast.makeText(this, R.string.hud_import_failed, Toast.LENGTH_SHORT).show();
        }
    }

    private void chooseHudImportDestination(JSONObject document, int source) {
        chooseHudSlot(R.string.hud_import_choose, destination ->
                applyImportedHudLayout(document, source, destination));
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (resultCode != RESULT_OK || data == null) return;
        Uri uri = data.getData();
        if (uri == null) return;
        if (requestCode == REQ_EXPORT_HUD_LAYOUT) {
            if (pendingHudExport == null) {
                Toast.makeText(this, R.string.hud_export_failed, Toast.LENGTH_SHORT).show();
            } else {
                writeTextToUri(uri, pendingHudExport);
                pendingHudExport = null;
            }
        } else if (requestCode == REQ_IMPORT_HUD_LAYOUT) {
            String text = readTextFromUri(uri);
            if (text == null) {
                Toast.makeText(this, R.string.toast_read_failed, Toast.LENGTH_SHORT).show();
                return;
            }
            try {
                JSONObject document = new JSONObject(text);
                if (!document.has("format") && (document.has("layout_2") || document.has("layout_3"))) {
                    chooseHudSlot(R.string.hud_import_source_choose, source ->
                            chooseHudImportDestination(document, source));
                } else {
                    chooseHudImportDestination(document, 0);
                }
            } catch (Exception e) {
                Toast.makeText(this, R.string.hud_import_failed, Toast.LENGTH_SHORT).show();
            }
        }
    }

    private String readTextFromUri(Uri uri) {
        try (InputStream in = getContentResolver().openInputStream(uri);
             ByteArrayOutputStream bos = new ByteArrayOutputStream()) {
            if (in == null) return null;
            byte[] buf = new byte[4096];
            int n;
            while ((n = in.read(buf)) != -1) bos.write(buf, 0, n);
            return new String(bos.toByteArray(), StandardCharsets.UTF_8);
        } catch (Exception e) {
            Log.w(TAG, "readTextFromUri failed", e);
            return null;
        }
    }

    private int dp(int dp) {
        return Math.round(dp * getResources().getDisplayMetrics().density);
    }
}
