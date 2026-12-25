package com.wayshim.consumer.hud;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import com.wayshim.consumer.EditorialUi;
import com.wayshim.consumer.R;

/**
 * Floating Property Inspector shell (Economist Editorial styling).
 * Sidebar tabs: Transform, Label, Event, Style.
 */
public final class HudPropertyInspectorView extends LinearLayout implements HudInspectorUi.Host {

    public interface InspectorCallback {
        void onModelChanged(HudButton button);
        void onDeleteRequested(HudButton button);
        void onDuplicateRequested(HudButton button);
        void onPickActionRequested(HudButton button, int targetSlot); // 0=main, 1=popup, 2..5=directions, 6=long press
        void onGroupAddKeyRequested(HudButton group);
        void onGroupAddExistingRequested(HudButton group);
        void onGroupChildRebindRequested(HudButton group, HudButton child);
        void onGroupChildDetachRequested(HudButton group, HudButton child);
        void onGroupChildRemoveRequested(HudButton group, HudButton child);
        void onCloseRequested();
        void onCancelRequested();
    }

    private HudButton mActiveButton;
    private final InspectorCallback mCallback;

    private boolean mIsProgrammaticChange = false;
    private boolean mAspectRatioLocked = false;
    private boolean mIsPreviewing = false;

    private LinearLayout mSidebarContainer;
    private TextView[] mTabButtons;
    private FrameLayout mTabContentContainer;
    private int mCurrentTab = 0;

    private InspectorTransformTab mTransformTab;
    private InspectorLabelTab mLabelTab;
    private InspectorEventTab mEventTab;
    private InspectorStyleTab mStyleTab;

    private float mDragStartX;
    private float mDragStartY;
    private int mUserPanelWidth;
    private int mUserPanelHeight;

    public HudPropertyInspectorView(Context context, InspectorCallback callback) {
        super(context);
        this.mCallback = callback;
        initView();
    }

    @Override
    public HudButton activeButton() {
        return mActiveButton;
    }

    @Override
    public boolean isProgrammaticChange() {
        return mIsProgrammaticChange;
    }

    @Override
    public void notifyModelChanged() {
        if (mCallback != null && mActiveButton != null) {
            mCallback.onModelChanged(mActiveButton);
        }
    }

    @Override
    public void onPickAction(int slot) {
        if (mCallback != null && mActiveButton != null) {
            mCallback.onPickActionRequested(mActiveButton, slot);
        }
    }

    @Override
    public void onSliderDragStart() {
        if (getAlpha() > 0.0f) {
            animate().cancel();
            setAlpha(0.0f);
        }
    }

    @Override
    public void onSliderDragEnd() {
        animate().cancel();
        animate().alpha(1.0f).setDuration(120).start();
    }

    private int dp(float value) {
        return EditorialUi.dp(getContext(), value);
    }

