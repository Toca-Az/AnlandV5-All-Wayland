package com.anland.consumer;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Bundle;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.AdapterView;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import com.anland.consumer.hud.HudOverlayView;
import com.anland.consumer.hud.HudVectorIcons;

/**
 * Standalone HUD layout editor.
 *
 * This activity intentionally has no SurfaceView and never creates a Native
 * transport. The editor therefore opens on its own black canvas instead of
 * temporarily starting the Anland desktop and placing the editor over it.
 */
public final class HudEditorActivity extends Activity {
    private AppSettingsStore store;

    private HudOverlayView mHudOverlay;

    // The floating keyboard is the other half of the layout: it shares the
    // screen with the HUD, so both are edited here and only one is shown at a
    // time (they are mutually exclusive at runtime as well).
    private VirtualKeyboardView mKeyboard;
    private View mLayerButton;
    private View mKeyboardSettingsButton;
    private boolean mKeyboardLayer = false;

    @Override
    protected void attachBaseContext(android.content.Context newBase) {
        super.attachBaseContext(LocaleHelper.wrap(newBase));
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        configureFullscreenWindow();

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(getColor(R.color.paper_nested));
        root.setClipChildren(false);
        root.setClipToPadding(false);

        store = AppSettingsStore.from(this);
        mHudOverlay = new HudOverlayView(this, store.raw(), new HudOverlayView.HudHost() {
            @Override public void sendKey(int action, int evdevCode) {}
            @Override public void sendTextInput(byte[] utf8) {}
            @Override public void sendMouseMotion(float dx, float dy) {}
            @Override public void sendMouseButton(int button, boolean pressed) {}
            @Override public void sendMouseScroll(int axis, float value) {}
            @Override public void toggleSystemKeyboard() {}
            @Override public void toggleVirtualKeyboard() {}

            @Override public void openSettings() {
                startActivity(new Intent(HudEditorActivity.this, SettingsActivity.class));
            }

            @Override public void onLayoutSaved() {}
            @Override public boolean isNativeReady() { return false; }

            @Override public void onEditModeExited() {
                finish();
            }
        });
        root.addView(mHudOverlay, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT,
                FrameLayout.LayoutParams.MATCH_PARENT));

