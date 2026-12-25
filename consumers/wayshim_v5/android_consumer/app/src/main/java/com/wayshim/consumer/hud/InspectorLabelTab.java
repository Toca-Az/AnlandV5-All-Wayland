package com.wayshim.consumer.hud;

import android.content.Context;
import android.content.res.Configuration;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.text.Editable;
import android.text.TextWatcher;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.EditText;
import android.widget.GridLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import com.wayshim.consumer.R;

/** Label tab (Text vs Vector Icon, Alignment, Text Color) for {@link HudPropertyInspectorView}. */
final class InspectorLabelTab {
    private final Context mCtx;
    private final HudInspectorUi.Host mHost;
    private final ScrollView mRoot;
    private final View mPillText;
    private final View mPillIcon;
    private final LinearLayout mTextSection;
    private final LinearLayout mIconSection;
    private final EditText mLabelInput;
    private final Button mBtnAlignLeft;
    private final Button mBtnAlignCenter;
    private final Button mBtnAlignRight;

    InspectorLabelTab(Context ctx, HudInspectorUi.Host host) {
        mCtx = ctx;
        mHost = host;
        LinearLayout content = HudInspectorUi.createTabContent(ctx);

        LinearLayout pillSwitch = new LinearLayout(ctx);
        pillSwitch.setOrientation(LinearLayout.HORIZONTAL);
        pillSwitch.setGravity(Gravity.CENTER);
        int p2 = HudInspectorUi.dp(ctx, 2);
        pillSwitch.setPadding(p2, p2, p2, p2);
        pillSwitch.setBackgroundResource(R.drawable.bg_editorial_card);

        mPillText = createSegmentedPill(ctx.getString(R.string.hud_editor_text_pill), true, () -> setLabelMode(false));
        mPillIcon = createSegmentedPill(ctx.getString(R.string.hud_editor_icon_pill), false, () -> setLabelMode(true));
        pillSwitch.addView(mPillText, new LinearLayout.LayoutParams(0, HudInspectorUi.dp(ctx, 30), 1f));
        pillSwitch.addView(mPillIcon, new LinearLayout.LayoutParams(0, HudInspectorUi.dp(ctx, 30), 1f));
        content.addView(pillSwitch);

        mTextSection = new LinearLayout(ctx);
        mTextSection.setOrientation(LinearLayout.VERTICAL);
        mTextSection.setPadding(0, HudInspectorUi.dp(ctx, 10), 0, 0);

        TextView labelTitle = new TextView(ctx);
        labelTitle.setText(R.string.hud_display_label);
        labelTitle.setTextColor(HudInspectorUi.COLOR_INK);
        labelTitle.setTextSize(12);
        labelTitle.setTypeface(Typeface.DEFAULT_BOLD);
        mTextSection.addView(labelTitle);

        mLabelInput = new EditText(ctx);
        mLabelInput.setTextColor(HudInspectorUi.COLOR_INK);
        mLabelInput.setTextSize(14);
        mLabelInput.setSingleLine(true);
        mLabelInput.setBackgroundResource(R.drawable.bg_editorial_input);
        mLabelInput.setPadding(HudInspectorUi.dp(ctx, 12), 0, HudInspectorUi.dp(ctx, 12), 0);
        LinearLayout.LayoutParams etlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, HudInspectorUi.dp(ctx, 36));
        etlp.topMargin = HudInspectorUi.dp(ctx, 6);
        etlp.bottomMargin = HudInspectorUi.dp(ctx, 10);
        mLabelInput.setLayoutParams(etlp);
        mLabelInput.addTextChangedListener(new TextWatcher() {
            @Override public void beforeTextChanged(CharSequence s, int start, int count, int after) {}
            @Override public void onTextChanged(CharSequence s, int start, int before, int count) {}
            @Override public void afterTextChanged(Editable s) {
                if (mHost.isProgrammaticChange()) return;
                HudButton b = mHost.activeButton();
                if (b != null && !s.toString().equals(b.label)) {
                    b.label = s.toString();
                    mHost.notifyModelChanged();
                }
            }
        });
        mTextSection.addView(mLabelInput);

        mTextSection.addView(HudInspectorUi.createSectionHeader(ctx, ctx.getString(R.string.hud_editor_text_alignment)));
        LinearLayout alignRow = new LinearLayout(ctx);
        alignRow.setOrientation(LinearLayout.HORIZONTAL);
        alignRow.setPadding(0, HudInspectorUi.dp(ctx, 2), 0, HudInspectorUi.dp(ctx, 10));

