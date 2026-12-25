package com.wayshim.consumer.hud;

import android.content.Context;
import android.graphics.Color;
import android.graphics.Typeface;
import android.text.TextUtils;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Switch;
import android.widget.TextView;

import com.wayshim.consumer.EditorialUi;
import com.wayshim.consumer.R;

/** Style tab (Opacity, Haptics, Colors, Border, Control Style) for {@link HudPropertyInspectorView}. */
final class InspectorStyleTab {
    private final HudInspectorUi.Host mHost;
    private final ScrollView mRoot;
    private final SeekBar mOpacitySeekBar;
    private final TextView mOpacityBadge;
    private final SeekBar mBorderWidthSeekBar;
    private final TextView mBorderWidthBadge;
    private final Switch mHapticSwitch;
    private final LinearLayout mStyleVariantSection;
    private final LinearLayout mStyleVariantRow;

    InspectorStyleTab(Context ctx, HudInspectorUi.Host host) {
        mHost = host;
        LinearLayout content = HudInspectorUi.createTabContent(ctx);

        mOpacitySeekBar = new SeekBar(ctx);
        mOpacityBadge = HudInspectorUi.createBadgeTextView(ctx, "85% ✎");
        content.addView(HudInspectorUi.createSliderRow(
                ctx, host, ctx.getString(R.string.hud_editor_opacity), mOpacitySeekBar, mOpacityBadge,
                0, 100, "%", val -> {
                    HudButton b = host.activeButton();
                    if (b != null) {
                        b.opacity = val / 100f;
                        host.notifyModelChanged();
                    }
                }));

        mHapticSwitch = EditorialUi.createSwitch(ctx, false, (v, checked) -> {
            HudButton b = host.activeButton();
            if (host.isProgrammaticChange() || b == null) return;
            b.hapticEnabled = checked;
            host.notifyModelChanged();
        });
        mHapticSwitch.setText(R.string.hud_haptic_feedback);
        mHapticSwitch.setTextColor(HudInspectorUi.COLOR_INK);
        mHapticSwitch.setTextSize(12);
        mHapticSwitch.setTypeface(Typeface.DEFAULT_BOLD);
        mHapticSwitch.setPadding(0, HudInspectorUi.dp(ctx, 10), 0, HudInspectorUi.dp(ctx, 10));
        content.addView(mHapticSwitch);

        content.addView(HudInspectorUi.createSectionHeader(ctx, ctx.getString(R.string.hud_editor_background_color)));
        content.addView(HudInspectorUi.createColorSwatchRow(
                ctx, host,
                new int[]{HudButton.DEFAULT_BG_COLOR, 0xCC22252C, 0xBA525866, 0xCCF5F2F8, 0xCC5B1987},
                28, 10, false, (b, c) -> b.bgColor = c));

        mBorderWidthSeekBar = new SeekBar(ctx);
        mBorderWidthBadge = HudInspectorUi.createBadgeTextView(ctx, "1dp ✎");
        content.addView(HudInspectorUi.createSliderRow(
                ctx, host, ctx.getString(R.string.hud_editor_border_stroke), mBorderWidthSeekBar, mBorderWidthBadge,
                0, 10, "dp", val -> {
                    HudButton b = host.activeButton();
                    if (b != null) {
                        b.borderStrokeWidthDp = val;
                        host.notifyModelChanged();
                    }
                }));

        content.addView(HudInspectorUi.createSectionHeader(ctx, ctx.getString(R.string.hud_editor_border_color)));
        content.addView(HudInspectorUi.createColorSwatchRow(
                ctx, host,
                new int[]{HudButton.DEFAULT_BORDER_COLOR, 0xFFFFFFFF, 0xCC121212, HudButton.DEFAULT_ACTIVE_COLOR, 0xFFA39CB8, 0x00000000},
                26, 8, true, (b, c) -> b.borderColor = c));

        mStyleVariantSection = new LinearLayout(ctx);
        mStyleVariantSection.setOrientation(LinearLayout.VERTICAL);
        mStyleVariantSection.addView(HudInspectorUi.createSectionHeader(ctx, ctx.getString(R.string.hud_editor_control_style)));
        mStyleVariantRow = createStyleVariantsRow(ctx);
        mStyleVariantSection.addView(mStyleVariantRow);
        content.addView(mStyleVariantSection);

        mRoot = HudInspectorUi.createTabScrollView(ctx, content);
    }

    ScrollView getView() {
        return mRoot;
    }

    void bind(HudButton b) {
        HudInspectorUi.syncSliderAndBadge(mOpacitySeekBar, mOpacityBadge, Math.round(b.opacity * 100), 0, "%");
        HudInspectorUi.syncSliderAndBadge(mBorderWidthSeekBar, mBorderWidthBadge, b.borderStrokeWidthDp, 0, "dp");
        mHapticSwitch.setChecked(b.hapticEnabled);

        boolean hasStyleVariant = HudButton.WIDGET_DPAD.equals(b.widgetType)
                || HudButton.WIDGET_TOUCHPAD.equals(b.widgetType)
                || HudButton.WIDGET_SCROLLBAR.equals(b.widgetType);
        mStyleVariantSection.setVisibility(hasStyleVariant ? View.VISIBLE : View.GONE);
        updateStyleVariantButtons(b);
    }

    private LinearLayout createStyleVariantsRow(Context ctx) {
        LinearLayout row = new LinearLayout(ctx);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setPadding(0, HudInspectorUi.dp(ctx, 4), 0, HudInspectorUi.dp(ctx, 4));

        String[] variants = new String[]{
                ctx.getString(R.string.hud_editor_style_flat),
                ctx.getString(R.string.hud_editor_style_bevel),
                ctx.getString(R.string.hud_editor_style_glass)
        };
        for (int v = 0; v < variants.length; v++) {
            final int varIdx = v;
            Button b = EditorialUi.createCompactButton(ctx, variants[v], R.style.EditorialButtonSecondary);
            b.setTextSize(10.5f);
            b.setSingleLine(true);
            b.setEllipsize(TextUtils.TruncateAt.END);
            b.setMinHeight(HudInspectorUi.dp(ctx, 32));
            b.setPadding(HudInspectorUi.dp(ctx, 6), HudInspectorUi.dp(ctx, 4),
                    HudInspectorUi.dp(ctx, 6), HudInspectorUi.dp(ctx, 4));
            b.setOnClickListener(view -> {
                HudButton active = mHost.activeButton();
                if (active != null) {
                    active.styleVariant = varIdx;
                    mHost.notifyModelChanged();
                    updateStyleVariantButtons(active);
                }
            });
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, HudInspectorUi.dp(ctx, 34), 1f);
            if (v > 0) lp.leftMargin = HudInspectorUi.dp(ctx, 6);
            row.addView(b, lp);
        }
        return row;
    }

    private void updateStyleVariantButtons(HudButton activeBtn) {
        if (mStyleVariantRow == null || activeBtn == null) return;
        int sel = activeBtn.styleVariant;
        for (int i = 0; i < mStyleVariantRow.getChildCount(); i++) {
            View child = mStyleVariantRow.getChildAt(i);
            if (child instanceof Button) {
                boolean active = (i == sel);
                Button btn = (Button) child;
                btn.setBackgroundResource(active ? R.drawable.btn_editorial_primary : R.drawable.btn_editorial_secondary);
                btn.setTextColor(active ? Color.WHITE : HudInspectorUi.COLOR_INK);
            }
        }
    }
}