        // The keyboard layer sits above the HUD but below the layer switch, and
        // is hidden until the user asks for it.
        mKeyboard = new VirtualKeyboardView(this);
        // The layout editor is the only place where the two halves of the
        // split keyboard may be dragged around.
        mKeyboard.setSplitDragEnabled(true);
        mKeyboard.setVisibility(View.GONE);
        root.addView(mKeyboard, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT));

        setContentView(root);
        hideSystemBars();

        // Enter edit mode only after the view is attached. This keeps the
        // editor toolbar and the first-use notice on the standalone canvas.
        mHudOverlay.post(() -> {
            if (mHudOverlay != null && !isFinishing()) {
                mHudOverlay.setEditMode(true);
                // The layer switch lives in the editor toolbar so it stays
                // reachable while the HUD widgets themselves are hidden.
                mLayerButton = mHudOverlay.addToolbarButton(
                        getString(R.string.keyboard_layer_to_keyboard),
                        mKeyboardLayer ? HudVectorIcons.ICON_KEYBOARD_OFF : HudVectorIcons.ICON_KEYBOARD,
                        () -> setKeyboardLayer(!mKeyboardLayer));
                mKeyboardSettingsButton = mHudOverlay.addToolbarButton(
                        getString(R.string.keyboard_layer_settings),
                        HudVectorIcons.ICON_SETTINGS,
                        this::showKeyboardSettings);
                updateLayerBar();
            }
        });
    }

    private void updateLayerBar() {
        if (mLayerButton != null && mHudOverlay != null) {
            mHudOverlay.updateToolbarButtonIcon(mLayerButton,
                    mKeyboardLayer ? HudVectorIcons.ICON_KEYBOARD_OFF : HudVectorIcons.ICON_KEYBOARD,
                    getString(mKeyboardLayer ? R.string.keyboard_layer_to_hud : R.string.keyboard_layer_to_keyboard));
        }
        if (mKeyboardSettingsButton != null) {
            mKeyboardSettingsButton.setVisibility(mKeyboardLayer ? View.VISIBLE : View.GONE);
        }
    }

    /**
     * Show exactly one floating layer. This mirrors the runtime rule that the
     * keyboard and the HUD are never visible together.
     */
    private void setKeyboardLayer(boolean keyboardLayer) {
        mKeyboardLayer = keyboardLayer;
        if (mKeyboard == null) return;
        if (keyboardLayer) {
            // The keyboard owns a second HUD layer: same widgets, own layout.
            mHudOverlay.setLayer(HudOverlayView.LAYER_KEYBOARD);
            mKeyboard.setVisibility(View.VISIBLE);
            mKeyboard.refreshKeyboardPreferences();
            positionKeyboard();
        } else {
            mKeyboard.setVisibility(View.GONE);
            mHudOverlay.setLayer(HudOverlayView.LAYER_HUD);
            mHudOverlay.rebuildActiveLayout();
        }
        updateLayerBar();
    }

    /**
     * Rotation is handled in place (the manifest declares the orientation /
     * screenSize config changes), so nothing recreates the views for us: the
     * keyboard layer has to be re-laid-out by hand. Its split-arc flag and its
     * saved floating position are both derived from the canvas size, so without
     * this the keyboard kept the previous orientation's size and off-screen
     * translation and the layer switch looked broken after rotating.
     */
    @Override
    public void onConfigurationChanged(android.content.res.Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        if (mKeyboard != null && mKeyboard.getVisibility() == View.VISIBLE) {
            mKeyboard.post(() -> {
                if (mKeyboard == null || mKeyboard.getVisibility() != View.VISIBLE) return;
                mKeyboard.refreshKeyboardPreferences();
                positionKeyboard();
            });
        }
        updateLayerBar();
    }

    /** Split-arc keyboards fill the screen; floating ones sit at their saved spot. */
    private void positionKeyboard() {
        if (mKeyboard == null) return;
        mKeyboard.updateScreenSize();
        ViewGroup.LayoutParams lp = mKeyboard.getLayoutParams();
        if (lp == null) return;
        if (mKeyboard.isSplitArcMode()) {
            lp.width = ViewGroup.LayoutParams.MATCH_PARENT;
            lp.height = ViewGroup.LayoutParams.MATCH_PARENT;
            mKeyboard.setLayoutParams(lp);
            mKeyboard.setTranslationX(0f);
            mKeyboard.setTranslationY(0f);
        } else {
            lp.width = ViewGroup.LayoutParams.WRAP_CONTENT;
            lp.height = ViewGroup.LayoutParams.WRAP_CONTENT;
            mKeyboard.setLayoutParams(lp);
            mKeyboard.post(() -> {
                if (mKeyboard != null && mKeyboard.getVisibility() == View.VISIBLE)
                    mKeyboard.setInitialPosition();
            });
        }
    }

    /**
     * Keyboard appearance / split / handedness / wings, styled with the shared
     * Editorial UI components so it matches SettingsActivity.
     */
    private void showKeyboardSettings() {
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        content.setPadding(dp(20), dp(18), dp(20), dp(16));

        View topRule = new View(this);
        LinearLayout.LayoutParams trLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(3));
        trLp.bottomMargin = dp(12);
        topRule.setBackgroundColor(getColor(R.color.violet));
        content.addView(topRule, trLp);

        TextView header = new TextView(this);
        header.setText(R.string.keyboard_layer_settings);
        header.setTextSize(18);
        header.setTypeface(Typeface.SERIF, Typeface.BOLD);
        header.setTextColor(getColor(R.color.ink));
        header.setPadding(0, 0, 0, dp(10));
        content.addView(header);

        EditorialUi.addSwitchRow(content, R.string.landscape_split_keyboard, null,
                store.getBoolean(AppSettingsStore.KEY_LANDSCAPE_SPLIT_ARC, true),
                (v, checked) -> {
                    store.putBoolean(AppSettingsStore.KEY_LANDSCAPE_SPLIT_ARC, checked);
                    onKeyboardStyleChanged();
                });

        EditorialUi.addSpinnerRow(content, R.string.keyboard_handedness, null,
                getResources().getStringArray(R.array.keyboard_handedness_options),
                "right".equals(store.getString(AppSettingsStore.KEY_KEYBOARD_HANDEDNESS, "left")) ? 1 : 0,
                new AdapterView.OnItemSelectedListener() {
                    @Override public void onItemSelected(AdapterView<?> p, View v, int pos, long id) {
                        store.putString(AppSettingsStore.KEY_KEYBOARD_HANDEDNESS, pos == 1 ? "right" : "left");
                        onKeyboardStyleChanged();
                    }
                    @Override public void onNothingSelected(AdapterView<?> p) {}
                });

        int themeSel = Math.max(VirtualKeyboardView.THEME_FILLED,
                Math.min(VirtualKeyboardView.THEME_TRANSPARENT_FULL,
                        store.getInt(AppSettingsStore.KEY_KEYBOARD_THEME, VirtualKeyboardView.THEME_FILLED)));
        EditorialUi.addSpinnerRow(content, R.string.keyboard_theme, null,
                getResources().getStringArray(R.array.keyboard_theme_options), themeSel,
                new AdapterView.OnItemSelectedListener() {
                    @Override public void onItemSelected(AdapterView<?> p, View v, int pos, long id) {
                        store.putInt(AppSettingsStore.KEY_KEYBOARD_THEME, pos);
                        onKeyboardStyleChanged();
                    }
                    @Override public void onNothingSelected(AdapterView<?> p) {}
                });

        EditorialUi.addPrefSwitchRow(content, store, R.string.keyboard_haptic_feedback, null,
                AppSettingsStore.KEY_HAPTIC_FEEDBACK, true);

        EditorialUi.addTextActionRow(content, R.string.customize_keyboard_wings, null,
                R.string.customize_keyboard_wings,
                v -> KeyboardWingsDialog.show(this, this::onKeyboardStyleChanged));
        EditorialUi.addSectionEndRule(content);

        ScrollView scroll = new ScrollView(this);
        scroll.addView(content);

        LinearLayout wrapper = new LinearLayout(this);
        wrapper.setOrientation(LinearLayout.VERTICAL);
        wrapper.addView(scroll, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        LinearLayout footer = new LinearLayout(this);
        footer.setOrientation(LinearLayout.HORIZONTAL);
        footer.setGravity(Gravity.END);
        footer.setPadding(dp(20), dp(8), dp(20), dp(16));
        Button done = EditorialUi.createCompactButton(this,
                getString(R.string.keyboard_wings_done), R.style.EditorialButtonPrimary);
        footer.addView(done);
        wrapper.addView(footer);

        AlertDialog dialog = EditorialUi.showDialog(this, wrapper, 520, 0);
        done.setOnClickListener(v -> dialog.dismiss());
    }

    /** Re-layout the visible keyboard after an appearance or layout change. */
    private void onKeyboardStyleChanged() {
        if (mKeyboard == null) return;
        mKeyboard.refreshKeyboardPreferences();
        positionKeyboard();
    }

    private int dp(int value) {
        return EditorialUi.dp(this, value);
    }

    private void configureFullscreenWindow() {
        Window window = getWindow();
        window.setFlags(WindowManager.LayoutParams.FLAG_FULLSCREEN,
                WindowManager.LayoutParams.FLAG_FULLSCREEN);
        int paperBg = getColor(R.color.paper_nested);
        window.setStatusBarColor(paperBg);
        window.setNavigationBarColor(paperBg);
        window.setNavigationBarDividerColor(paperBg);
        window.setDecorFitsSystemWindows(false);
        // hideSystemBars() deliberately runs after setContentView(): the
        // insets controller is reached through the DecorView, which does not
        // exist yet while onCreate() is still configuring the window.
    }

    private void hideSystemBars() {
        Window window = getWindow();
        // Touching the DecorView first also covers callers that arrive before
        // setContentView(), so this can never dereference a null DecorView.
        View decor = window.getDecorView();
        WindowInsetsController controller = window.getInsetsController();
        if (controller != null) {
            controller.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
            controller.setSystemBarsBehavior(
                    WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        } else {
            decor.setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                            | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                            | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                            | View.SYSTEM_UI_FLAG_LAYOUT_STABLE);
        }
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) hideSystemBars();
    }

    @Override
    public void onBackPressed() {
        // Back walks out of the keyboard layer first, then out of the editor.
        if (mKeyboardLayer) {
            setKeyboardLayer(false);
            return;
        }
        if (mHudOverlay != null && mHudOverlay.isEditMode()) {
            mHudOverlay.requestExit();
            return;
        }
        super.onBackPressed();
    }
}
