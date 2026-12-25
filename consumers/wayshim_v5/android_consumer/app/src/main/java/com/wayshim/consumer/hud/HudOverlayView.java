package com.wayshim.consumer.hud;

import com.wayshim.consumer.EditorialUi;
import com.wayshim.consumer.R;
import android.app.AlertDialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.res.Configuration;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.DashPathEffect;
import android.graphics.Insets;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.view.DisplayCutout;
import android.view.Gravity;
import android.view.LayoutInflater;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.graphics.drawable.GradientDrawable;
import android.widget.Toast;

import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

/**
 * Root Overlay View managing Execution Mode and Fullscreen HUD Editor Mode (PUBG/FreeFire style).
 * Handles separate Portrait/Landscape layouts, dynamic collision snapping, guidelines, and property inspector.
 */
public final class HudOverlayView extends FrameLayout implements IModifierProvider {

    public interface HudHost {
        void sendKey(int action, int evdevCode); // 0=down, 1=up
        void sendTextInput(byte[] utf8);
        void sendMouseMotion(float dx, float dy);
        void sendMouseButton(int button, boolean pressed);
        void sendMouseScroll(int axis, float value);
        void toggleVirtualKeyboard();
        void openSettings();
        default void pushClipboardToRemote() {}
        default void pullClipboardFromRemote() {}
        void onLayoutSaved();
        // True when the daemon socket is live and the native pipeline is
        // connected. False during editor-only mode when the daemon is offline.
        boolean isNativeReady();
        // Notified when the user finishes HUD edit mode (via [EXIT EDIT] or
        // back-press). The host can use this to clear transient flags that
        // were set when the editor was opened, so a stray daemon-down event
        // fired right after exit does not bounce the user out of the app.
        void onEditModeExited();
    }

    /* Shared with MainActivity / SettingsActivity / HudEditorActivity. Kept
     * here too so this view can read and write the profile on its own. */
    private static final String PREF_KEY_PROFILE = "hud_layout_profile_v2";
    private static final String PREF_KEY_USE_HUD = "use_hud_overlay";
    /** Long-pressing the KB key hides every HUD control but the KB key itself. */
    private static final String PREF_KEY_HUD_HIDDEN = "hud_hidden_mode";

    private final HudHost mHost;
    private final SharedPreferences mPrefs;
    private HudLayoutProfile mProfile;

    /** The main HUD layer, shown while the keyboard is hidden. */
    public static final int LAYER_HUD = 0;
    /** Second HUD layer, shown together with the virtual keyboard. */
    public static final int LAYER_KEYBOARD = 1;

    private int mLayer = LAYER_HUD;

    private boolean mIsEditMode = false;
    private boolean mHasUnsavedChanges = false;
    // Runtime "clean screen" mode: everything is hidden except the KB key, so
    // the way back is always on screen. Persisted across restarts.
    private boolean mHudHidden = false;
    private HudButton mSelectedButton = null;
    private View mSelectedView = null;
    // Group container currently highlighted as the drop target while a key is
    // dragged over it. Null when nothing is being hovered.
    private HudGroupView mDropTargetGroup = null;

    private final SnapGeometryEngine mSnapEngine;
    private boolean mSnapEnabled = true;
    private static final String PREF_KEY_LAYOUT_SLOT = "hud_layout_slot";
    private int mLayoutSlot = 0;
    private HudDraftingRenderer mDraftingRenderer;
    private final List<Float> mActiveVerticalGuides = new ArrayList<>();
    private final List<Float> mActiveHorizontalGuides = new ArrayList<>();
    // Self-edge guides (dragged button edges). Separated to draw with different color
    // from sibling guides (other buttons on screen).
    private final List<Float> mActiveSelfVerticalGuides = new ArrayList<>();
    private final List<Float> mActiveSelfHorizontalGuides = new ArrayList<>();
    private boolean mWasSnapped = false;

    // UI Sub-containers
    private FrameLayout mFloatingContainer;
    private LinearLayout mTopToolbar;
    private HudPropertyInspectorView mInspectorView;
    private HudButton mInspectorSessionButton;
    private HudButton mInspectorOriginalButton;
    private HudLayout mInspectorSessionLayout;
    private final java.util.List<HudButton> mInspectorDetachedChildren = new java.util.ArrayList<>();
    private final java.util.List<HudButton> mInspectorMovedButtons = new java.util.ArrayList<>();
    private final java.util.List<Integer> mInspectorMovedIndices = new java.util.ArrayList<>();
    private final java.util.Set<String> mInspectorInitialFloatingIds = new java.util.HashSet<>();

    /* ---- Layout lifecycle bookkeeping -----------------------------------
     * A rebuild removes and re-adds every widget view. Doing that from inside
     * a layout pass is fatal: the children get added *after* the measure phase
     * that would have sized them, and their requestLayout() cannot bubble past
     * the parents that still carry PFLAG_FORCE_LAYOUT, so no further traversal
     * is scheduled and the fresh views keep their 0x0 measured size.
     * That is the "HUD disappears / lands in the wrong place after rotating"
     * bug: onSizeChanged() is called mid-layout, and both the standalone
     * HudEditorActivity and the live desktop reach it on every rotation (and
     * on IME / freeform resizes).
     *
     * The bookkeeping below lets a pure geometry change reposition the views
     * that already exist, and defers a real rebuild to the next frame.
     */
    private boolean mRebuildPosted = false;
    // The layout object the currently attached child views were built from. A
    // different object means the children belong to the other orientation (or
    // layer) and have to be recreated rather than just moved.
    private HudLayout mBuiltLayout = null;
    private final Runnable mDeferredRebuild = new Runnable() {
        @Override public void run() {
            mRebuildPosted = false;
            rebuildActiveLayout();
        }
    };

    private int mInsetTop = 0;
    private int mInsetBottom = 0;
    private int mInsetLeft = 0;
    private int mInsetRight = 0;

    private float mTouchDownX;
    private float mTouchDownY;
    private float mInitialBtnLeft;
    private float mInitialBtnTop;

    private final HudActionDispatcher mActionDispatcher = new HudActionDispatcher();
    private final HudToolbarController mToolbarController = new HudToolbarController(new HudToolbarController.Host() {
        @Override public Context getContext() { return HudOverlayView.this.getContext(); }
        @Override public HudLayout getActiveLayout() { return HudOverlayView.this.getActiveLayout(); }
        @Override public int getLayoutSlot() { return mLayoutSlot; }
        @Override public boolean isEditMode() { return mIsEditMode; }
        @Override public boolean isSnapEnabled() { return mSnapEnabled; }
        @Override public void setSnapEnabled(boolean enabled) { mSnapEnabled = enabled; }
        @Override public void saveProfile() { HudOverlayView.this.saveProfile(); }
        @Override public void requestExit() { HudOverlayView.this.requestExit(); }
        @Override public void switchLayoutSlot(int slot) { HudOverlayView.this.switchLayoutSlot(slot); }
        @Override public void onLayoutModified(boolean clearSelection) {
            mHasUnsavedChanges = true;
            if (clearSelection) selectButton(null, null);
            rebuildActiveLayout();
        }
        @Override public void onWidgetAdded(HudButton b) {
            mHasUnsavedChanges = true;
            rebuildActiveLayout();
            selectButton(b, null);
        }
        @Override public void hideInspector() {
            if (mInspectorView != null) mInspectorView.setVisibility(GONE);
        }
    });

