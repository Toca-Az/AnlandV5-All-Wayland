package com.wayshim.consumer;

import android.animation.Animator;
import android.animation.AnimatorListenerAdapter;
import android.animation.ValueAnimator;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.res.Configuration;
import android.content.res.Resources;
import android.graphics.Canvas;
import android.graphics.RectF;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.util.SparseArray;
import android.view.HapticFeedbackConstants;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewParent;
import android.view.animation.AccelerateInterpolator;
import android.view.animation.DecelerateInterpolator;

import com.wayshim.consumer.hud.HudAction;

import java.util.ArrayList;
import java.util.List;
import java.util.Map;

/**
 * Virtual Keyboard supporting:
 *   1. Portrait Floating QWERTY Keyboard (movable via drag handle).
 *   2. Landscape Ergonomic Split Arc Keyboard (concentric dual-thumb radial layout).
 *   3. Long-press numbers on top row (Q->1, W->2 ... P->0) with corner subscripts.
 *   4. Dual bottom Space Bars with cursor swipe.
 *   5. Customizable Top Wings.
 *   6. Dedicated ?123 and =\< symbol layers.
 */
public class VirtualKeyboardView extends View {

    private static final String TAG = "VirtualKeyboard";
    private static final String PREFS_NAME = "wayshim_settings";
    public static final String KEY_LANDSCAPE_SPLIT_ARC = "landscape_split_arc";
    private static final String KEY_SPLIT_LEFT_X = "keyboard_split_left_x_pct";
    private static final String KEY_SPLIT_LEFT_Y = "keyboard_split_left_y_pct";
    private static final String KEY_SPLIT_RIGHT_X = "keyboard_split_right_x_pct";
    private static final String KEY_SPLIT_RIGHT_Y = "keyboard_split_right_y_pct";
    public static final String KEY_SPLIT_ARC_TOP_WINGS = "split_arc_top_wings";

    public static final String KEY_HAPTIC_FEEDBACK = "haptic_feedback_enabled";
    public static final String KEY_KEYBOARD_HANDEDNESS = "keyboard_handedness";
    public static final String KEY_KEYBOARD_THEME = "keyboard_theme";

    public static final int THEME_FILLED = 0;
    public static final int THEME_BORDER_ONLY = 1;
    public static final int THEME_TRANSPARENT_FULL = 2;

    private static final int CAPS_OFF = 0;
    private static final int CAPS_ONCE = 1;
    private static final int CAPS_LOCK = 2;
    private static final long CAPS_DOUBLE_TAP_MS = 350L;
    private static final long WING_REPEAT_INITIAL_DELAY_MS = 320L;
    private static final long WING_REPEAT_INTERVAL_MS = 60L;

    // ---------- Keyboard State ----------
    private boolean leftShiftOn = false;
    private boolean leftCtrlOn = false;
    private boolean leftAltOn = false;
    private boolean leftMetaOn = false;
    private int mCapsState = CAPS_OFF;
    private long mLastCapsTapTime = 0L;
    private boolean symbolLayerActive = false;
    private int mSymbolLayer = 0;
    private boolean mAutoReturnToAbcOnSpace = false;

    // Package-private key collections & special keys shared with LayoutHelper / Renderer
    final List<VirtualKeyboardKey> keys = new ArrayList<>();
    final List<VirtualKeyboardKey> mArcKeys = new ArrayList<>();
    final List<VirtualKeyboardKey> mWingKeys = new ArrayList<>();
    VirtualKeyboardKey mLeftSpaceKey;
    VirtualKeyboardKey mRightSpaceKey;
    VirtualKeyboardKey mCommaKey;
    VirtualKeyboardKey mPeriodKey;
    VirtualKeyboardKey mMinusKey;
    VirtualKeyboardKey mCapsKey;
    VirtualKeyboardKey mEnterKey;
    VirtualKeyboardKey mBkspKey;
    VirtualKeyboardKey mSymbolToggleKey;
    VirtualKeyboardKey mCornerDismissKey;
    VirtualKeyboardKey mTouchScrollPadKey;

    float mSplitLeftPctX = 0f, mSplitLeftPctY = 0f;
    float mSplitRightPctX = 0f, mSplitRightPctY = 0f;
    private boolean mSplitDragEnabled = false;
    private boolean mSplitDragActive = false;
    private boolean mSplitDragRight = false;
    private float mSplitDragStartX = 0f, mSplitDragStartY = 0f;
    private float mSplitDragStartPctX = 0f, mSplitDragStartPctY = 0f;
    final RectF mLeftClusterRect = new RectF();
    final RectF mRightClusterRect = new RectF();
    private final RectF mClusterTmp = new RectF();

    private boolean mIsTouchScrolling = false;
    private int mTouchScrollPointerId = -1;
    private float mTouchScrollLastY = 0f;

    private boolean mSpaceSwipeActive = false;
    private float mSpaceDragStartX = 0f;
    private float mSpaceLastMoveX = 0f;

    public interface OnDismissListener {
        void onDismiss();
    }

    public interface OnKeyEventListener {
        void onKeyDown(int scanCode);
        void onKeyUp(int scanCode);
        void onTextInput(String text);
        void onScroll(float dy);
        default void onClipboardPush() {}
        default void onClipboardPull() {}
    }

    private OnDismissListener mDismissListener;
    private final SparseArray<VirtualKeyboardKey> activePointers = new SparseArray<>();
    private float lastRawX, lastRawY;
    private boolean isDragging = false;
    private final int dragHandleHeight;

    private int screenWidth, screenHeight;
    private OnKeyEventListener listener;

    private boolean mIsSplitArcMode = false;
    private float mAnimProgress = 1.0f;
    private ValueAnimator mAnimator = null;

    private final Handler mLongPressHandler = new Handler(Looper.getMainLooper());
    private VirtualKeyboardKey mPendingLongPressKey = null;
    private Runnable mWingRepeatRunnable;

    private final VirtualKeyboardRenderer mRenderer = new VirtualKeyboardRenderer();
    private int keyHeight;
    private final int padding = 4;

    public VirtualKeyboardView(Context context) {
        super(context);
        dragHandleHeight = dpToPx(20);
        updateScreenSize();
        initKeys();
        setFocusable(true);
        setFocusableInTouchMode(true);
        setClipToOutline(false);
        bringToFront();
    }