        mBtnAlignLeft = createAlignButton(ctx.getString(R.string.hud_direction_left), HudButton.ALIGN_LEFT);
        mBtnAlignCenter = createAlignButton(ctx.getString(R.string.hud_editor_center), HudButton.ALIGN_CENTER);
        mBtnAlignRight = createAlignButton(ctx.getString(R.string.hud_direction_right), HudButton.ALIGN_RIGHT);
        alignRow.addView(mBtnAlignLeft, new LinearLayout.LayoutParams(0, HudInspectorUi.dp(ctx, 32), 1f));
        alignRow.addView(mBtnAlignCenter, new LinearLayout.LayoutParams(0, HudInspectorUi.dp(ctx, 32), 1f));
        alignRow.addView(mBtnAlignRight, new LinearLayout.LayoutParams(0, HudInspectorUi.dp(ctx, 32), 1f));
        mTextSection.addView(alignRow);

        mTextSection.addView(HudInspectorUi.createSectionHeader(ctx, ctx.getString(R.string.hud_editor_text_color)));
        mTextSection.addView(HudInspectorUi.createColorSwatchRow(
                ctx, host,
                new int[]{0xFFFFFFFF, 0xFFA39CB8, 0xFF80DEEA, 0xFFF38BA8, 0xFFF9E2AF, 0xFFA6E3A1},
                28, 10, false, (b, c) -> b.textColor = c));
        content.addView(mTextSection);

        mIconSection = new LinearLayout(ctx);
        mIconSection.setOrientation(LinearLayout.VERTICAL);
        mIconSection.setPadding(0, HudInspectorUi.dp(ctx, 10), 0, 0);
        mIconSection.addView(HudInspectorUi.createSectionHeader(ctx, ctx.getString(R.string.hud_editor_select_icon)));
        buildIconPresetsGrid(mIconSection);
        content.addView(mIconSection);