    /**
     * Action dispatch shared by plain key widgets and by the keys inside a
     * group container, so a child key behaves exactly like a free key.
     */
    private final HudFreeformButtonView.ButtonActionListener mKeyButtonListener =
            new HudFreeformButtonView.ButtonActionListener() {
        @Override
        public void onButtonPress(HudButton btn, boolean isDown) {
            if (btn == null || (mIsEditMode && isDown)) return;
            if (HudAction.TYPE_MODIFIER.equals(btn.action.type)) {
                if (isDown) mActionDispatcher.dispatch(HudOverlayView.this, mHost, btn.action,
                        mIsEditMode, HudOverlayView.this::toggleHudHidden, HudOverlayView.this::switchLayoutSlot);
            } else if (HudAction.TYPE_KEY.equals(btn.action.type)) {
                if (mHost != null && btn.action.code > 0) mHost.sendKey(isDown ? 0 : 1, btn.action.code);
            } else if (isDown) {
                dispatchHudAction(btn.action);
            }
        }
        @Override
        public void onPopupTrigger(HudButton btn) {
            if (!mIsEditMode && btn != null && btn.popupAction != null) {
                dispatchHudAction(btn.popupAction);
            }
        }
        @Override
        public void onButtonLongPress(HudButton btn) {
            if (mIsEditMode || btn == null) return;
            dispatchHudAction(btn.longPressAction);
        }
    };

    // ---- Widget callbacks -------------------------------------------------
    // None of these depends on the button being built, so they are created once
    // instead of once per layout rebuild.
    private final TrackpointNubView.MotionDispatcher mTrackpointDispatcher =
                new TrackpointNubView.MotionDispatcher() {
                    @Override
                    public void onPointerMove(float dx, float dy) {
                        if (!mIsEditMode && mHost != null) mHost.sendMouseMotion(dx, dy);
                    }
                    @Override
                    public void onPointerClick(int button) {
                        if (!mIsEditMode && mHost != null) {
                            int code = (button == 2) ? 0x111 : (button == 3 ? 0x112 : 0x110);
                            mHost.sendMouseButton(code, true);
                            postDelayed(() -> mHost.sendMouseButton(code, false), 50);
                        }
                    }
                    @Override
                    public void onPointerScroll(float dx, float dy) {
                        // The dispatchContinuousMotion() loop already multiplies
                        // the offset by trackpointSensitivity, so the deltas
                        // arrive scaled. We only need to translate them into
                        // vertical / horizontal wheel ticks. dx maps to
                        // horizontal scroll (axis 1), dy maps to vertical
                        // (axis 0). Sign is inverted so the nub feels like
                        // a real touchpad: drag up -> page scrolls up.
                        if (!mIsEditMode && mHost != null) {
                            if (Math.abs(dy) > 0.01f) mHost.sendMouseScroll(0, -dy);
                            if (Math.abs(dx) > 0.01f) mHost.sendMouseScroll(1, dx);
                        }
                    }
                };

    private final SuperGestureButtonView.GestureListener mSuperGestureListener =
                new SuperGestureButtonView.GestureListener() {
                    @Override
                    public void onSingleTap(HudButton btn) {
                        if (!mIsEditMode) dispatchHudAction(btn.action);
                    }
                    @Override
                    public void onLongPress(HudButton btn) {
                        if (!mIsEditMode) dispatchHudAction(btn.action);
                    }
                    @Override
                    public void onSwipe(HudButton btn, int direction) {
                        if (mIsEditMode) return;
                        if (direction == SuperGestureButtonView.DIR_LEFT) dispatchHudAction(btn.swipeLeftAction);
                        else if (direction == SuperGestureButtonView.DIR_RIGHT) dispatchHudAction(btn.swipeRightAction);
                        else if (direction == SuperGestureButtonView.DIR_UP) dispatchHudAction(btn.swipeUpAction);
                        else if (direction == SuperGestureButtonView.DIR_DOWN) dispatchHudAction(btn.swipeDownAction);
                    }
                };

    private final HudTouchpadView.TouchpadDispatcher mTouchpadDispatcher =
                new HudTouchpadView.TouchpadDispatcher() {
                    @Override
                    public void onPointerMove(float dx, float dy) {
                        if (!mIsEditMode && mHost != null) mHost.sendMouseMotion(dx, dy);
                    }
                    @Override
                    public void onPointerClick(int button) {
                        if (!mIsEditMode && mHost != null) {
                            int code = (button == 2) ? 0x111 : (button == 3 ? 0x112 : 0x110);
                            mHost.sendMouseButton(code, true);
                            postDelayed(() -> mHost.sendMouseButton(code, false), 50);
                        }
                    }
                    @Override
                    public void onPointerButton(int button, boolean pressed) {
                        if (!mIsEditMode && mHost != null) {
                            int code = (button == 2) ? 0x111 : (button == 3 ? 0x112 : 0x110);
                            mHost.sendMouseButton(code, pressed);
                        }
                    }
                    @Override
                    public void onPointerScroll(float dx, float dy) {
                        if (!mIsEditMode && mHost != null) {
                            if (Math.abs(dy) > 0.01f) mHost.sendMouseScroll(0, -dy);
                            if (Math.abs(dx) > 0.01f) mHost.sendMouseScroll(1, dx);
                        }
                    }
                };

    private final HudScrollBarView.ScrollDispatcher mScrollBarDispatcher =
                new HudScrollBarView.ScrollDispatcher() {
                    @Override
                    public void onPointerScroll(float dx, float dy) {
                        if (!mIsEditMode && mHost != null) {
                            if (Math.abs(dy) > 0.01f) mHost.sendMouseScroll(0, dy);
                            if (Math.abs(dx) > 0.01f) mHost.sendMouseScroll(1, dx);
                        }
                    }
                };

    public HudOverlayView(Context context, SharedPreferences prefs, HudHost host) {
        super(context);
        this.mPrefs = prefs;
        setVisibility(prefs.getBoolean(PREF_KEY_USE_HUD, true) ? VISIBLE : GONE);
        this.mHost = host;
        this.mSnapEngine = new SnapGeometryEngine(getResources().getDisplayMetrics().density);

        float density = getResources().getDisplayMetrics().density;
        this.mInsetTop = getSystemStatusBarHeight(context);
        this.mInsetBottom = getSystemNavigationBarHeight(context);

        mDraftingRenderer = new HudDraftingRenderer(density);

        setWillNotDraw(false);
        loadProfile();
        initViews();
    }

    public void loadProfile() {
        String json = mPrefs.getString(PREF_KEY_PROFILE, null);
        mProfile = HudLayoutProfile.fromJSON(json);
        if (mProfile == null) {
            mProfile = new HudLayoutProfile();
        }
        mHudHidden = mPrefs.getBoolean(PREF_KEY_HUD_HIDDEN, false);
        mLayoutSlot = Math.max(0, Math.min(2, mPrefs.getInt(PREF_KEY_LAYOUT_SLOT, 0)));
        if (mFloatingContainer != null) {
            rebuildActiveLayout();
        }
    }

    public boolean saveProfile() {
        try {
            mPrefs.edit().putString(PREF_KEY_PROFILE, mProfile.toJSON().toString()).apply();
            mHasUnsavedChanges = false;
            if (mHost != null) mHost.onLayoutSaved();
            EditorialUi.showToast(getContext(), R.string.hud_overlay_saved);
            return true;
        } catch (Exception e) {
            EditorialUi.showToast(getContext(), R.string.hud_overlay_save_error);
            return false;
        }
    }

    /**
     * Hide the HUD while retaining controls that can toggle it back on.
     */
    private void toggleHudHidden() {
        mHudHidden = !mHudHidden;
        mPrefs.edit().putBoolean(PREF_KEY_HUD_HIDDEN, mHudHidden).apply();
        selectButton(null, null);
        rebuildActiveLayout();
        EditorialUi.showToast(getContext(),
                mHudHidden ? R.string.hud_overlay_hidden_on : R.string.hud_overlay_hidden_off);
    }

    public boolean isEditMode() {
        return mIsEditMode;
    }