    public void setOnDismissListener(OnDismissListener l) {
        mDismissListener = l;
    }

    public void setOnKeyEventListener(OnKeyEventListener l) {
        this.listener = l;
    }

    public void updateScreenSize() {
        try {
            ViewParent pp = getParent();
            if (pp instanceof View) {
                int pw = ((View) pp).getWidth();
                int ph = ((View) pp).getHeight();
                if (pw > 0 && ph > 0) {
                    screenWidth = pw;
                    screenHeight = ph;
                    checkOrientationMode();
                    return;
                }
            }
            Resources res = getResources();
            if (res != null) {
                screenWidth = res.getDisplayMetrics().widthPixels;
                screenHeight = res.getDisplayMetrics().heightPixels;
                checkOrientationMode();
            }
        } catch (Exception e) {
            Log.e(TAG, "updateScreenSize error", e);
            screenWidth = 1920;
            screenHeight = 1080;
        }
    }

    private void checkOrientationMode() {
        int orientation = getResources().getConfiguration().orientation;
        boolean isLandscape = (orientation == Configuration.ORIENTATION_LANDSCAPE);
        boolean splitPref = getContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                .getBoolean(KEY_LANDSCAPE_SPLIT_ARC, true);
        mIsSplitArcMode = isLandscape && splitPref;
        if (mIsSplitArcMode && !mSplitDragActive) {
            loadSplitOffsets();
        }
    }

    private void loadSplitOffsets() {
        SharedPreferences p = getContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        mSplitLeftPctX = p.getFloat(KEY_SPLIT_LEFT_X, 0f);
        mSplitLeftPctY = p.getFloat(KEY_SPLIT_LEFT_Y, 0f);
        mSplitRightPctX = p.getFloat(KEY_SPLIT_RIGHT_X, 0f);
        mSplitRightPctY = p.getFloat(KEY_SPLIT_RIGHT_Y, 0f);
    }

    private void saveSplitOffsets() {
        getContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit()
                .putFloat(KEY_SPLIT_LEFT_X, mSplitLeftPctX)
                .putFloat(KEY_SPLIT_LEFT_Y, mSplitLeftPctY)
                .putFloat(KEY_SPLIT_RIGHT_X, mSplitRightPctX)
                .putFloat(KEY_SPLIT_RIGHT_Y, mSplitRightPctY)
                .apply();
    }

    public boolean isSplitArcMode() {
        return mIsSplitArcMode;
    }

    public void setSplitDragEnabled(boolean enabled) {
        mSplitDragEnabled = enabled;
        if (!enabled) mSplitDragActive = false;
    }

    public void refreshKeyboardPreferences() {
        updateScreenSize();
        initArcKeys();
        initTopWings();
        if (getWidth() > 0 && getHeight() > 0) {
            if (mIsSplitArcMode) {
                layoutSplitArc(getWidth(), getHeight());
            } else {
                keyHeight = VirtualKeyboardLayoutHelper.layoutPortraitKeys(
                        getWidth(), getHeight(), dragHandleHeight, padding, keys);
            }
        }
        applySymbolLayer();
        requestLayout();
        invalidate();
    }

    public void showWithAnimation() {
        cancelAnimation();
        checkOrientationMode();
        setRotation(0f);
        setVisibility(VISIBLE);
        bringToFront();
        mAnimProgress = 0f;

        mAnimator = ValueAnimator.ofFloat(0f, 1f);
        mAnimator.setDuration(180);
        mAnimator.setInterpolator(new DecelerateInterpolator(1.8f));
        mAnimator.addUpdateListener(a -> {
            mAnimProgress = (float) a.getAnimatedValue();
            invalidate();
        });
        mAnimator.addListener(new AnimatorListenerAdapter() {
            @Override
            public void onAnimationEnd(Animator animation) {
                mAnimProgress = 1f;
                invalidate();
            }
        });
        mAnimator.start();
    }

    public void hideWithAnimation(Runnable onComplete) {
        cancelAnimation();
        mAnimator = ValueAnimator.ofFloat(mAnimProgress, 0f);
        mAnimator.setDuration(150);
        mAnimator.setInterpolator(new AccelerateInterpolator(1.5f));
        mAnimator.addUpdateListener(a -> {
            mAnimProgress = (float) a.getAnimatedValue();
            invalidate();
        });
        mAnimator.addListener(new AnimatorListenerAdapter() {
            @Override
            public void onAnimationEnd(Animator animation) {
                mAnimProgress = 0f;
                setVisibility(GONE);
                if (onComplete != null) onComplete.run();
                if (mDismissListener != null) mDismissListener.onDismiss();
            }
        });
        mAnimator.start();
    }

    private void cancelAnimation() {
        if (mAnimator != null) {
            mAnimator.cancel();
            mAnimator = null;
        }
    }

    @Override
    protected void onAttachedToWindow() {
        super.onAttachedToWindow();
        try {
            ViewParent parent = getParent();
            while (parent instanceof ViewGroup) {
                ViewGroup vg = (ViewGroup) parent;
                vg.setClipChildren(false);
                vg.setClipToPadding(false);
                parent = vg.getParent();
            }
            View root = getRootView();
            if (root instanceof ViewGroup) {
                ((ViewGroup) root).setClipChildren(false);
                ((ViewGroup) root).setClipToPadding(false);
            }
            bringToFront();
        } catch (Exception e) {
            Log.e(TAG, "onAttachedToWindow error", e);
        }
    }

    @Override
    public void setVisibility(int visibility) {
        try {
            super.setVisibility(visibility);
            if (visibility == VISIBLE) {
                checkOrientationMode();
                post(() -> {
                    try {
                        setInitialPosition();
                        applySymbolLayer();
                    } catch (Exception e) {
                        Log.e(TAG, "setVisibility VISIBLE init error", e);
                    }
                });
            } else if (visibility == GONE) {
                resetAllKeyStates();
                applySymbolLayer();
                invalidate();
            }
        } catch (Exception e) {
            Log.e(TAG, "setVisibility error", e);
        }
    }