    private void initView() {
        setOrientation(VERTICAL);
        setBackgroundResource(R.drawable.bg_editorial_popup);
        setElevation(0f);
        setClickable(true);

        View topRule = new View(getContext());
        topRule.setBackgroundColor(HudInspectorUi.COLOR_TAB_ACTIVE);
        addView(topRule, new LayoutParams(LayoutParams.MATCH_PARENT, dp(3)));

        addOnLayoutChangeListener((v, left, top, right, bottom, oldLeft, oldTop, oldRight, oldBottom) -> {
            View parent = (View) getParent();
            if (parent == null) return;
            setTranslationX(Math.max(0, Math.min(getTranslationX(), parent.getWidth() - getWidth())));
            setTranslationY(Math.max(0, Math.min(getTranslationY(), parent.getHeight() - getHeight())));
        });

        LinearLayout centerArea = new LinearLayout(getContext());
        centerArea.setOrientation(HORIZONTAL);
        centerArea.setLayoutParams(new LayoutParams(LayoutParams.MATCH_PARENT, 0, 1f));

        centerArea.setOnTouchListener((v, event) -> {
            switch (event.getActionMasked()) {
                case MotionEvent.ACTION_DOWN:
                    mDragStartX = event.getRawX() - getTranslationX();
                    mDragStartY = event.getRawY() - getTranslationY();
                    return false;
                case MotionEvent.ACTION_MOVE:
                    float targetX = event.getRawX() - mDragStartX;
                    float targetY = event.getRawY() - mDragStartY;
                    View p = (View) getParent();
                    if (p != null && p.getWidth() > 0 && p.getHeight() > 0) {
                        float maxX = Math.max(0, p.getWidth() - getWidth());
                        float maxY = Math.max(0, p.getHeight() - getHeight());
                        targetX = Math.max(0, Math.min(maxX, targetX));
                        targetY = Math.max(0, Math.min(maxY, targetY));
                    }
                    setTranslationX(targetX);
                    setTranslationY(targetY);
                    return false;
            }
            return false;
        });

        mSidebarContainer = new LinearLayout(getContext());
        mSidebarContainer.setOrientation(VERTICAL);
        mSidebarContainer.setBackgroundColor(HudInspectorUi.COLOR_NESTED);
        mSidebarContainer.setPadding(0, dp(12), 0, dp(12));
        mSidebarContainer.setLayoutParams(new LayoutParams(dp(102), LayoutParams.MATCH_PARENT));

        String[] tabs = new String[]{
                getContext().getString(R.string.hud_editor_transform),
                getContext().getString(R.string.hud_editor_label),
                getContext().getString(R.string.hud_editor_event),
                getContext().getString(R.string.hud_editor_style)
        };
        mTabButtons = new TextView[tabs.length];
        for (int i = 0; i < tabs.length; i++) {
            final int tabIndex = i;
            TextView tabBtn = new TextView(getContext());
            tabBtn.setText(tabs[i]);
            tabBtn.setTextSize(12f);
            tabBtn.setTypeface(Typeface.SERIF, Typeface.BOLD);
            tabBtn.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
            tabBtn.setSingleLine(true);
            tabBtn.setIncludeFontPadding(false);
            tabBtn.setPadding(dp(12), dp(10), dp(8), dp(10));
            LayoutParams tlp = new LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT);
            tlp.bottomMargin = dp(2);
            tabBtn.setLayoutParams(tlp);
            tabBtn.setOnClickListener(v -> selectTab(tabIndex));
            mSidebarContainer.addView(tabBtn);
            mTabButtons[i] = tabBtn;
        }
        centerArea.addView(mSidebarContainer);

        View divider = new View(getContext());
        divider.setBackgroundColor(HudInspectorUi.COLOR_DIVIDER);
        centerArea.addView(divider, new LayoutParams(dp(1), LayoutParams.MATCH_PARENT));

        mTabContentContainer = new FrameLayout(getContext());
        mTabContentContainer.setPadding(dp(10), dp(10), dp(10), dp(10));
        centerArea.addView(mTabContentContainer, new LayoutParams(0, LayoutParams.MATCH_PARENT, 1f));

        mTransformTab = new InspectorTransformTab(getContext(), this, mAspectRatioLocked);
        mLabelTab = new InspectorLabelTab(getContext(), this);
        mEventTab = new InspectorEventTab(getContext(), this);
        mStyleTab = new InspectorStyleTab(getContext(), this);
        mTabContentContainer.addView(mTransformTab.getView());
        mTabContentContainer.addView(mLabelTab.getView());
        mTabContentContainer.addView(mEventTab.getView());
        mTabContentContainer.addView(mStyleTab.getView());

        addView(centerArea);

        View footerRule = new View(getContext());
        footerRule.setBackgroundColor(HudInspectorUi.COLOR_INK);
        addView(footerRule, new LayoutParams(LayoutParams.MATCH_PARENT, dp(1)));

        LinearLayout footer = new LinearLayout(getContext());
        footer.setOrientation(HORIZONTAL);
        footer.setGravity(Gravity.CENTER_VERTICAL);
        footer.setPadding(dp(8), dp(6), dp(8), dp(6));
        footer.setBackgroundColor(HudInspectorUi.COLOR_BODY_BG);

