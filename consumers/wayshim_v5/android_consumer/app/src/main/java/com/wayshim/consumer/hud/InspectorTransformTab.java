package com.wayshim.consumer.hud;

import android.content.Context;
import android.graphics.Typeface;
import android.view.View;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.TextView;

import com.wayshim.consumer.R;

/** Transform tab (Width, Height, Corner Radius, Corner Shape) for {@link HudPropertyInspectorView}. */
final class InspectorTransformTab {
    private final ScrollView mRoot;
    private final View mHeightRow;
    private final SeekBar mWidthSeekBar;
    private final TextView mWidthBadge;
    private final SeekBar mHeightSeekBar;
    private final TextView mHeightBadge;
    private final View mCornerRow;
    private final SeekBar mCornerSeekBar;
    private final TextView mCornerBadge;
    private final TextView mShapeTitle;
    private final HudCornerShapePickerView mShapePickerView;

    InspectorTransformTab(Context ctx, HudInspectorUi.Host host, boolean aspectRatioLocked) {
        LinearLayout content = HudInspectorUi.createTabContent(ctx);

        mWidthSeekBar = new SeekBar(ctx);
        mWidthBadge = HudInspectorUi.createBadgeTextView(ctx, "75px ✎");
        mHeightSeekBar = new SeekBar(ctx);
        mHeightBadge = HudInspectorUi.createBadgeTextView(ctx, "75px ✎");

        content.addView(HudInspectorUi.createSliderRow(
                ctx, host, ctx.getString(R.string.hud_editor_width), mWidthSeekBar, mWidthBadge,
                HudInspectorUi.SIZE_MIN_DP, HudInspectorUi.SIZE_MAX_DP, "px", val -> {
                    HudButton b = host.activeButton();
                    if (b == null) return;
                    b.widthDp = val;
                    if (aspectRatioLocked || HudButton.WIDGET_DPAD.equals(b.widgetType)) {
                        b.heightDp = val;
                        HudInspectorUi.syncSliderAndBadge(mHeightSeekBar, mHeightBadge, val, HudInspectorUi.SIZE_MIN_DP, "px");
                    }
                    host.notifyModelChanged();
                }));

        mHeightRow = HudInspectorUi.createSliderRow(
                ctx, host, ctx.getString(R.string.hud_editor_height), mHeightSeekBar, mHeightBadge,
                HudInspectorUi.SIZE_MIN_DP, HudInspectorUi.SIZE_MAX_DP, "px", val -> {
                    HudButton b = host.activeButton();
                    if (b == null) return;
                    b.heightDp = val;
                    if (aspectRatioLocked || HudButton.WIDGET_DPAD.equals(b.widgetType)) {
                        b.widthDp = val;
                        HudInspectorUi.syncSliderAndBadge(mWidthSeekBar, mWidthBadge, val, HudInspectorUi.SIZE_MIN_DP, "px");
                    }
                    host.notifyModelChanged();
                });
        content.addView(mHeightRow);

        mCornerSeekBar = new SeekBar(ctx);
        mCornerBadge = HudInspectorUi.createBadgeTextView(ctx, "8dp ✎");
        mCornerRow = HudInspectorUi.createSliderRow(
                ctx, host, ctx.getString(R.string.hud_editor_corner_radius), mCornerSeekBar, mCornerBadge,
                0, 50, "dp", val -> {
                    HudButton b = host.activeButton();
                    if (b == null) return;
                    b.cornerRadiusDp = val;
                    host.notifyModelChanged();
                });
        content.addView(mCornerRow);

        mShapeTitle = new TextView(ctx);
        mShapeTitle.setText(ctx.getString(R.string.hud_editor_corner_shape));
        mShapeTitle.setTextColor(HudInspectorUi.COLOR_INK);
        mShapeTitle.setTextSize(12);
        mShapeTitle.setTypeface(Typeface.SERIF, Typeface.BOLD);
        mShapeTitle.setPadding(0, HudInspectorUi.dp(ctx, 8), 0, HudInspectorUi.dp(ctx, 4));
        content.addView(mShapeTitle);

        mShapePickerView = new HudCornerShapePickerView(ctx);
        mShapePickerView.setOnShapeSelectedListener(shape -> {
            HudButton b = host.activeButton();
            if (b != null) {
                b.cornerShape = shape;
                host.notifyModelChanged();
            }
        });
        content.addView(mShapePickerView);

        mRoot = HudInspectorUi.createTabScrollView(ctx, content);
    }

    ScrollView getView() {
        return mRoot;
    }

    void adaptColumns(boolean wide) {
        if (mShapePickerView != null) {
            mShapePickerView.setColumnCountForOrientation(wide);
        }
    }

    void bind(HudButton b) {
        int sizeMax = HudInspectorUi.sizeMaxDp(b);
        mWidthSeekBar.setMax(sizeMax - HudInspectorUi.SIZE_MIN_DP);
        mHeightSeekBar.setMax(sizeMax - HudInspectorUi.SIZE_MIN_DP);
        HudInspectorUi.syncSliderAndBadge(mWidthSeekBar, mWidthBadge, b.widthDp, HudInspectorUi.SIZE_MIN_DP, "px");
        HudInspectorUi.syncSliderAndBadge(mHeightSeekBar, mHeightBadge, b.heightDp, HudInspectorUi.SIZE_MIN_DP, "px");
        HudInspectorUi.syncSliderAndBadge(mCornerSeekBar, mCornerBadge, b.cornerRadiusDp, 0, "dp");

        boolean isDpad = HudButton.WIDGET_DPAD.equals(b.widgetType);
        mCornerRow.setVisibility(isDpad ? View.GONE : View.VISIBLE);
        mShapeTitle.setVisibility(isDpad ? View.GONE : View.VISIBLE);
        mShapePickerView.setVisibility(isDpad ? View.GONE : View.VISIBLE);
        mHeightRow.setVisibility(isDpad ? View.GONE : View.VISIBLE);
        mShapePickerView.setSelectedShape(b.cornerShape > 0 ? b.cornerShape : HudButton.CORNER_ALL);
    }
}