    private void resetAllKeyStates() {
        leftShiftOn = false;
        leftCtrlOn = false;
        leftAltOn = false;
        leftMetaOn = false;
        mCapsState = CAPS_OFF;
        symbolLayerActive = false;
        mSymbolLayer = 0;
        mAutoReturnToAbcOnSpace = false;
        for (VirtualKeyboardKey k : keys) {
            k.modActive = false;
            k.pressed = false;
        }
        for (VirtualKeyboardKey k : mArcKeys) {
            k.modActive = false;
            k.pressed = false;
        }
        for (VirtualKeyboardKey k : mWingKeys) {
            k.pressed = false;
            k.modActive = false;
        }
        VirtualKeyboardKey[] specials = {
                mLeftSpaceKey, mRightSpaceKey, mCommaKey, mPeriodKey, mMinusKey,
                mCapsKey, mEnterKey, mBkspKey, mSymbolToggleKey, mCornerDismissKey
        };
        for (VirtualKeyboardKey k : specials) {
            if (k != null) k.pressed = false;
        }
    }

    private void initKeys() {
        VirtualKeyboardKey.buildStandardKeys(keys);
        initArcKeys();
        initTopWings();

        mLeftSpaceKey = new VirtualKeyboardKey("", KeyEvent.KEYCODE_SPACE, 1f, false);
        mLeftSpaceKey.isSpace = true;
        mLeftSpaceKey.internalLabel = "SpaceL";
        mRightSpaceKey = new VirtualKeyboardKey("", KeyEvent.KEYCODE_SPACE, 1f, false);
        mRightSpaceKey.isSpace = true;
        mRightSpaceKey.internalLabel = "SpaceR";
        mCommaKey = new VirtualKeyboardKey(",", KeyEvent.KEYCODE_COMMA, 1f, false);
        mCommaKey.internalLabel = ",";
        mPeriodKey = new VirtualKeyboardKey(".", KeyEvent.KEYCODE_PERIOD, 1f, false);
        mPeriodKey.internalLabel = ".";
        mMinusKey = new VirtualKeyboardKey("-", KeyEvent.KEYCODE_MINUS, 1f, false);
        mMinusKey.internalLabel = "-";
        mCapsKey = new VirtualKeyboardKey("Caps", KeyEvent.KEYCODE_CAPS_LOCK, 1f, false);
        mCapsKey.internalLabel = "Caps";
        mEnterKey = new VirtualKeyboardKey("Enter", KeyEvent.KEYCODE_ENTER, 1f, false);
        mEnterKey.internalLabel = "Enter";
        mBkspKey = new VirtualKeyboardKey("BKSP", KeyEvent.KEYCODE_DEL, 1f, false);
        mBkspKey.internalLabel = "BKSP";

        mSymbolToggleKey = new VirtualKeyboardKey("?123", KeyEvent.KEYCODE_UNKNOWN, 1f, false);
        mSymbolToggleKey.isSymbolToggle = true;

        mCornerDismissKey = new VirtualKeyboardKey("DOWN", KeyEvent.KEYCODE_UNKNOWN, 1f, false);
        mCornerDismissKey.isCornerDismiss = true;

        mTouchScrollPadKey = new VirtualKeyboardKey("SCROLL", KeyEvent.KEYCODE_UNKNOWN, 1f, false);
        mTouchScrollPadKey.isTouchScrollPad = true;
    }

    public boolean isRightHanded() {
        return "right".equals(getContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                .getString(KEY_KEYBOARD_HANDEDNESS, "left"));
    }

    public boolean isTouchScrollEnabled() {
        return getContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                .getBoolean("enable_touch_scroll_pad", true);
    }

    public int getKeyboardTheme() {
        return getContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                .getInt(KEY_KEYBOARD_THEME, THEME_FILLED);
    }

    private void initArcKeys() {
        VirtualKeyboardKey.buildArcKeys(mArcKeys, mSymbolLayer, isRightHanded());
    }

    private void initTopWings() {
        VirtualKeyboardKey.buildTopWings(getContext(), PREFS_NAME, mWingKeys);
    }