        Dots2x2View dotsView = new Dots2x2View(getContext());
        dotsView.setClickable(true);
        dotsView.setOnTouchListener(new OnTouchListener() {
            private float dX, dY;
            @Override
            public boolean onTouch(View v, MotionEvent event) {
                switch (event.getAction()) {
                    case MotionEvent.ACTION_DOWN:
                        dX = getTranslationX() - event.getRawX();
                        dY = getTranslationY() - event.getRawY();
                        return true;
                    case MotionEvent.ACTION_MOVE:
                        View p = (View) getParent();
                        if (p != null) {
                            float newX = Math.max(0, Math.min(p.getWidth() - getWidth(), event.getRawX() + dX));
                            float newY = Math.max(0, Math.min(p.getHeight() - getHeight(), event.getRawY() + dY));
                            setTranslationX(newX);
                            setTranslationY(newY);
                        }
                        return true;
                }
                return false;
            }
        });
        footer.addView(dotsView, new LayoutParams(dp(28), dp(28)));

        Button btnPreview = createFooterButton(getContext().getString(R.string.hud_editor_preview), HudInspectorUi.COLOR_TAB_ACTIVE, Color.WHITE);
        btnPreview.setOnTouchListener((v, event) -> {
            switch (event.getAction()) {
                case MotionEvent.ACTION_DOWN:
                    showPreview(true);
                    return true;
                case MotionEvent.ACTION_UP:
                case MotionEvent.ACTION_CANCEL:
                    showPreview(false);
                    return true;
            }
            return false;
        });
        footer.addView(btnPreview);

        Button btnDelete = createFooterButton(getContext().getString(R.string.hud_editor_delete), HudInspectorUi.COLOR_BODY_BG, HudInspectorUi.COLOR_INK);
        btnDelete.setOnClickListener(v -> {
            if (mCallback != null && mActiveButton != null) mCallback.onDeleteRequested(mActiveButton);
        });
        footer.addView(btnDelete);

        Button btnCopy = createFooterButton(getContext().getString(R.string.hud_editor_copy), HudInspectorUi.COLOR_BODY_BG, HudInspectorUi.COLOR_INK);
        btnCopy.setOnClickListener(v -> {
            if (mCallback != null && mActiveButton != null) mCallback.onDuplicateRequested(mActiveButton);
        });
        footer.addView(btnCopy);

        Button btnCancel = createFooterButton(getContext().getString(R.string.hud_overlay_cancel), HudInspectorUi.COLOR_BODY_BG, HudInspectorUi.COLOR_INK);
        btnCancel.setOnClickListener(v -> {
            if (mCallback != null) mCallback.onCancelRequested();
        });
        footer.addView(btnCancel);

        Button btnDone = createFooterButton(getContext().getString(R.string.hud_editor_done), HudInspectorUi.COLOR_TAB_ACTIVE, Color.WHITE);
        btnDone.setOnClickListener(v -> {
            if (mCallback != null) mCallback.onCloseRequested();
        });
        footer.addView(btnDone);

        TextView resizeHandle = new TextView(getContext());
        resizeHandle.setText("◢");
        resizeHandle.setTextSize(18);
        resizeHandle.setTextColor(HudInspectorUi.COLOR_TEXT_MUTED);
        resizeHandle.setGravity(Gravity.CENTER);
        resizeHandle.setContentDescription(getContext().getString(R.string.hud_resize_panel));
        resizeHandle.setOnTouchListener(new OnTouchListener() {
            private float startX, startY;
            private int startWidth, startHeight;
            @Override
            public boolean onTouch(View v, MotionEvent event) {
                switch (event.getActionMasked()) {
                    case MotionEvent.ACTION_DOWN:
                        startX = event.getRawX();
                        startY = event.getRawY();
                        startWidth = getWidth();
                        startHeight = getHeight();
                        return true;
                    case MotionEvent.ACTION_MOVE:
                        View parent = (View) getParent();
                        if (parent == null || parent.getWidth() <= 0 || parent.getHeight() <= 0) return true;
                        mUserPanelWidth = Math.max(Math.min(dp(320), parent.getWidth()),
                                Math.min(parent.getWidth(), startWidth + Math.round(event.getRawX() - startX)));
                        mUserPanelHeight = Math.max(Math.min(dp(200), parent.getHeight()),
                                Math.min(parent.getHeight(), startHeight + Math.round(event.getRawY() - startY)));
                        adaptSize(parent.getWidth(), parent.getHeight());
                        return true;
                    default:
                        return true;
                }
            }
        });
        footer.addView(resizeHandle, new LayoutParams(dp(28), dp(32)));