    public void cancelEditMode() {
        if (!mIsEditMode) return;
        mHasUnsavedChanges = false;
        // Reload saved profile from disk to discard all uncommitted in-memory edits
        loadProfile();
        selectButton(null, null);
        setEditMode(false);
        EditorialUi.showToast(getContext(), R.string.hud_overlay_changes_discarded);
    }

    public void requestExit() {
        if (!mIsEditMode) return;
        if (!mHasUnsavedChanges) {
            selectButton(null, null);
            setEditMode(false);
            return;
        }
        mInspectorView.setVisibility(GONE);
        Context ctx = getContext();
        View dialogView = LayoutInflater.from(ctx).inflate(R.layout.dialog_editorial_info, null);
        ((TextView) dialogView.findViewById(R.id.txt_dialog_title)).setText(R.string.hud_overlay_exit_title);
        ((TextView) dialogView.findViewById(R.id.txt_dialog_message)).setText(R.string.hud_overlay_exit_message);

        Button saveBtn = dialogView.findViewById(R.id.btn_dialog_primary);
        Button discardBtn = dialogView.findViewById(R.id.btn_dialog_secondary);
        saveBtn.setText(R.string.hud_overlay_save_and_exit);
        discardBtn.setVisibility(VISIBLE);
        discardBtn.setText(R.string.hud_overlay_discard);

        AlertDialog dialog = EditorialUi.showDialog(ctx, dialogView, 440, 0);
        dialog.setOnDismissListener(d -> {
            if (mIsEditMode && mSelectedButton != null) {
                mInspectorView.setVisibility(VISIBLE);
            }
        });
        saveBtn.setOnClickListener(v -> {
            dialog.dismiss();
            if (!saveProfile()) return;
            selectButton(null, null);
            setEditMode(false);
        });
        discardBtn.setOnClickListener(v -> {
            dialog.dismiss();
            cancelEditMode();
        });
    }

    public void setEditMode(boolean editMode) {
        this.mIsEditMode = editMode;
        if (editMode) {
            mHasUnsavedChanges = false;
            setVisibility(VISIBLE);
            updateToolbarMargins();
        }
        if (editMode && !mProfile.firstTimeNoticeShown) {
            showFirstTimeNoticeDialog();
        }
        mTopToolbar.setVisibility(editMode ? VISIBLE : GONE);
        if (!editMode) {
            selectButton(null, null);
            // Tell the host we are leaving the editor so it can clear the
            // editor-only flags. If we do not, a deferred-finish timer
            // armed for the editor path can fire after the user is already
            // back in the production view, killing the activity and
            // creating the "ghost tab" the user reported.
            if (mHost != null) mHost.onEditModeExited();
        }
        rebuildActiveLayout();
        invalidate();
    }

    private void showFirstTimeNoticeDialog() {
        HudDraftingRenderer.showFirstTimeNoticeDialog(getContext(), () -> {
            mProfile.firstTimeNoticeShown = true;
            saveProfile();
        });
    }

    /** Switches between the HUD layer and the keyboard layer. */
    public void setLayer(int layer) {
        if (mLayer == layer) return;
        mLayer = layer;
        selectButton(null, null);
        rebuildActiveLayout();
        invalidate();
    }

    public int getLayer() {
        return mLayer;
    }

    private boolean isKeyboardLayer() {
        return mLayer == LAYER_KEYBOARD;
    }

    public HudLayout getActiveLayout() {
        if (mProfile == null) {
            String json = mPrefs.getString(PREF_KEY_PROFILE, null);
            mProfile = HudLayoutProfile.fromJSON(json);
            if (mProfile == null) {
                mProfile = new HudLayoutProfile();
            }
        }
        int orientation = getResources().getConfiguration().orientation;
        boolean wantLandscape = orientation == Configuration.ORIENTATION_LANDSCAPE;
        return mProfile.getLayout(mLayoutSlot, wantLandscape, isKeyboardLayer());
    }

    private void switchLayoutSlot(int slot) {
        if (slot < 0 || slot > 2 || slot == mLayoutSlot) return;
        reset();
        selectButton(null, null);
        mLayoutSlot = slot;
        mPrefs.edit().putInt(PREF_KEY_LAYOUT_SLOT, slot).apply();
        rebuildActiveLayout();
        invalidate();
    }

    public static int getSystemStatusBarHeight(Context ctx) {
        int resId = ctx.getResources().getIdentifier("status_bar_height", "dimen", "android");
        int res = (resId > 0) ? ctx.getResources().getDimensionPixelSize(resId) : 0;
        return Math.max(res, Math.round(34 * ctx.getResources().getDisplayMetrics().density));
    }

    public static int getSystemNavigationBarHeight(Context ctx) {
        int resId = ctx.getResources().getIdentifier("navigation_bar_height", "dimen", "android");
        int res = (resId > 0) ? ctx.getResources().getDimensionPixelSize(resId) : 0;
        return Math.max(res, Math.round(20 * ctx.getResources().getDisplayMetrics().density));
    }

    public void applySystemInsets(WindowInsets insets) {
        if (insets != null) {
            Insets statusCutout = insets.getInsetsIgnoringVisibility(
                    WindowInsets.Type.statusBars() | WindowInsets.Type.displayCutout());
            Insets nav = insets.getInsetsIgnoringVisibility(
                    WindowInsets.Type.navigationBars());
            DisplayCutout cutout = insets.getDisplayCutout();
            int cutoutTop = cutout != null ? cutout.getSafeInsetTop() : 0;

            mInsetTop = Math.max(getSystemStatusBarHeight(getContext()), Math.max(statusCutout.top, cutoutTop));
            mInsetLeft = statusCutout.left;
            mInsetRight = statusCutout.right;
            mInsetBottom = Math.max(getSystemNavigationBarHeight(getContext()), nav.bottom);
            updateToolbarMargins();
            invalidate();
        }
    }

    @Override
    public WindowInsets onApplyWindowInsets(WindowInsets insets) {
        applySystemInsets(insets);
        return super.onApplyWindowInsets(insets);
    }