        mRoot = HudInspectorUi.createTabScrollView(ctx, content);
    }

    ScrollView getView() {
        return mRoot;
    }

    void bind(HudButton b) {
        mLabelInput.setText(b.label != null ? b.label : "");
        boolean hasIcon = b.iconId != null && !HudVectorIcons.ICON_NONE.equals(b.iconId) && !b.iconId.isEmpty();
        updateSegmentedPill(mPillText, !hasIcon);
        updateSegmentedPill(mPillIcon, hasIcon);
        mTextSection.setVisibility(!hasIcon ? View.VISIBLE : View.GONE);
        mIconSection.setVisibility(hasIcon ? View.VISIBLE : View.GONE);
        updateAlignButtons(b);
    }

    private View createSegmentedPill(String title, boolean active, Runnable onClick) {
        TextView tv = new TextView(mCtx);
        tv.setText(title);
        tv.setTextSize(11.5f);
        tv.setTypeface(Typeface.DEFAULT_BOLD);
        tv.setGravity(Gravity.CENTER);
        tv.setClickable(true);
        tv.setOnClickListener(v -> onClick.run());
        updateSegmentedPill(tv, active);
        return tv;
    }

    private void updateSegmentedPill(View view, boolean active) {
        if (!(view instanceof TextView)) return;
        TextView tv = (TextView) view;
        tv.setBackgroundColor(active ? HudInspectorUi.COLOR_TAB_ACTIVE : Color.TRANSPARENT);
        tv.setTextColor(active ? Color.WHITE : HudInspectorUi.COLOR_TEXT_MUTED);
    }

    private void setLabelMode(boolean isIcon) {
        HudButton b = mHost.activeButton();
        if (b == null) return;
        if (isIcon) {
            if (b.iconId == null || HudVectorIcons.ICON_NONE.equals(b.iconId) || b.iconId.isEmpty()) {
                b.iconId = HudVectorIcons.ALL_ICONS[0];
            }
        } else {
            b.iconId = null;
        }
        updateSegmentedPill(mPillText, !isIcon);
        updateSegmentedPill(mPillIcon, isIcon);
        mTextSection.setVisibility(!isIcon ? View.VISIBLE : View.GONE);
        mIconSection.setVisibility(isIcon ? View.VISIBLE : View.GONE);
        mHost.notifyModelChanged();
    }

    private Button createAlignButton(String label, int alignValue) {
        Button b = new Button(mCtx, null, android.R.attr.buttonBarButtonStyle);
        b.setText(label);
        b.setTextSize(11f);
        b.setTypeface(Typeface.DEFAULT_BOLD);
        b.setAllCaps(false);
        b.setPadding(0, 0, 0, 0);
        b.setMinHeight(0);
        b.setMinimumHeight(0);
        b.setOnClickListener(v -> {
            HudButton active = mHost.activeButton();
            if (active != null) {
                active.textAlign = alignValue;
                updateAlignButtons(active);
                mHost.notifyModelChanged();
            }
        });
        return b;
    }

    private void updateAlignButtons(HudButton b) {
        if (b == null) return;
        updateAlignBtnStyle(mBtnAlignLeft, b.textAlign == HudButton.ALIGN_LEFT);
        updateAlignBtnStyle(mBtnAlignCenter, b.textAlign == HudButton.ALIGN_CENTER);
        updateAlignBtnStyle(mBtnAlignRight, b.textAlign == HudButton.ALIGN_RIGHT);
    }

    private void updateAlignBtnStyle(Button b, boolean active) {
        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(0f);
        bg.setColor(active ? HudInspectorUi.COLOR_TAB_ACTIVE : HudInspectorUi.COLOR_BODY_BG);
        bg.setStroke(HudInspectorUi.dp(mCtx, 1), active ? HudInspectorUi.COLOR_TAB_ACTIVE : HudInspectorUi.COLOR_DIVIDER);
        b.setBackground(bg);
        b.setStateListAnimator(null);
        b.setTextColor(active ? Color.WHITE : HudInspectorUi.COLOR_INK);
    }

    private void buildIconPresetsGrid(LinearLayout content) {
        for (int i = content.getChildCount() - 1; i >= 0; i--) {
            if (content.getChildAt(i) instanceof GridLayout) {
                content.removeViewAt(i);
            }
        }
        boolean isLandscape = mCtx.getResources().getConfiguration().orientation
                == Configuration.ORIENTATION_LANDSCAPE;
        GridLayout grid = new GridLayout(mCtx);
        grid.setColumnCount(isLandscape ? 4 : 3);
        grid.setAlignmentMode(GridLayout.ALIGN_BOUNDS);
        grid.addView(createIconPresetCard(HudVectorIcons.ICON_NONE, mCtx.getString(R.string.hud_editor_none_text)));
        for (int i = 0; i < HudVectorIcons.ALL_ICONS.length; i++) {
            grid.addView(createIconPresetCard(HudVectorIcons.ALL_ICONS[i], mCtx.getString(HudVectorIcons.ICON_LABELS[i])));
        }
        content.addView(grid, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
    }

    private View createIconPresetCard(String iconId, String label) {
        LinearLayout card = new LinearLayout(mCtx);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setGravity(Gravity.CENTER);
        card.setClickable(true);

        HudButton active = mHost.activeButton();
        boolean isSelected = false;
        if (active != null) {
            if (HudVectorIcons.ICON_NONE.equals(iconId)) {
                isSelected = (active.iconId == null || active.iconId.isEmpty() || HudVectorIcons.ICON_NONE.equals(active.iconId));
            } else {
                isSelected = iconId.equals(active.iconId);
            }
        }

        GradientDrawable bg = new GradientDrawable();
        bg.setCornerRadius(0f);
        bg.setColor(isSelected ? HudInspectorUi.COLOR_NESTED : HudInspectorUi.COLOR_BODY_BG);
        bg.setStroke(HudInspectorUi.dp(mCtx, isSelected ? 1.5f : 1),
                isSelected ? HudInspectorUi.COLOR_TAB_ACTIVE : HudInspectorUi.COLOR_DIVIDER);
        card.setBackground(bg);
        card.setPadding(HudInspectorUi.dp(mCtx, 4), HudInspectorUi.dp(mCtx, 6),
                HudInspectorUi.dp(mCtx, 4), HudInspectorUi.dp(mCtx, 6));

        final int iconColor = isSelected ? HudInspectorUi.COLOR_TAB_ACTIVE : HudInspectorUi.COLOR_INK;
        View iconView = new View(mCtx) {
            private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
            @Override
            protected void onDraw(Canvas canvas) {
                super.onDraw(canvas);
                p.setColor(iconColor);
                HudVectorIcons.drawIcon(canvas, iconId, getWidth() * 0.5f, getHeight() * 0.5f, getHeight() * 0.75f, p);
            }
        };
        card.addView(iconView, new LinearLayout.LayoutParams(HudInspectorUi.dp(mCtx, 28), HudInspectorUi.dp(mCtx, 24)));

        TextView tv = new TextView(mCtx);
        tv.setText(label);
        tv.setTextSize(9.5f);
        tv.setTextColor(isSelected ? HudInspectorUi.COLOR_TAB_ACTIVE : HudInspectorUi.COLOR_TEXT_MUTED);
        tv.setSingleLine(true);
        tv.setGravity(Gravity.CENTER);
        card.addView(tv);

        card.setOnClickListener(v -> {
            HudButton b = mHost.activeButton();
            if (b != null) {
                b.iconId = HudVectorIcons.ICON_NONE.equals(iconId) ? null : iconId;
                mHost.notifyModelChanged();
                buildIconPresetsGrid(mIconSection);
            }
        });

        GridLayout.LayoutParams glp = new GridLayout.LayoutParams();
        glp.width = 0;
        glp.height = HudInspectorUi.dp(mCtx, 52);
        glp.columnSpec = GridLayout.spec(GridLayout.UNDEFINED, 1f);
        int m3 = HudInspectorUi.dp(mCtx, 3);
        glp.setMargins(m3, m3, m3, m3);
        card.setLayoutParams(glp);
        return card;
    }
}