    @Override
    protected void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
        try {
            updateScreenSize();
            if (mIsSplitArcMode) {
                int pw = MeasureSpec.getSize(widthMeasureSpec);
                int ph = MeasureSpec.getSize(heightMeasureSpec);
                if (pw <= 0) pw = screenWidth;
                if (ph <= 0) ph = screenHeight;
                setMeasuredDimension(pw, ph);
                return;
            }

            int desiredWidth = Math.max(400, (int) (screenWidth * 0.45f));
            int maxWidth = MeasureSpec.getSize(widthMeasureSpec);
            if (maxWidth > 0 && desiredWidth > maxWidth) desiredWidth = maxWidth;
            int rowCount = KeyboardKeySpecs.STANDARD_ROWS.length;
            int keyH = dpToPx(32);
            int totalHeight = dragHandleHeight + padding + rowCount * (keyH + padding) + padding;
            if (totalHeight <= 0) totalHeight = 350;
            setMeasuredDimension(desiredWidth, totalHeight);
        } catch (Exception e) {
            Log.e(TAG, "onMeasure error", e);
            setMeasuredDimension(600, 350);
        }
    }

    @Override
    protected void onSizeChanged(int w, int h, int oldw, int oldh) {
        super.onSizeChanged(w, h, oldw, oldh);
        updateScreenSize();
        try {
            setRotation(0f);
            if (mIsSplitArcMode) {
                layoutSplitArc(w, h);
            } else {
                keyHeight = VirtualKeyboardLayoutHelper.layoutPortraitKeys(
                        w, h, dragHandleHeight, padding, keys);
                post(this::setInitialPosition);
            }
        } catch (Exception e) {
            Log.e(TAG, "onSizeChanged error", e);
        }
    }

    private void layoutSplitArc(int viewW, int viewH) {
        SharedPreferences prefs = getContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
        float density = getResources().getDisplayMetrics().density;
        VirtualKeyboardLayoutHelper.layoutSplitArc(
                this, viewW, viewH, prefs, density, mSymbolLayer, isRightHanded(), isTouchScrollEnabled());
    }

    private void saveKeyboardPosition() {
        ViewParent pp = getParent();
        if (!(pp instanceof View)) return;
        int pw = ((View) pp).getWidth();
        int ph = ((View) pp).getHeight();
        if (pw <= 0 || ph <= 0) return;
        float px = (getTranslationX() + getWidth() * 0.5f) / pw;
        float py = (getTranslationY() + getHeight() * 0.5f) / ph;
        getContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit()
                .putFloat("keyboard_pos_x_pct", px)
                .putFloat("keyboard_pos_y_pct", py)
                .apply();
    }

    public void setInitialPosition() {
        if (mIsSplitArcMode) {
            setTranslationX(0);
            setTranslationY(0);
            bringToFront();
            return;
        }
        try {
            if (getWidth() == 0 || getHeight() == 0) {
                post(this::setInitialPosition);
                return;
            }
            int w = getWidth();
            int h = getHeight();
            int pw = 0, ph = 0;
            ViewParent pp = getParent();
            if (pp instanceof View) {
                pw = ((View) pp).getWidth();
                ph = ((View) pp).getHeight();
            }
            if (pw <= 0 || ph <= 0) {
                post(this::setInitialPosition);
                return;
            }
            SharedPreferences prefs = getContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
            float savedX = prefs.getFloat("keyboard_pos_x_pct", -1f);
            float savedY = prefs.getFloat("keyboard_pos_y_pct", -1f);
            float x, y;
            if (savedX >= 0f && savedY >= 0f) {
                x = savedX * pw - w * 0.5f;
                y = savedY * ph - h * 0.5f;
            } else {
                x = (pw - w) / 2f;
                y = ph - h - dpToPx(50);
            }
            setTranslationX(Math.max(0, Math.min(x, pw - w)));
            setTranslationY(Math.max(0, Math.min(y, ph - h)));
            bringToFront();
        } catch (Exception e) {
            Log.e(TAG, "setInitialPosition error", e);
        }
    }

    // ========== Core State Management ==========
    private void updateSymbolLayer() {
        symbolLayerActive = leftShiftOn;
        applySymbolLayer();
    }

    private void applySymbolLayer() {
        try {
            for (VirtualKeyboardKey k : keys) {
                if (k.hasSymbol && k.symbolChar != null) {
                    if (symbolLayerActive) {
                        k.currentLabel = k.symbolChar;
                        k.currentKeyCode = getKeyCodeForSymbol(k.symbolChar);
                    } else {
                        k.currentLabel = k.defaultLabel;
                        k.currentKeyCode = k.defaultKeyCode;
                    }
                }
                if ("ShiftL".equals(k.internalLabel) || "ShiftR".equals(k.internalLabel)) {
                    k.modActive = leftShiftOn;
                } else if ("CtrlL".equals(k.internalLabel)) {
                    k.modActive = leftCtrlOn;
                } else if ("AltL".equals(k.internalLabel)) {
                    k.modActive = leftAltOn;
                } else if ("Caps".equals(k.internalLabel)) {
                    k.modActive = mCapsState != CAPS_OFF;
                }
            }
            for (VirtualKeyboardKey k : mWingKeys) {
                if ("Caps".equals(k.internalLabel)) {
                    k.modActive = mCapsState != CAPS_OFF;
                }
            }
            invalidate();
        } catch (Exception e) {
            Log.e(TAG, "applySymbolLayer error", e);
        }
    }

    private int getKeyCodeForSymbol(String symbol) {
        for (Map.Entry<String, String> entry : KeyboardKeySpecs.SYMBOL_CHAR_MAP.entrySet()) {
            if (entry.getValue().equals(symbol)) {
                return KeyboardKeySpecs.getKeyCodeForLabel(entry.getKey());
            }
        }
        return KeyEvent.KEYCODE_UNKNOWN;
    }

    // ========== Send Keys ==========
    private void sendKey(int keyCode, boolean down) {
        if (listener == null) return;
        int scan = KeyCodeMapper.getScanCode(keyCode);
        if (scan != -1) {
            if (down) listener.onKeyDown(scan);
            else listener.onKeyUp(scan);
        }
    }

    private void sendKeyWithCaps(int keyCode, boolean down) {
        if (listener == null) return;
        boolean isLetter = keyCode >= KeyEvent.KEYCODE_A && keyCode <= KeyEvent.KEYCODE_Z;
        if (isLetter && mCapsState != CAPS_OFF) {
            if (down) {
                sendKey(KeyEvent.KEYCODE_SHIFT_LEFT, true);
                sendKey(keyCode, true);
            } else {
                sendKey(keyCode, false);
                sendKey(KeyEvent.KEYCODE_SHIFT_LEFT, false);
            }
        } else {
            sendKey(keyCode, down);
        }
    }

    private void executeCombination(VirtualKeyboardKey targetKey) {
        List<VirtualKeyboardKey> mods = new ArrayList<>();
        List<VirtualKeyboardKey> all = new ArrayList<>(keys);
        all.addAll(mArcKeys);
        all.addAll(mWingKeys);
        for (VirtualKeyboardKey k : all) {
            if (isLeftModifier(k) && getLeftModifierState(k) && !mods.contains(k)) {
                mods.add(k);
            }
        }
        for (int i = 0; i < activePointers.size(); i++) {
            VirtualKeyboardKey held = activePointers.valueAt(i);
            if (held != null && held.isWing && isLeftModifier(held) && !mods.contains(held)) {
                mods.add(held);
            }
        }
        if (mods.isEmpty()) return;

        for (VirtualKeyboardKey k : mods) sendKeyData(k, true);

        String lbl = targetKey.currentLabel != null ? targetKey.currentLabel : targetKey.defaultLabel;
        KeyboardKeySpecs.SymbolInfo info = KeyboardKeySpecs.SYMBOL_MAP.get(lbl);
        if (info != null) {
            if (info.needsShift) sendKey(KeyEvent.KEYCODE_SHIFT_LEFT, true);
            sendKey(info.baseKeyCode, true);
            sendKey(info.baseKeyCode, false);
            if (info.needsShift) sendKey(KeyEvent.KEYCODE_SHIFT_LEFT, false);
        } else if (targetKey.isWing && targetKey.customAction != null) {
            dispatchWingAction(targetKey.customAction, true);
            dispatchWingAction(targetKey.customAction, false);
        } else {
            int code = targetKey.currentKeyCode;
            sendKey(code, true);
            sendKey(code, false);
        }

        for (int i = mods.size() - 1; i >= 0; i--) sendKeyData(mods.get(i), false);

        leftShiftOn = false;
        leftCtrlOn = false;
        leftAltOn = false;
        leftMetaOn = false;
        for (VirtualKeyboardKey k : all) {
            if (isLeftModifier(k)) k.modActive = false;
        }
        consumeCapsOnce(targetKey.currentKeyCode);
        updateSymbolLayer();
        invalidate();
    }

    private void dispatchNormalOrSymbolKey(VirtualKeyboardKey key, boolean isDown) {
        String lbl = key.currentLabel != null ? key.currentLabel : key.defaultLabel;
        KeyboardKeySpecs.SymbolInfo info = KeyboardKeySpecs.SYMBOL_MAP.get(lbl);
        if (info != null) {
            if (isDown) {
                if (info.needsShift) sendKey(KeyEvent.KEYCODE_SHIFT_LEFT, true);
                sendKey(info.baseKeyCode, true);
                sendKey(info.baseKeyCode, false);
                if (info.needsShift) sendKey(KeyEvent.KEYCODE_SHIFT_LEFT, false);
                if (mSymbolLayer > 0 && !(lbl.length() == 1 && Character.isDigit(lbl.charAt(0)))) {
                    mAutoReturnToAbcOnSpace = true;
                }
            }
            return;
        }

        if (lbl != null && lbl.length() == 1 && !Character.isLetterOrDigit(lbl.charAt(0))) {
            if (isDown) {
                if (listener != null) listener.onTextInput(lbl);
                if (mSymbolLayer > 0) mAutoReturnToAbcOnSpace = true;
            }
            return;
        }

        int code = key.currentKeyCode;
        if (isDown) {
            sendKeyWithCaps(code, true);
        } else {
            sendKeyWithCaps(code, false);
            consumeCapsOnce(code);
        }
    }

    private boolean isLeftModifier(VirtualKeyboardKey k) {
        if (k == null) return false;
        String in = k.internalLabel;
        return "ShiftL".equals(in) || "CtrlL".equals(in) || "AltL".equals(in) || "MetaL".equals(in)
                || "ShiftR".equals(in) || "CtrlR".equals(in) || "AltR".equals(in);
    }

    private boolean getLeftModifierState(VirtualKeyboardKey k) {
        if (k == null) return false;
        String in = k.internalLabel;
        if ("ShiftL".equals(in) || "ShiftR".equals(in)) return leftShiftOn;
        if ("CtrlL".equals(in) || "CtrlR".equals(in)) return leftCtrlOn;
        if ("AltL".equals(in) || "AltR".equals(in)) return leftAltOn;
        if ("MetaL".equals(in)) return leftMetaOn;
        return false;
    }

    private void tapCapsKey() {
        long now = android.os.SystemClock.uptimeMillis();
        if (mCapsState == CAPS_LOCK) {
            mCapsState = CAPS_OFF;
        } else if (mCapsState == CAPS_ONCE) {
            mCapsState = ((now - mLastCapsTapTime) <= CAPS_DOUBLE_TAP_MS) ? CAPS_LOCK : CAPS_OFF;
        } else {
            mCapsState = CAPS_ONCE;
        }
        mLastCapsTapTime = now;
        applySymbolLayer();
        invalidate();
    }

    private void consumeCapsOnce(int keyCode) {
        if (mCapsState == CAPS_ONCE && isPrintableKeyCode(keyCode)) {
            mCapsState = CAPS_OFF;
            applySymbolLayer();
        }
    }

    private boolean isPrintableKeyCode(int keyCode) {
        if (keyCode == KeyEvent.KEYCODE_SPACE || keyCode == KeyEvent.KEYCODE_UNKNOWN) return false;
        if (isDirectionKey(keyCode)) return false;
        if (keyCode == KeyEvent.KEYCODE_MOVE_HOME || keyCode == KeyEvent.KEYCODE_MOVE_END) return false;
        if (keyCode == KeyEvent.KEYCODE_DEL || keyCode == KeyEvent.KEYCODE_FORWARD_DEL) return false;
        if (keyCode == KeyEvent.KEYCODE_ENTER) return false;
        return keyCode > 0;
    }

    private void toggleLeftModifier(VirtualKeyboardKey k) {
        if (k == null) return;
        String in = k.internalLabel;
        boolean newState;
        if ("ShiftL".equals(in) || "ShiftR".equals(in)) {
            newState = !leftShiftOn;
            leftShiftOn = newState;
        } else if ("CtrlL".equals(in) || "CtrlR".equals(in)) {
            newState = !leftCtrlOn;
            leftCtrlOn = newState;
        } else if ("AltL".equals(in) || "AltR".equals(in)) {
            newState = !leftAltOn;
            leftAltOn = newState;
        } else if ("MetaL".equals(in)) {
            newState = !leftMetaOn;
            leftMetaOn = newState;
        } else {
            return;
        }
        k.modActive = newState;
        updateSymbolLayer();
        invalidate();
    }

    private boolean hasAnyActiveModifier() {
        if (leftShiftOn || leftCtrlOn || leftAltOn || leftMetaOn) return true;
        for (VirtualKeyboardKey w : mWingKeys) {
            if (w.modActive && isLeftModifier(w)) return true;
        }
        return false;
    }

    private boolean isHapticEnabled() {
        return getContext().getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                .getBoolean(KEY_HAPTIC_FEEDBACK, true);
    }

    // ========== onTouchEvent ==========
    @Override
    public boolean onTouchEvent(MotionEvent event) {
        try {
            int action = event.getActionMasked();
            float x = event.getX();
            float y = event.getY();

            if (!mIsSplitArcMode && action == MotionEvent.ACTION_DOWN && y < dragHandleHeight) {
                isDragging = true;
                lastRawX = x;
                lastRawY = y;
                bringToFront();
                return true;
            }

            if (!mIsSplitArcMode && isDragging) {
                if (action == MotionEvent.ACTION_MOVE) {
                    setTranslationX(getTranslationX() + (event.getX() - lastRawX));
                    setTranslationY(getTranslationY() + (event.getY() - lastRawY));
                    lastRawX = event.getX();
                    lastRawY = event.getY();
                } else if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
                    isDragging = false;
                    saveKeyboardPosition();
                }
                return true;
            }

            if (mIsSplitArcMode && handleSplitHalfDrag(action, x, y)) {
                return true;
            }

            int pointerIndex = event.getActionIndex();
            int pointerId = event.getPointerId(pointerIndex);
            float touchX = event.getX(pointerIndex);
            float touchY = event.getY(pointerIndex);
            VirtualKeyboardKey hitKey = VirtualKeyboardLayoutHelper.findKeyAt(
                    this, touchX, touchY, mIsSplitArcMode, isTouchScrollEnabled());

            switch (action) {
                case MotionEvent.ACTION_DOWN:
                case MotionEvent.ACTION_POINTER_DOWN:
                    return handlePointerDown(action, pointerId, touchX, touchY, hitKey);
                case MotionEvent.ACTION_UP:
                case MotionEvent.ACTION_POINTER_UP:
                    return handlePointerUp(pointerId);
                case MotionEvent.ACTION_MOVE:
                    return handlePointerMove(event);
                case MotionEvent.ACTION_CANCEL:
                    handleTouchCancel();
                    return true;
            }
            return true;
        } catch (Exception e) {
            Log.e(TAG, "onTouchEvent error", e);
            return false;
        }
    }

    private boolean handlePointerDown(int action, int pointerId, float touchX, float touchY,
                                      VirtualKeyboardKey hitKey) {
        if (action == MotionEvent.ACTION_POINTER_DOWN || activePointers.size() > 0) {
            mPendingLongPressKey = null;
            mLongPressHandler.removeCallbacksAndMessages(null);
        }
        if (hitKey == null) return false;

        if (isHapticEnabled()) performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP);

        if (hitKey == mTouchScrollPadKey) {
            mIsTouchScrolling = true;
            mTouchScrollPointerId = pointerId;
            mTouchScrollLastY = touchY;
            activePointers.put(pointerId, hitKey);
            hitKey.pressed = true;
            invalidate();
            return true;
        }

        if (hitKey == mCornerDismissKey || hitKey.isCornerDismiss) {
            hideWithAnimation(null);
            return true;
        }

        if (hitKey == mSymbolToggleKey || hitKey.isSymbolToggle) {
            mSymbolLayer = (mSymbolLayer == 0) ? 1 : 0;
            mAutoReturnToAbcOnSpace = false;
            initArcKeys();
            layoutSplitArc(getWidth(), getHeight());
            invalidate();
            return true;
        }

        if (hitKey == mCapsKey || "Caps".equals(hitKey.internalLabel)) {
            if (mSymbolLayer == 1 || mSymbolLayer == 2) {
                mSymbolLayer = (mSymbolLayer == 1) ? 2 : 1;
                initArcKeys();
                layoutSplitArc(getWidth(), getHeight());
                invalidate();
            } else {
                tapCapsKey();
            }
            return true;
        }

        if (isLeftModifier(hitKey)) {
            toggleLeftModifier(hitKey);
            return true;
        }

        if (hitKey.isWing) {
            activePointers.put(pointerId, hitKey);
            hitKey.pressed = true;
            if (hasAnyActiveModifier()) {
                hitKey.comboFired = true;
                executeCombination(hitKey);
            } else {
                if (hitKey.customAction != null) dispatchWingAction(hitKey.customAction, true);
                else sendKey(hitKey.currentKeyCode, true);
                startWingRepeat(hitKey);
            }
            invalidate();
            return true;
        }

        if (hitKey == mLeftSpaceKey || hitKey == mRightSpaceKey) {
            activePointers.put(pointerId, hitKey);
            hitKey.pressed = true;
            mSpaceSwipeActive = false;
            mSpaceDragStartX = touchX;
            mSpaceLastMoveX = touchX;
            invalidate();
            return true;
        }

        if (hitKey.isArc && hitKey.longPressNumber != null) {
            mPendingLongPressKey = hitKey;
            final VirtualKeyboardKey numKey = hitKey;
            mLongPressHandler.postDelayed(() -> {
                if (mPendingLongPressKey == numKey) {
                    mPendingLongPressKey = null;
                    numKey.longPressFired = true;
                    if (isHapticEnabled()) performHapticFeedback(HapticFeedbackConstants.LONG_PRESS);
                    int numKeyCode = KeyboardKeySpecs.getKeyCodeForLabel(numKey.longPressNumber);
                    sendKey(numKeyCode, true);
                    postDelayed(() -> sendKey(numKeyCode, false), 40);
                    numKey.pressed = false;
                    invalidate();
                }
            }, 350);
        }

        activePointers.put(pointerId, hitKey);
        hitKey.pressed = true;
        if (hasAnyActiveModifier()) {
            hitKey.comboFired = true;
            executeCombination(hitKey);
        } else if (hitKey.longPressNumber == null) {
            int code = hitKey.currentKeyCode;
            if (isDirectionKey(code) || code == KeyEvent.KEYCODE_MOVE_HOME || code == KeyEvent.KEYCODE_MOVE_END) {
                sendKey(code, true);
            } else {
                dispatchNormalOrSymbolKey(hitKey, true);
            }
        }
        invalidate();
        return true;
    }

    private boolean handlePointerUp(int pointerId) {
        mPendingLongPressKey = null;
        mLongPressHandler.removeCallbacksAndMessages(null);

        VirtualKeyboardKey released = activePointers.get(pointerId);
        if (released == null) {
            return mIsTouchScrolling || activePointers.size() > 0;
        }

        if (released == mTouchScrollPadKey || pointerId == mTouchScrollPointerId) {
            mIsTouchScrolling = false;
            mTouchScrollPointerId = -1;
            if (mTouchScrollPadKey != null) mTouchScrollPadKey.pressed = false;
            activePointers.remove(pointerId);
            invalidate();
            if (released == mTouchScrollPadKey) return true;
        }

        if (released.comboFired) {
            released.comboFired = false;
        } else if (released.isArc && released.longPressNumber != null) {
            if (!released.longPressFired) {
                if (hasAnyActiveModifier()) {
                    executeCombination(released);
                } else {
                    dispatchNormalOrSymbolKey(released, true);
                    postDelayed(() -> dispatchNormalOrSymbolKey(released, false), 30);
                }
            }
            released.longPressFired = false;
        } else if (released.isWing && !isLeftModifier(released)) {
            stopWingRepeat();
            if (released.customAction != null) dispatchWingAction(released.customAction, false);
            else sendKey(released.currentKeyCode, false);
        } else if (released == mLeftSpaceKey || released == mRightSpaceKey) {
            if (mSpaceSwipeActive) {
                mSpaceSwipeActive = false;
            } else if (hasAnyActiveModifier()) {
                released.comboFired = true;
                executeCombination(released);
            } else {
                sendKey(KeyEvent.KEYCODE_SPACE, true);
                postDelayed(() -> sendKey(KeyEvent.KEYCODE_SPACE, false), 30);
                if (mAutoReturnToAbcOnSpace && mSymbolLayer > 0) {
                    mAutoReturnToAbcOnSpace = false;
                    mSymbolLayer = 0;
                    initArcKeys();
                    layoutSplitArc(getWidth(), getHeight());
                }
            }
        } else {
            int relCode = released.currentKeyCode;
            if (isDirectionKey(relCode) || relCode == KeyEvent.KEYCODE_MOVE_HOME || relCode == KeyEvent.KEYCODE_MOVE_END) {
                sendKey(relCode, false);
            } else if (!isLeftModifier(released) && !"Caps".equals(released.internalLabel)) {
                dispatchNormalOrSymbolKey(released, false);
            }
        }
        released.pressed = false;
        activePointers.remove(pointerId);
        invalidate();
        return true;
    }

    private boolean handlePointerMove(MotionEvent event) {
        if (!mIsTouchScrolling && activePointers.size() == 0) return false;
        if (mIsTouchScrolling && mTouchScrollPointerId >= 0) {
            int idx = event.findPointerIndex(mTouchScrollPointerId);
            if (idx >= 0) {
                float py = event.getY(idx);
                float dy = py - mTouchScrollLastY;
                mTouchScrollLastY = py;
                if (Math.abs(dy) > 0.5f && listener != null) listener.onScroll(dy);
            }
        }

        float density = getResources().getDisplayMetrics().density;
        for (int i = 0; i < activePointers.size(); i++) {
            int pid = activePointers.keyAt(i);
            VirtualKeyboardKey key = activePointers.valueAt(i);
            if (key == mTouchScrollPadKey) continue;
            int idx = event.findPointerIndex(pid);
            if (idx < 0) continue;
            float px = event.getX(idx);
            float py = event.getY(idx);

            if (key == mLeftSpaceKey || key == mRightSpaceKey) {
                float totalDx = px - mSpaceDragStartX;
                if (!mSpaceSwipeActive && Math.abs(totalDx) > 10f * density) {
                    mSpaceSwipeActive = true;
                    mSpaceLastMoveX = px;
                }
                if (mSpaceSwipeActive) {
                    float delta = px - mSpaceLastMoveX;
                    float stepPx = 9f * density;
                    while (delta >= stepPx) {
                        sendKey(KeyEvent.KEYCODE_DPAD_RIGHT, true);
                        sendKey(KeyEvent.KEYCODE_DPAD_RIGHT, false);
                        if (isHapticEnabled()) performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP);
                        delta -= stepPx;
                        mSpaceLastMoveX += stepPx;
                    }
                    while (delta <= -stepPx) {
                        sendKey(KeyEvent.KEYCODE_DPAD_LEFT, true);
                        sendKey(KeyEvent.KEYCODE_DPAD_LEFT, false);
                        if (isHapticEnabled()) performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP);
                        delta += stepPx;
                        mSpaceLastMoveX -= stepPx;
                    }
                }
                continue;
            }

            boolean stillHit = key.isWing ? key.wingBounds.contains(px, py)
                    : key.rect.contains((int) px, (int) py);
            if (!stillHit) {
                mPendingLongPressKey = null;
                mLongPressHandler.removeCallbacksAndMessages(null);
                key.pressed = false;
                if (key.comboFired) {
                    key.comboFired = false;
                } else if (key.isWing && key.customAction != null) {
                    if (!(isLeftModifier(key) && HudAction.TYPE_MODIFIER.equals(key.customAction.type))) {
                        dispatchWingAction(key.customAction, false);
                    }
                } else if (!key.longPressFired && key != mLeftSpaceKey && key != mRightSpaceKey) {
                    int kc = key.currentKeyCode;
                    if (isDirectionKey(kc) || kc == KeyEvent.KEYCODE_MOVE_HOME || kc == KeyEvent.KEYCODE_MOVE_END) {
                        sendKey(kc, false);
                    } else if (!isLeftModifier(key) && !"Caps".equals(key.internalLabel)) {
                        dispatchNormalOrSymbolKey(key, false);
                    }
                }
                key.longPressFired = false;
                activePointers.remove(pid);
                invalidate();
            }
        }
        return true;
    }

    private void handleTouchCancel() {
        stopWingRepeat();
        mPendingLongPressKey = null;
        mLongPressHandler.removeCallbacksAndMessages(null);
        mIsTouchScrolling = false;
        mTouchScrollPointerId = -1;
        if (mTouchScrollPadKey != null) mTouchScrollPadKey.pressed = false;
        for (int i = 0; i < activePointers.size(); i++) {
            VirtualKeyboardKey key = activePointers.valueAt(i);
            key.pressed = false;
            key.longPressFired = false;
            if (key == mTouchScrollPadKey) continue;
            if (key.comboFired) {
                key.comboFired = false;
            } else if (key.isWing && key.customAction != null) {
                if (!(isLeftModifier(key) && HudAction.TYPE_MODIFIER.equals(key.customAction.type))) {
                    dispatchWingAction(key.customAction, false);
                }
            } else if (key != mLeftSpaceKey && key != mRightSpaceKey) {
                int kc = key.currentKeyCode;
                if (isDirectionKey(kc) || kc == KeyEvent.KEYCODE_MOVE_HOME || kc == KeyEvent.KEYCODE_MOVE_END) {
                    sendKey(kc, false);
                } else if (!isLeftModifier(key) && !"Caps".equals(key.internalLabel)) {
                    dispatchNormalOrSymbolKey(key, false);
                }
            }
        }
        activePointers.clear();
        leftShiftOn = false;
        leftCtrlOn = false;
        leftAltOn = false;
        leftMetaOn = false;
        updateSymbolLayer();
        invalidate();
    }

    private void dispatchWingAction(HudAction action, boolean isDown) {
        if (action == null || listener == null) return;
        if (HudAction.TYPE_KEY.equals(action.type) || HudAction.TYPE_MODIFIER.equals(action.type)) {
            if (isDown) listener.onKeyDown(action.code);
            else listener.onKeyUp(action.code);
        } else if (HudAction.TYPE_COMBO.equals(action.type)) {
            if (isDown) {
                HudAction.sendComboKeys(this, action.comboKeys, (down, code) -> {
                    if (down) listener.onKeyDown(code);
                    else listener.onKeyUp(code);
                });
            }
        } else if (HudAction.TYPE_TEXT.equals(action.type) && isDown
                && action.text != null && !action.text.isEmpty()) {
            listener.onTextInput(action.text);
        } else if (HudAction.TYPE_SYSTEM.equals(action.type) && isDown) {
            if ("clipboard_push".equals(action.systemCommand)) listener.onClipboardPush();
            else if ("clipboard_pull".equals(action.systemCommand)) listener.onClipboardPull();
        }
    }

    private void sendKeyData(VirtualKeyboardKey key, boolean isDown) {
        if (key != null && key.isWing && key.customAction != null
                && (HudAction.TYPE_KEY.equals(key.customAction.type)
                || HudAction.TYPE_MODIFIER.equals(key.customAction.type))) {
            dispatchWingAction(key.customAction, isDown);
        } else if (key != null) {
            sendKey(key.currentKeyCode, isDown);
        }
    }

    private boolean isDirectionKey(int keyCode) {
        return keyCode == KeyEvent.KEYCODE_DPAD_UP
                || keyCode == KeyEvent.KEYCODE_DPAD_DOWN
                || keyCode == KeyEvent.KEYCODE_DPAD_LEFT
                || keyCode == KeyEvent.KEYCODE_DPAD_RIGHT;
    }

    private void startWingRepeat(final VirtualKeyboardKey key) {
        stopWingRepeat();
        if (key == null) return;
        int code = key.currentKeyCode;
        boolean repeatable = isDirectionKey(code)
                || code == KeyEvent.KEYCODE_FORWARD_DEL
                || code == KeyEvent.KEYCODE_DEL
                || code == KeyEvent.KEYCODE_TAB
                || code == KeyEvent.KEYCODE_PAGE_UP
                || code == KeyEvent.KEYCODE_PAGE_DOWN
                || (key.customAction != null && key.customAction.repeat);
        if (!repeatable) return;

        mWingRepeatRunnable = new Runnable() {
            @Override
            public void run() {
                if (key.pressed) {
                    if (isHapticEnabled()) performHapticFeedback(HapticFeedbackConstants.KEYBOARD_TAP);
                    if (key.customAction != null) {
                        dispatchWingAction(key.customAction, true);
                        postDelayed(() -> dispatchWingAction(key.customAction, false), 20);
                    } else {
                        sendKey(key.currentKeyCode, true);
                        postDelayed(() -> sendKey(key.currentKeyCode, false), 20);
                    }
                    mLongPressHandler.postDelayed(this, WING_REPEAT_INTERVAL_MS);
                }
            }
        };
        mLongPressHandler.postDelayed(mWingRepeatRunnable, WING_REPEAT_INITIAL_DELAY_MS);
    }

    private void stopWingRepeat() {
        if (mWingRepeatRunnable != null) {
            mLongPressHandler.removeCallbacks(mWingRepeatRunnable);
            mWingRepeatRunnable = null;
        }
    }

    private boolean handleSplitHalfDrag(int action, float x, float y) {
        if (!mSplitDragEnabled) {
            mSplitDragActive = false;
            return false;
        }
        if (action == MotionEvent.ACTION_DOWN) {
            if (activePointers.size() > 0) return false;
            if (VirtualKeyboardLayoutHelper.findKeyAt(this, x, y, mIsSplitArcMode, isTouchScrollEnabled()) != null) {
                return false;
            }
            boolean onLeft = mLeftClusterRect.contains(x, y);
            boolean onRight = mRightClusterRect.contains(x, y);
            if (!onLeft && !onRight) return false;
            boolean right = (onLeft && onRight)
                    ? VirtualKeyboardLayoutHelper.distanceToRect(mRightClusterRect, x, y)
                        < VirtualKeyboardLayoutHelper.distanceToRect(mLeftClusterRect, x, y)
                    : onRight;
            mSplitDragActive = true;
            mSplitDragRight = right;
            mSplitDragStartX = x;
            mSplitDragStartY = y;
            mSplitDragStartPctX = right ? mSplitRightPctX : mSplitLeftPctX;
            mSplitDragStartPctY = right ? mSplitRightPctY : mSplitLeftPctY;
            bringToFront();
            return true;
        }
        if (!mSplitDragActive) return false;

        int w = getWidth();
        int h = getHeight();
        if (w <= 0 || h <= 0) return true;

        if (action == MotionEvent.ACTION_MOVE) {
            float pctX = mSplitDragStartPctX + (x - mSplitDragStartX) / w;
            float pctY = mSplitDragStartPctY + (y - mSplitDragStartY) / h;
            float[] clamped = VirtualKeyboardLayoutHelper.clampHalfOffset(
                    mSplitDragRight ? mRightClusterRect : mLeftClusterRect,
                    mSplitDragRight ? mSplitRightPctX : mSplitLeftPctX,
                    mSplitDragRight ? mSplitRightPctY : mSplitLeftPctY,
                    pctX, pctY, w, h, mClusterTmp, dpToPx(56));
            if (mSplitDragRight) {
                mSplitRightPctX = clamped[0];
                mSplitRightPctY = clamped[1];
            } else {
                mSplitLeftPctX = clamped[0];
                mSplitLeftPctY = clamped[1];
            }
            layoutSplitArc(w, h);
            invalidate();
            return true;
        }
        if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
            mSplitDragActive = false;
            saveSplitOffsets();
            return true;
        }
        return true;
    }

    @Override
    protected void onDraw(Canvas canvas) {
        try {
            float density = getResources().getDisplayMetrics().density;
            int theme = getKeyboardTheme();
            if (mIsSplitArcMode) {
                mRenderer.drawSplitArc(canvas, this, mAnimProgress, theme, density,
                        mSymbolLayer, mCapsState, mCapsState != CAPS_OFF || leftShiftOn,
                        isTouchScrollEnabled());
                return;
            }
            mRenderer.drawPortrait(canvas, getWidth(), getHeight(), dragHandleHeight,
                    keyHeight, theme, density, mCapsState, keys);
        } catch (Exception e) {
            Log.e(TAG, "onDraw error", e);
        }
    }

    private int dpToPx(float dp) {
        try {
            return Math.round(dp * getResources().getDisplayMetrics().density);
        } catch (Exception e) {
            return Math.round(dp);
        }
    }
}