    private void updateToolbarMargins() {
        if (mTopToolbar != null) {
            FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) mTopToolbar.getLayoutParams();
            if (lp != null) {
                int orientation = getResources().getConfiguration().orientation;
                boolean isLandscape = (orientation == Configuration.ORIENTATION_LANDSCAPE);
                if (isLandscape) {
                    lp.width = ViewGroup.LayoutParams.WRAP_CONTENT;
                    lp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
                    lp.setMargins(0, Math.max(dp(8), mInsetTop), 0, 0);
                } else {
                    lp.width = ViewGroup.LayoutParams.WRAP_CONTENT;
                    lp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
                    int topMargin = Math.max(dp(36), mInsetTop + dp(6));
                    lp.setMargins(0, topMargin, 0, 0);
                }
                mTopToolbar.setLayoutParams(lp);
            }
            applyToolButtonLayoutParams();
        }
    }

    /**
     * Re-apply the per-button layout params of the editor toolbar.
     *
     * The cells are "weighted, equal width" in portrait and "wrap content" in
     * landscape. Those LinearLayout.LayoutParams are baked in when a button is
     * added, so after a rotation the bar kept the previous orientation's cell
     * sizing: in landscape the weighted cells collapsed to a thin sliver, and
     * in portrait the wrap-content cells overflowed the row and pushed the
     * trailing buttons (EXIT, the keyboard-layer switch) off screen.
     */
    private void applyToolButtonLayoutParams() {
        if (mTopToolbar == null) return;
        for (int i = 0; i < mTopToolbar.getChildCount(); i++) {
            View child = mTopToolbar.getChildAt(i);
            if (child == null) continue;
            ViewGroup.LayoutParams current = child.getLayoutParams();
            LinearLayout.LayoutParams next =
                    mToolbarController.createToolButtonLayoutParams(i > 0);
            if (current instanceof LinearLayout.LayoutParams) {
                LinearLayout.LayoutParams cur = (LinearLayout.LayoutParams) current;
                if (cur.width == next.width && cur.height == next.height
                        && cur.weight == next.weight
                        && cur.leftMargin == next.leftMargin
                        && cur.gravity == next.gravity) {
                    continue;
                }
            }
            child.setLayoutParams(next);
        }
    }

    /**
     * Everything the toolbar needs when the orientation changed: the bar's own
     * margins/size plus the cell sizing of its buttons.
     */
    private void applyToolbarLayoutParams() {
        updateToolbarMargins();
        applyToolButtonLayoutParams();
    }

    private void initViews() {
        removeAllViews();
        setClipChildren(false);
        setClipToPadding(false);

        mFloatingContainer = new FrameLayout(getContext());
        mFloatingContainer.setClipChildren(false);
        mFloatingContainer.setClipToPadding(false);
        addView(mFloatingContainer, new LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        // Top Toolbar (Visible only in Edit Mode)
        mTopToolbar = mToolbarController.createTopToolbar();
        mTopToolbar.setVisibility(GONE);
        FrameLayout.LayoutParams tbLp = new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT, Gravity.TOP | Gravity.CENTER_HORIZONTAL);
        addView(mTopToolbar, tbLp);
        updateToolbarMargins();

        // Property Inspector Panel (Floating, initially hidden)
        mInspectorView = new HudPropertyInspectorView(getContext(), new HudPropertyInspectorView.InspectorCallback() {
            @Override
            public void onModelChanged(HudButton button) {
                mHasUnsavedChanges = true;
                rebuildActiveLayout();
            }
            @Override
            public void onDeleteRequested(HudButton button) {
                mHasUnsavedChanges = true;
                getActiveLayout().floatingButtons.remove(button);
                selectButton(null, null);
                rebuildActiveLayout();
            }
            @Override
            public void onDuplicateRequested(HudButton button) {
                mHasUnsavedChanges = true;
                HudButton dup = button.duplicate();
                getActiveLayout().floatingButtons.add(dup);
                rebuildActiveLayout();
            }
            @Override
            public void onPickActionRequested(HudButton button, int targetSlot) {
                // Main, popup, long press and directional slots share a
                // single picker dialog. Temporarily hide the inspector view
                // while the modal picker is open to eliminate background clutter.
                mInspectorView.setVisibility(GONE);
                HudKeyPickerDialog.show(getContext(), (action, displayLabel) -> {
                    mHasUnsavedChanges = true;
                    switch (targetSlot) {
                        case 0:
                            button.action = action;
                            button.label = displayLabel;
                            break;
                        case 1:
                            button.popupAction = action;
                            if (action != null && !button.action.repeat) button.sendOnRelease = true;
                            break;
                        case 2:
                            button.setDirectionalAction(2, action);
                            break;
                        case 3:
                            button.setDirectionalAction(3, action);
                            break;
                        case 4:
                            button.setDirectionalAction(4, action);
                            break;
                        case 5:
                            button.setDirectionalAction(5, action);
                            break;
                        case 6:
                            button.longPressAction = action;
                            if (action != null && !button.action.repeat) button.sendOnRelease = true;
                            break;
                    }
                    mInspectorView.bindButton(button);
                    rebuildActiveLayout();
                }, () -> {
                    if (mSelectedButton != null) {
                        mInspectorView.setVisibility(VISIBLE);
                    }
                });
            }
            @Override
            public void onGroupAddKeyRequested(HudButton group) {
                if (group == null) return;
                mInspectorView.setVisibility(GONE);
                HudKeyPickerDialog.show(getContext(), (action, displayLabel) -> {
                    HudButton child = new HudButton();
                    child.widgetType = HudButton.WIDGET_STANDARD;
                    child.action = action;
                    child.label = displayLabel != null ? displayLabel : "";
                    child.widthDp = 44;
                    child.heightDp = 36;
                    child.cornerRadiusDp = 8;
                    group.children.add(child);
                    // Children are arranged automatically by HudGroupView; the
                    // container only has to be large enough for the new grid.
                    ensureGroupFits(group);
                    mHasUnsavedChanges = true;
                    mInspectorView.setVisibility(VISIBLE);
                    selectButton(group, null);
                    rebuildActiveLayout();
                    mInspectorView.bindButton(group);
                });
            }

            @Override
            public void onGroupAddExistingRequested(HudButton group) {
                if (group == null) return;
                showMoveIntoGroupChooser(group);
            }

            @Override
            public void onGroupChildDetachRequested(HudButton group, HudButton child) {
                if (group == null || child == null) return;
                if (!group.children.remove(child)) return;
                if (group == mInspectorSessionButton) mInspectorDetachedChildren.add(child);
                // Drop it back on the canvas just below-right of the group so it
                // does not end up hidden underneath its former container.
                child.posXPercent = Math.min(0.95f, group.posXPercent + 0.08f);
                child.posYPercent = Math.min(0.95f, group.posYPercent + 0.10f);
                getActiveLayout().floatingButtons.add(child);
                mHasUnsavedChanges = true;
                selectButton(group, null);
                rebuildActiveLayout();
                mInspectorView.bindButton(group);
                EditorialUi.showToast(getContext(), R.string.hud_group_detached);
            }

            @Override
            public void onGroupChildRebindRequested(HudButton group, HudButton child) {
                if (group == null || child == null) return;
                mInspectorView.setVisibility(GONE);
                HudKeyPickerDialog.show(getContext(), (action, displayLabel) -> {
                    child.action = action;
                    if (displayLabel != null) child.label = displayLabel;
                    mHasUnsavedChanges = true;
                    mInspectorView.setVisibility(VISIBLE);
                    bindGroupView(group);
                    mInspectorView.bindButton(group);
                });
            }

            @Override
            public void onGroupChildRemoveRequested(HudButton group, HudButton child) {
                if (group == null || child == null) return;
                group.children.remove(child);
                mHasUnsavedChanges = true;
                bindGroupView(group);
                mInspectorView.bindButton(group);
            }

            public void onCloseRequested() {
                selectButton(null, null);
            }

            @Override
            public void onCancelRequested() {
                cancelInspectorChanges();
            }
        });
        mInspectorView.setVisibility(GONE);
        addView(mInspectorView, new LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        rebuildActiveLayout();
    }

    private void showMoveIntoGroupChooser(HudButton group) {
        HudGroupHelper.showMoveIntoGroupChooser(getContext(), getActiveLayout(), group,
                picked -> moveWidgetIntoGroup(group, picked));
    }

    public void updateToolbarButtonIcon(View buttonView, String newIconId, String contentDescription) {
        HudToolbarController.updateToolbarButtonIcon(buttonView, newIconId, contentDescription);
    }

    public View addToolbarButton(CharSequence label, String iconId, Runnable onClick) {
        if (mTopToolbar == null) return null;
        return mToolbarController.addTool(mTopToolbar, label,
                iconId != null ? iconId : HudVectorIcons.ICON_KEYBOARD, true, onClick);
    }

    public boolean isControlAt(float x, float y) {
        if (getVisibility() != VISIBLE) return false;
        return findControlAt(this, x, y) != null;
    }

    private View findControlAt(ViewGroup parent, float x, float y) {
        for (int i = parent.getChildCount() - 1; i >= 0; i--) {
            View child = parent.getChildAt(i);
            if (child.getVisibility() != VISIBLE) continue;
            float lx = x - child.getX();
            float ly = y - child.getY();
            if (lx < 0f || ly < 0f || lx >= child.getWidth() || ly >= child.getHeight()) continue;
            if (child instanceof ViewGroup) {
                View inner = findControlAt((ViewGroup) child, lx, ly);
                if (inner != null) return inner;
                continue;
            }
            return child;
        }
        return null;
    }

    @Override
    protected void onConfigurationChanged(Configuration newConfig) {
        super.onConfigurationChanged(newConfig);
        if (!mIsEditMode) {
            scheduleRebuild();
        }
        // The toolbar switches between "full-width row of equal cells" in
        // portrait and "wrap-content, centred" in landscape, so its layout
        // parameters have to be recomputed for the new orientation once the new
        // size is known.
        post(() -> {
            applyToolbarLayoutParams();
            if (mSelectedButton != null) placeInspector(mSelectedButton);
            else if (mInspectorView != null) mInspectorView.adaptSize(getWidth(), getHeight());
        });
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        if (w <= 0 || h <= 0 || (w == oldw && h == oldh)) return;
        // Called from inside the layout pass. Touching the child list here is
        // what left every HUD widget at 0x0 (and therefore invisible) after a
        // rotation: the container had already been measured with the previous
        // children, so the freshly added ones were never measured and their
        // requestLayout() could not force another pass.
        if (getActiveLayout() != mBuiltLayout) {
            // A different layout object means the other orientation (or the
            // other layer): the children must be recreated. Do it after the
            // layout pass, never inside it.
            scheduleRebuild();
        } else {
            // Same layout, new canvas size (IME, freeform resize, a rotation
            // between two same-shaped windows): the existing children only
            // have to be moved to their new percentage positions.
            repositionExistingChildren();
        }
        invalidate();
    }

    /**
     * Move the already-attached widget views to their percentage positions for
     * the current canvas size. Safe to call at any point of the layout pass:
     * it never adds or removes children, so it cannot leave the container with
     * unmeasured views.
     */
    private void repositionExistingChildren() {
        if (mFloatingContainer == null) return;
        // The children were built from mBuiltLayout, which after a rotation is
        // still the *previous* orientation's layout. Use it, not the freshly
        // selected one: the percentages only exist for the layout the views
        // were actually created from.
        HudLayout layout = mBuiltLayout;
        if (layout == null) return;
        int pw = getWidth();
        int ph = getHeight();
        if (pw <= 0 || ph <= 0) return;
        int count = Math.min(mFloatingContainer.getChildCount(), layout.floatingButtons.size());
        float density = getResources().getDisplayMetrics().density;
        for (int i = 0; i < count; i++) {
            View child = mFloatingContainer.getChildAt(i);
            if (child == null) continue;
            HudButton model = layout.floatingButtons.get(i);
            int w = Math.round(model.widthDp * density);
            int h = Math.round(model.heightDp * density);
            ViewGroup.LayoutParams lp = child.getLayoutParams();
            if (lp != null && (lp.width != w || lp.height != h)) {
                lp.width = w;
                lp.height = h;
                child.setLayoutParams(lp);
            }
            child.setX(model.posXPercent * pw - w * 0.5f);
            child.setY(model.posYPercent * ph - h * 0.5f);
        }
    }

    /**
     * Recreate the widget views on the next frame. Used instead of calling
     * {@link #rebuildActiveLayout()} directly whenever the caller may be
     * inside a layout pass; the rebuild then happens with a clean layout state
     * so the new children are actually measured.
     */
    private void scheduleRebuild() {
        if (mRebuildPosted) return;
        mRebuildPosted = true;
        postOnAnimation(mDeferredRebuild);
    }

    private int mResizeMode = 0; // 0=none, 1=top-left, 2=bottom-right
    private float mResizeStartX, mResizeStartY;
    private int mInitialWidthDp, mInitialHeightDp;
    private float mInitialPosX, mInitialPosY;

    private float mTouchDownRawX, mTouchDownRawY;

    @Override
    public boolean onTouchEvent(MotionEvent event) {
        if (mIsEditMode) {
            // Exit preview on tap anywhere
            if (mInspectorView != null && mInspectorView.isPreviewing()) {
                if (event.getAction() == MotionEvent.ACTION_UP) {
                    mInspectorView.exitPreview();
                }
                return true;
            }

            float x = event.getX();
            float y = event.getY();
            float density = getResources().getDisplayMetrics().density;

            switch (event.getActionMasked()) {
                case MotionEvent.ACTION_DOWN:
                    mTouchDownRawX = event.getRawX();
                    mTouchDownRawY = event.getRawY();
                    mResizeMode = 0;
                    if (mSelectedView != null && mSelectedButton != null) {
                        float bw = mSelectedView.getWidth() > 0 ? mSelectedView.getWidth() : mSelectedButton.widthDp * density;
                        float bh = mSelectedView.getHeight() > 0 ? mSelectedView.getHeight() : mSelectedButton.heightDp * density;
                        float pad = 3f * density;
                        float left = mSelectedView.getX() - pad;
                        float top = mSelectedView.getY() - pad;
                        float right = mSelectedView.getX() + bw + pad;
                        float bottom = mSelectedView.getY() + bh + pad;
                        float hitR = 24f * density;

                        // Check Top-Left Anchor
                        if (Math.hypot(x - left, y - top) <= hitR) {
                            mResizeMode = 1;
                            mResizeStartX = x;
                            mResizeStartY = y;
                            mInitialWidthDp = mSelectedButton.widthDp;
                            mInitialHeightDp = mSelectedButton.heightDp;
                            mInitialPosX = mSelectedButton.posXPercent;
                            mInitialPosY = mSelectedButton.posYPercent;
                            return true;
                        }
                        // Check Bottom-Right Anchor
                        if (Math.hypot(x - right, y - bottom) <= hitR) {
                            mResizeMode = 2;
                            mResizeStartX = x;
                            mResizeStartY = y;
                            mInitialWidthDp = mSelectedButton.widthDp;
                            mInitialHeightDp = mSelectedButton.heightDp;
                            mInitialPosX = mSelectedButton.posXPercent;
                            mInitialPosY = mSelectedButton.posYPercent;
                            return true;
                        }
                    }
                    break;

                case MotionEvent.ACTION_MOVE:
                    if (mResizeMode != 0 && mSelectedButton != null && mSelectedView != null) {
                        float dx = (x - mResizeStartX) / density;
                        float dy = (y - mResizeStartY) / density;
                        int minSize = 25;
                        int maxSize = 400;

                        if (mResizeMode == 2) { // Bottom-Right
                            int newW = Math.max(minSize, Math.min(maxSize, Math.round(mInitialWidthDp + dx)));
                            int newH = Math.max(minSize, Math.min(maxSize, Math.round(mInitialHeightDp + dy)));
                            mSelectedButton.widthDp = newW;
                            mSelectedButton.heightDp = newH;
                            float deltaXPercent = (dx * density * 0.5f) / getWidth();
                            float deltaYPercent = (dy * density * 0.5f) / getHeight();
                            mSelectedButton.posXPercent = mInitialPosX + deltaXPercent;
                            mSelectedButton.posYPercent = mInitialPosY + deltaYPercent;
                        } else if (mResizeMode == 1) { // Top-Left
                            int newW = Math.max(minSize, Math.min(maxSize, Math.round(mInitialWidthDp - dx)));
                            int newH = Math.max(minSize, Math.min(maxSize, Math.round(mInitialHeightDp - dy)));
                            mSelectedButton.widthDp = newW;
                            mSelectedButton.heightDp = newH;
                            float deltaXPercent = (dx * density * 0.5f) / getWidth();
                            float deltaYPercent = (dy * density * 0.5f) / getHeight();
                            mSelectedButton.posXPercent = mInitialPosX + deltaXPercent;
                            mSelectedButton.posYPercent = mInitialPosY + deltaYPercent;
                        }
                        mSelectedView.getLayoutParams().width = Math.round(mSelectedButton.widthDp * density);
                        mSelectedView.getLayoutParams().height = Math.round(mSelectedButton.heightDp * density);
                        mSelectedView.requestLayout();
                        if (mInspectorView != null && mInspectorView.getVisibility() == VISIBLE) {
                            mInspectorView.bindButton(mSelectedButton);
                        }
                        invalidate();
                        return true;
                    }
                    break;

                case MotionEvent.ACTION_UP:
                    if (mResizeMode != 0) {
                        mResizeMode = 0;
                        mHasUnsavedChanges = true;
                        rebuildActiveLayout();
                        return true;
                    }
                    if (handleQuickActionClick(x, y)) {
                        return true;
                    }

                    // Empty canvas taps deselect only when the inspector is closed.
                    float upDx = event.getRawX() - mTouchDownRawX;
                    float upDy = event.getRawY() - mTouchDownRawY;
                    int touchSlop = ViewConfiguration.get(getContext()).getScaledTouchSlop();
                    if (upDx * upDx + upDy * upDy <= touchSlop * touchSlop
                            && (mInspectorView == null || mInspectorView.getVisibility() != VISIBLE)) {
                        selectButton(null, null);
                        return true;
                    }
                    break;
            }
            return true;
        }
        return super.onTouchEvent(event);
    }

    // ---- IModifierProvider: modifier latch ----

    @Override
    public boolean hasActiveModifier() {
        return mActionDispatcher.hasActiveModifier();
    }

    @Override
    public void sendKeyComboFromExternal(int evdevScancode) {
        mActionDispatcher.sendKeyComboFromExternal(mHost, evdevScancode);
    }

    @Override
    public void reset() {
        mActionDispatcher.reset(mHost);
    }

    public void rebuildActiveLayout() {
        if (mFloatingContainer == null) return;
        // Belt and braces: a rebuild removes and re-adds children, which must
        // never happen while this view is measuring/laying out -- the fresh
        // children would never be measured (0x0, i.e. invisible). Every caller
        // is expected to use scheduleRebuild() in that situation, but deferring
        // here means a future caller cannot reintroduce the bug.
        if (isInLayout()) {
            scheduleRebuild();
            return;
        }
        mFloatingContainer.removeAllViews();
        HudLayout layout = getActiveLayout();
        if (mHudHidden && !mIsEditMode && !isKeyboardLayer()) {
            boolean hasRestore = false;
            for (HudButton button : layout.floatingButtons) {
                if (button.canToggleHudVisibility()) { hasRestore = true; break; }
            }
            // A layout or orientation switch must never strand the user without a restore control.
            if (!hasRestore) {
                mHudHidden = false;
                mPrefs.edit().putBoolean(PREF_KEY_HUD_HIDDEN, false).apply();
            }
        }
        mBuiltLayout = layout;
        // A rebuild supersedes any rebuild that was already queued: this call
        // is about to recreate the very views that one would have touched.
        mRebuildPosted = false;
        removeCallbacks(mDeferredRebuild);

        for (HudButton b : layout.floatingButtons) {
            View widgetView;
            if (HudButton.WIDGET_TRACKPOINT.equals(b.widgetType)) {
                widgetView = new TrackpointNubView(getContext(), b, mTrackpointDispatcher);
                ((TrackpointNubView) widgetView).setInEditMode(mIsEditMode);
            } else if (HudButton.WIDGET_SUPER_GESTURE.equals(b.widgetType)) {
                widgetView = new SuperGestureButtonView(getContext(), b, mSuperGestureListener);
                ((SuperGestureButtonView) widgetView).setInEditMode(mIsEditMode);
            } else if (HudButton.WIDGET_TOUCHPAD.equals(b.widgetType)) {
                widgetView = new HudTouchpadView(getContext(), b, mTouchpadDispatcher);
                ((HudTouchpadView) widgetView).setInEditMode(mIsEditMode);
            } else if (HudButton.WIDGET_SCROLLBAR.equals(b.widgetType)) {
                widgetView = new HudScrollBarView(getContext(), b, mScrollBarDispatcher);
                ((HudScrollBarView) widgetView).setInEditMode(mIsEditMode);
            } else if (HudButton.WIDGET_DPAD.equals(b.widgetType)) {
                HudDpadInput input = new HudDpadInput((keyAction, code) -> {
                    if (mHost != null) mHost.sendKey(keyAction, code);
                });
                widgetView = new HudDpadView(getContext(), b, (direction, pressed) -> {
                    if (mIsEditMode && pressed) return;
                    int slot;
                    switch (direction) {
                        case HudDpadView.DIR_UP: slot = 4; break;
                        case HudDpadView.DIR_DOWN: slot = 5; break;
                        case HudDpadView.DIR_LEFT: slot = 2; break;
                        case HudDpadView.DIR_RIGHT: slot = 3; break;
                        default: return;
                    }
                    HudAction action = b.directionalAction(slot);
                    input.update(direction, action, pressed);
                    if (pressed && action != null && !HudDpadInput.isHeldAction(action))
                        dispatchHudAction(action);
                });
                ((HudDpadView) widgetView).setInEditMode(mIsEditMode);
            } else if (HudButton.WIDGET_GROUP.equals(b.widgetType)) {
                HudGroupView groupView = new HudGroupView(getContext(), b, mKeyButtonListener);
                groupView.setInEditMode(mIsEditMode);
                widgetView = groupView;
            } else {
                HudFreeformButtonView keyView = new HudFreeformButtonView(
                        getContext(), b, mKeyButtonListener);
                keyView.setInEditMode(mIsEditMode);
                widgetView = keyView;
            }

            if (b == mSelectedButton) {
                mSelectedView = widgetView;
            }
            // Keep controls that can restore the HUD. Editing shows everything.
            if (mHudHidden && !mIsEditMode && !isKeyboardLayer()) {
                if (b.canToggleHudVisibility()) {
                    widgetView.setAlpha(0.6f);
                } else {
                    widgetView.setVisibility(GONE);
                }
            }
            attachTouchAndLayout(widgetView, b);
            mFloatingContainer.addView(widgetView);
        }
        invalidate();
    }

    /** Re-render a group's children after the model changed. */
    private void bindGroupView(HudButton group) {
        if (mFloatingContainer == null || group == null) return;
        for (int i = 0; i < mFloatingContainer.getChildCount(); i++) {
            View child = mFloatingContainer.getChildAt(i);
            if (child instanceof HudGroupView) {
                HudGroupView gv = (HudGroupView) child;
                if (gv.getModel() == group) {
                    gv.rebuildChildren();
                    return;
                }
            }
        }
        rebuildActiveLayout();
    }

    private void attachTouchAndLayout(View view, HudButton model) {
        float density = getResources().getDisplayMetrics().density;
        int w = Math.round(model.widthDp * density);
        int h = Math.round(model.heightDp * density);

        view.setLayoutParams(new LayoutParams(w, h));
        int curPw = getWidth();
        int curPh = getHeight();
        boolean isLandscape = getResources().getConfiguration().orientation == Configuration.ORIENTATION_LANDSCAPE;
        boolean dimensionsMatchOrientation = (isLandscape && curPw >= curPh) || (!isLandscape && curPw <= curPh);

        if (curPw > 0 && curPh > 0 && dimensionsMatchOrientation) {
            view.setX(model.posXPercent * curPw - w * 0.5f);
            view.setY(model.posYPercent * curPh - h * 0.5f);
        } else {
            post(() -> {
                int pw = getWidth();
                int ph = getHeight();
                if (pw > 0 && ph > 0) {
                    view.setX(model.posXPercent * pw - w * 0.5f);
                    view.setY(model.posYPercent * ph - h * 0.5f);
                }
            });
        }

        final boolean[] dragging = {false};
        final int touchSlop = ViewConfiguration.get(getContext()).getScaledTouchSlop();
        view.setOnTouchListener((v, event) -> {
            if (!mIsEditMode) return false;

            float rawX = event.getRawX();
            float rawY = event.getRawY();

            switch (event.getActionMasked()) {
                case MotionEvent.ACTION_DOWN: {
                    dragging[0] = false;
                    // Raise the dragged widget above its siblings. translationZ
                    // changes drawing order without touching the child index,
                    // which getSiblingBounds() relies on.
                    view.setTranslationZ(dp(12));
                    mTouchDownX = rawX;
                    mTouchDownY = rawY;
                    // Recompute initial position from the percentage model every
                    // time the user starts dragging. View.getX() can be stale
                    // after orientation changes or after rebuildActiveLayout
                    // queued a post() that has not run yet, so trusting the
                    // model is the only way to keep the view and the touch
                    // delta in lock-step.
                    int parentW = getWidth();
                    int parentH = getHeight();
                    if (parentW > 0 && parentH > 0) {
                        mInitialBtnLeft = model.posXPercent * parentW - view.getWidth() * 0.5f;
                        mInitialBtnTop = model.posYPercent * parentH - view.getHeight() * 0.5f;
                        // Snap the view itself to the recomputed position so
                        // that subsequent getX()/getY() calls also return this
                        // value (the system View.setX() is a no-op when the
                        // new value is identical to the current one).
                        view.setX(mInitialBtnLeft);
                        view.setY(mInitialBtnTop);
                    } else {
                        mInitialBtnLeft = view.getX();
                        mInitialBtnTop = view.getY();
                    }
                    clearGuides();
                    mWasSnapped = false;
                    invalidate();
                    return true;
                }

                case MotionEvent.ACTION_MOVE: {
                    if (!dragging[0]) {
                        float dx = rawX - mTouchDownX;
                        float dy = rawY - mTouchDownY;
                        if (dx * dx + dy * dy <= touchSlop * touchSlop) return true;
                        dragging[0] = true;
                    }
                    mHasUnsavedChanges = true;
                    float targetX = mInitialBtnLeft + (rawX - mTouchDownX);
                    float targetY = mInitialBtnTop + (rawY - mTouchDownY);
                    float snappedX = targetX;
                    float snappedY = targetY;

                    clearGuides();

                    // Keys can be dropped into a group container: highlight the
                    // container under the finger and suspend magnetic snapping
                    // while hovering it, so the drop aim wins over alignment.
                    if (canJoinGroup(model)) {
                        setDropTargetGroup(findGroupUnder(targetX, targetY,
                                view.getWidth(), view.getHeight()));
                    }

                    if (mDropTargetGroup == null && mSnapEnabled) {
                        RectF candidate = new RectF(targetX, targetY,
                                targetX + view.getWidth(), targetY + view.getHeight());
                        List<RectF> siblings = getSiblingBounds(model);
                        float dockTop = getHeight();
                        SnapGeometryEngine.SnapResult snap = mSnapEngine.computeSnap(
                                candidate, siblings, getWidth(), getHeight(), dockTop);

                        snappedX = snap.snappedX;
                        snappedY = snap.snappedY;

                        // Only draw exact alignment guidelines (Zalith Launcher style)
                        mActiveVerticalGuides.addAll(snap.verticalGuidelines);
                        mActiveHorizontalGuides.addAll(snap.horizontalGuidelines);

                        // Crisp haptic feedback on magnetic latch
                        boolean isSnapped = snap.hasSnapX || snap.hasSnapY;
                        if (isSnapped && !mWasSnapped) {
                            view.performHapticFeedback(android.view.HapticFeedbackConstants.CLOCK_TICK);
                        }
                        mWasSnapped = isSnapped;
                    }

                    view.setX(snappedX);
                    view.setY(snappedY);

                    model.posXPercent = (snappedX + view.getWidth() * 0.5f) / getWidth();
                    model.posYPercent = (snappedY + view.getHeight() * 0.5f) / getHeight();
                    invalidate();
                    return true;
                }

                case MotionEvent.ACTION_UP: {
                    view.setTranslationZ(0);
                    HudGroupView target = mDropTargetGroup;
                    setDropTargetGroup(null);
                    clearGuides();
                    mWasSnapped = false;
                    invalidate();
                    if (target != null) {
                        view.performHapticFeedback(android.view.HapticFeedbackConstants.CONFIRM);
                        moveWidgetIntoGroup(target.getModel(), model);
                    } else if (!dragging[0]) {
                        float dx = rawX - mTouchDownX;
                        float dy = rawY - mTouchDownY;
                        if (dx * dx + dy * dy <= touchSlop * touchSlop) selectButton(model, view);
                    }
                    return true;
                }

                case MotionEvent.ACTION_CANCEL: {
                    view.setTranslationZ(0);
                    setDropTargetGroup(null);
                    clearGuides();
                    mWasSnapped = false;
                    invalidate();
                    return true;
                }
            }
            return false;
        });
    }

    private void showItemChooser(int titleRes, CharSequence[] items,
                                 java.util.function.IntConsumer onPick) {
        mInspectorView.setVisibility(GONE);
        EditorialUi.showListDialog(getContext(), titleRes, items, -1, which -> {
            onPick.accept(which);
            if (mSelectedButton != null) mInspectorView.setVisibility(VISIBLE);
        });
    }

    private void clearGuides() {
        mActiveVerticalGuides.clear();
        mActiveHorizontalGuides.clear();
        mActiveSelfVerticalGuides.clear();
        mActiveSelfHorizontalGuides.clear();
    }

    private static boolean canJoinGroup(HudButton model) {
        return HudGroupHelper.canJoinGroup(model);
    }

    private HudGroupView findGroupUnder(float left, float top, int width, int height) {
        return HudGroupHelper.findGroupUnder(mFloatingContainer, left, top, width, height);
    }

    private void setDropTargetGroup(HudGroupView target) {
        if (mDropTargetGroup == target) return;
        if (mDropTargetGroup != null) mDropTargetGroup.setDropTarget(false);
        mDropTargetGroup = target;
        if (target != null) target.setDropTarget(true);
    }

    /** Move a standalone key widget into a group container. */
    private void moveWidgetIntoGroup(HudButton group, HudButton widget) {
        if (group == null || widget == null || group == widget) return;
        if (!HudButton.WIDGET_GROUP.equals(group.widgetType)) return;
        if (!HudButton.WIDGET_STANDARD.equals(widget.widgetType)) return;
        HudLayout layout = getActiveLayout();
        if (group == mInspectorSessionButton && layout == mInspectorSessionLayout
                && mInspectorInitialFloatingIds.remove(widget.id)) {
            int index = layout.floatingButtons.indexOf(widget);
            if (index >= 0) {
                HudButton original = copyForInspector(widget);
                if (original != null) {
                    mInspectorMovedButtons.add(original);
                    mInspectorMovedIndices.add(index);
                }
            }
        }
        if (!layout.floatingButtons.remove(widget)) return;
        group.children.add(widget);
        HudGroupHelper.ensureGroupFits(group);
        mHasUnsavedChanges = true;
        if (mSelectedButton == widget) selectButton(null, null);
        else if (mSelectedButton == group) mInspectorView.bindButton(group);
        rebuildActiveLayout();
        EditorialUi.showToast(getContext(), R.string.hud_group_moved_in);
    }

    private void ensureGroupFits(HudButton group) {
        HudGroupHelper.ensureGroupFits(group);
    }

    private List<RectF> getSiblingBounds(HudButton exclude) {
        return HudGroupHelper.getSiblingBounds(mFloatingContainer, getActiveLayout(), exclude);
    }

    private void selectButton(HudButton b, View v) {
        if (mInspectorView != null && mInspectorView.getVisibility() == VISIBLE
                && b != mInspectorSessionButton) {
            beginInspectorSession(b);
        }
        this.mSelectedButton = b;
        this.mSelectedView = v;
        // Do not auto popup inspector on select to avoid obscuring controls!
        // Only update inspector if it is already open.
        if (mInspectorView != null && mInspectorView.getVisibility() == VISIBLE) {
            mInspectorView.bindButton(b);
            if (b != null) {
                post(() -> placeInspector(b));
            }
        }
        invalidate();
    }

    private static HudButton copyForInspector(HudButton button) {
        if (button == null) return null;
        try {
            return HudButton.fromJSON(button.toJSON());
        } catch (org.json.JSONException e) {
            return null;
        }
    }

    private void beginInspectorSession(HudButton button) {
        mInspectorSessionButton = button;
        mInspectorOriginalButton = copyForInspector(button);
        mInspectorSessionLayout = button != null ? getActiveLayout() : null;
        mInspectorDetachedChildren.clear();
        mInspectorMovedButtons.clear();
        mInspectorMovedIndices.clear();
        mInspectorInitialFloatingIds.clear();
        if (mInspectorSessionLayout != null) {
            for (HudButton floating : mInspectorSessionLayout.floatingButtons) {
                mInspectorInitialFloatingIds.add(floating.id);
            }
        }
    }

    private void cancelInspectorChanges() {
        HudLayout layout = mInspectorSessionLayout;
        if (layout != null && mInspectorOriginalButton != null) {
            int index = layout.floatingButtons.indexOf(mInspectorSessionButton);
            if (index >= 0) {
                boolean changed = !mInspectorDetachedChildren.isEmpty() || !mInspectorMovedButtons.isEmpty();
                try {
                    changed |= !mInspectorSessionButton.toJSON().toString()
                            .equals(mInspectorOriginalButton.toJSON().toString());
                } catch (org.json.JSONException e) {
                    changed = true;
                }
                layout.floatingButtons.set(index, mInspectorOriginalButton);
                layout.floatingButtons.removeAll(mInspectorDetachedChildren);
                for (int i = mInspectorMovedButtons.size() - 1; i >= 0; i--) {
                    HudButton original = mInspectorMovedButtons.get(i);
                    for (int j = layout.floatingButtons.size() - 1; j >= 0; j--) {
                        if (original.id.equals(layout.floatingButtons.get(j).id)) {
                            layout.floatingButtons.remove(j);
                        }
                    }
                    int originalIndex = Math.min(mInspectorMovedIndices.get(i), layout.floatingButtons.size());
                    layout.floatingButtons.add(originalIndex, original);
                }
                if (changed) mHasUnsavedChanges = true;
            }
        }
        selectButton(null, null);
        beginInspectorSession(null);
        rebuildActiveLayout();
    }

    /**
     * Park the property inspector in the corner diagonally opposite the widget
     * being edited, clamped so it is always fully on screen. Also used after a
     * rotation: the panel used to keep the translation it had for the previous
     * canvas size and ended up outside the window.
     */
    private void placeInspector(HudButton b) {
        if (b == null || mInspectorView == null) return;
        if (mInspectorView.getVisibility() != VISIBLE) return;
        int pw = getWidth();
        int ph = getHeight();
        if (pw <= 0 || ph <= 0) return;
        mInspectorView.adaptSize(pw, ph);
        int iw = mInspectorView.getWidth() > 0 ? mInspectorView.getWidth() : dp(pw > ph ? 460 : 340);
        int ih = mInspectorView.getHeight() > 0 ? mInspectorView.getHeight() : dp(pw > ph ? 280 : 380);
        float targetX = (pw - iw) * 0.5f;
        float targetY = (ph - ih) * 0.5f;
        targetX = Math.max(dp(8) + mInsetLeft, Math.min(pw - iw - dp(8) - mInsetRight, targetX));
        targetY = Math.max(dp(44) + mInsetTop, Math.min(ph - ih - dp(8) - mInsetBottom, targetY));
        mInspectorView.setTranslationX(Math.max(0f, targetX));
        mInspectorView.setTranslationY(Math.max(0f, targetY));
    }

    private boolean handleQuickActionClick(float x, float y) {
        if (mSelectedView == null || mSelectedButton == null) return false;
        float density = getResources().getDisplayMetrics().density;
        float bw = mSelectedView.getWidth();
        float bh = mSelectedView.getHeight();
        if (bw <= 0 || bh <= 0) {
            bw = mSelectedButton.widthDp * density;
            bh = mSelectedButton.heightDp * density;
        }
        float pad = 3f * density;
        float left = mSelectedView.getX() - pad;
        float right = mSelectedView.getX() + bw + pad;
        float bottom = mSelectedView.getY() + bh + pad;
        float pillH = 22f * density;
        float pillW = 46f * density;
        float pillY = bottom + 8f * density;
        float gap = 8f * density;
        float centerX = (left + right) * 0.5f;
        float p2 = centerX - pillW * 0.5f;
        float p1 = p2 - gap - pillW;
        float p3 = p2 + pillW + gap;

        if (y >= pillY - 6f * density && y <= pillY + pillH + 6f * density) {
            if (x >= p1 && x <= p1 + pillW) {
                // Click "Custom"
                performHapticFeedback(android.view.HapticFeedbackConstants.VIRTUAL_KEY);
                if (mInspectorView != null) {
                    if (mInspectorSessionButton != mSelectedButton) beginInspectorSession(mSelectedButton);
                    mInspectorView.bindButton(mSelectedButton);
                    mInspectorView.setVisibility(VISIBLE);
                    placeInspector(mSelectedButton);
                }
                return true;
            } else if (x >= p2 && x <= p2 + pillW) {
                // Click "Copy"
                performHapticFeedback(android.view.HapticFeedbackConstants.CONFIRM);
                HudButton duplicate = mSelectedButton.duplicate();
                duplicate.posXPercent = Math.min(0.95f, duplicate.posXPercent + 0.05f);
                duplicate.posYPercent = Math.min(0.95f, duplicate.posYPercent + 0.05f);
                getActiveLayout().floatingButtons.add(duplicate);
                mHasUnsavedChanges = true;
                rebuildActiveLayout();
                selectButton(duplicate, null);
                EditorialUi.showToast(getContext(), R.string.hud_editor_duplicated);
                return true;
            } else if (x >= p3 && x <= p3 + pillW) {
                // Click "Delete"
                performHapticFeedback(android.view.HapticFeedbackConstants.REJECT);
                getActiveLayout().floatingButtons.remove(mSelectedButton);
                mHasUnsavedChanges = true;
                selectButton(null, null);
                rebuildActiveLayout();
                EditorialUi.showToast(getContext(), R.string.hud_editor_deleted);
                return true;
            }
        }
        return false;
    }

    @Override
    protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        if (mIsEditMode && mDraftingRenderer != null) {
            float density = getResources().getDisplayMetrics().density;
            mDraftingRenderer.drawEditOverlay(
                    canvas, getWidth(), getHeight(), density,
                    mActiveVerticalGuides, mActiveHorizontalGuides,
                    mActiveSelfVerticalGuides, mActiveSelfHorizontalGuides,
                    mSelectedView, mSelectedButton);
        }
    }

    private void dispatchHudAction(HudAction action) {
        mActionDispatcher.dispatch(this, mHost, action, mIsEditMode,
                this::toggleHudHidden, this::switchLayoutSlot);
    }

    private int dp(int val) {
        return EditorialUi.dp(getContext(), val);
    }
}