        addView(footer, new LayoutParams(LayoutParams.MATCH_PARENT, dp(48)));
        selectTab(0);
    }

    public boolean isPreviewing() {
        return mIsPreviewing;
    }

    public void showPreview(boolean preview) {
        mIsPreviewing = preview;
        if (preview) {
            animate().alpha(0.0f).setDuration(120).withEndAction(() -> {
                if (mIsPreviewing) setVisibility(INVISIBLE);
            }).start();
        } else {
            setVisibility(VISIBLE);
            animate().alpha(1.0f).setDuration(120).start();
        }
    }

    public void exitPreview() {
        showPreview(false);
    }

    private Button createFooterButton(String text, int bgColor, int textColor) {
        Button b = new Button(getContext(), null, android.R.attr.buttonBarButtonStyle);
        b.setText(text);
        b.setTextSize(11);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setTextColor(textColor);
        b.setAllCaps(false);
        b.setSingleLine(true);
        b.setAutoSizeTextTypeUniformWithConfiguration(8, 11, 1, TypedValue.COMPLEX_UNIT_SP);
        b.setMinWidth(0);
        b.setMinHeight(0);
        b.setStateListAnimator(null);
        b.setPadding(dp(2), dp(6), dp(2), dp(6));

        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(0f);
        bg.setColor(bgColor);
        if (bgColor == HudInspectorUi.COLOR_BODY_BG) {
            bg.setStroke(dp(1), HudInspectorUi.COLOR_INK);
        }
        b.setBackground(bg);

        LayoutParams lp = new LayoutParams(0, dp(32), 1f);
        lp.leftMargin = dp(4);
        b.setLayoutParams(lp);
        return b;
    }

    private void selectTab(int index) {
        mCurrentTab = index;
        for (int i = 0; i < mTabButtons.length; i++) {
            boolean active = (i == index);
            TextView tb = mTabButtons[i];
            if (active) {
                tb.setBackgroundResource(R.drawable.bg_accordion_open);
                tb.setTextColor(HudInspectorUi.COLOR_TAB_ACTIVE);
            } else {
                tb.setBackgroundColor(Color.TRANSPARENT);
                tb.setTextColor(HudInspectorUi.COLOR_TEXT_MUTED);
            }
        }

        mTransformTab.getView().setVisibility(index == 0 ? VISIBLE : GONE);
        mLabelTab.getView().setVisibility(index == 1 ? VISIBLE : GONE);
        mEventTab.getView().setVisibility(index == 2 ? VISIBLE : GONE);
        mStyleTab.getView().setVisibility(index == 3 ? VISIBLE : GONE);
    }

    public void adaptSize(int parentW, int parentH) {
        if (parentW <= 0 || parentH <= 0) return;
        boolean isLandscape = (parentW > parentH);
        int targetW = mUserPanelWidth > 0 ? mUserPanelWidth : dp(isLandscape ? 480 : 370);
        int targetH = mUserPanelHeight > 0 ? mUserPanelHeight : dp(isLandscape ? 280 : 380);
        targetW = Math.max(1, Math.min(parentW, targetW));
        targetH = Math.max(1, Math.min(parentH, targetH));
        ViewGroup.LayoutParams lp = getLayoutParams();
        if (lp != null && (lp.width != targetW || lp.height != targetH)) {
            lp.width = targetW;
            lp.height = targetH;
            setLayoutParams(lp);
        }

        if (mSidebarContainer != null) {
            ViewGroup.LayoutParams sLp = mSidebarContainer.getLayoutParams();
            int sw = dp(isLandscape ? 116 : 100);
            if (sLp != null && sLp.width != sw) {
                sLp.width = sw;
                mSidebarContainer.setLayoutParams(sLp);
            }
        }

        if (mTransformTab != null) {
            mTransformTab.adaptColumns(targetW >= dp(440));
        }
    }

    public void bindButton(HudButton b) {
        this.mActiveButton = b;
        if (b == null) {
            setVisibility(GONE);
            return;
        }
        setVisibility(VISIBLE);

        View p = (View) getParent();
        if (p != null && p.getWidth() > 0 && p.getHeight() > 0) {
            adaptSize(p.getWidth(), p.getHeight());
        }

        boolean isSpecialControl = HudButton.WIDGET_DPAD.equals(b.widgetType)
                || HudButton.WIDGET_TOUCHPAD.equals(b.widgetType)
                || HudButton.WIDGET_SCROLLBAR.equals(b.widgetType)
                || HudButton.WIDGET_GROUP.equals(b.widgetType);
        if (mTabButtons != null && mTabButtons.length > 1) {
            mTabButtons[1].setVisibility(isSpecialControl ? GONE : VISIBLE);
            if (isSpecialControl && mCurrentTab == 1) {
                selectTab(0);
            }
        }

        boolean isGroup = HudButton.WIDGET_GROUP.equals(b.widgetType);
        if (mTabButtons != null && mTabButtons.length > 2) {
            mTabButtons[2].setVisibility(isGroup ? GONE : VISIBLE);
            if (isGroup && mCurrentTab == 2) {
                selectTab(0);
            }
        }

        mIsProgrammaticChange = true;
        try {
            mTransformTab.bind(b);
            mLabelTab.bind(b);
            mEventTab.bind(b);
            mStyleTab.bind(b);
        } finally {
            mIsProgrammaticChange = false;
        }
    }

    public static String labelForEvdev(Context context, int keycode) {
        if (keycode <= 0) return context.getString(R.string.hud_none);
        switch (keycode) {
            case 1: return "ESC";
            case 14: return "BKSP";
            case 15: return "TAB";
            case 28: return "ENTER";
            case 29: case 97: return "CTRL";
            case 42: case 54: return "SHIFT";
            case 56: case 100: return "ALT";
            case 57: return "SPACE";
            case 125: case 126: return "SUPER";
            case 102: return "HOME";
            case 103: return "UP";
            case 104: return "PGUP";
            case 105: return "LEFT";
            case 106: return "RIGHT";
            case 107: return "END";
            case 108: return "DOWN";
            case 109: return "PGDN";
            case 110: return "INS";
            case 111: return "DEL";
            case 58: return "CAPS";
            case 2: return "1"; case 3: return "2"; case 4: return "3";
            case 5: return "4"; case 6: return "5"; case 7: return "6";
            case 8: return "7"; case 9: return "8"; case 10: return "9"; case 11: return "0";
            case 59: return "F1"; case 60: return "F2"; case 61: return "F3";
            case 62: return "F4"; case 63: return "F5"; case 64: return "F6";
            case 65: return "F7"; case 66: return "F8"; case 67: return "F9";
            case 68: return "F10"; case 87: return "F11"; case 88: return "F12";
            case 12: return "-"; case 13: return "=";
            case 26: return "["; case 27: return "]";
            case 43: return "\\"; case 39: return ";";
            case 40: return "'"; case 41: return "`";
            case 51: return ","; case 52: return "."; case 53: return "/";
            default:
                if (keycode >= 16 && keycode <= 25) {
                    String[] row1 = {"Q","W","E","R","T","Y","U","I","O","P"};
                    return row1[keycode - 16];
                }
                if (keycode >= 30 && keycode <= 38) {
                    String[] row2 = {"A","S","D","F","G","H","J","K","L"};
                    return row2[keycode - 30];
                }
                if (keycode >= 44 && keycode <= 50) {
                    String[] row3 = {"Z","X","C","V","B","N","M"};
                    return row3[keycode - 44];
                }
                return "KEY_" + keycode;
        }
    }

    private static final class Dots2x2View extends View {
        private final Paint mPaint = new Paint(Paint.ANTI_ALIAS_FLAG);

        Dots2x2View(Context context) {
            super(context);
            mPaint.setColor(HudInspectorUi.COLOR_TEXT_MUTED);
            mPaint.setStyle(Paint.Style.FILL);
        }

        @Override
        protected void onDraw(Canvas canvas) {
            super.onDraw(canvas);
            float w = getWidth();
            float h = getHeight();
            float r = Math.min(w, h) * 0.12f;
            float c1 = w * 0.3f;
            float c2 = w * 0.7f;
            float r1 = h * 0.3f;
            float r2 = h * 0.7f;
            canvas.drawCircle(c1, r1, r, mPaint);
            canvas.drawCircle(c2, r1, r, mPaint);
            canvas.drawCircle(c1, r2, r, mPaint);
            canvas.drawCircle(c2, r2, r, mPaint);
        }
    }
}
