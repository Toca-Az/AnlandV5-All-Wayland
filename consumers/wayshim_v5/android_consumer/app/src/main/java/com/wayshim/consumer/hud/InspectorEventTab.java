package com.wayshim.consumer.hud;

import android.content.Context;
import android.content.res.ColorStateList;
import android.content.res.Configuration;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Switch;
import android.widget.TextView;

import com.wayshim.consumer.EditorialUi;
import com.wayshim.consumer.R;

/** Event tab (Primary/Popup/Long-press bindings, Super Gesture / D-Pad directions, Pointer settings). */
final class InspectorEventTab {
    private final Context mCtx;
    private final HudInspectorUi.Host mHost;
    private final ScrollView mRoot;

    private final View mSectionPrimaryAction;
    private final View mSectionPopupAction;
    private final View mSectionLongPressAction;
    private final RadioGroup mSendModeGroup;
    private final Button mBtnPickMainAction;
    private final Button mBtnPickPopupAction;
    private final Button mBtnPickLongPressAction;
    private final RadioButton mSendImmediately;
    private final RadioButton mSendOnRelease;
    private final Switch mRepeatSwitch;
    private final View mLongPressDelayRow;
    private final LinearLayout mSuperGestureOptions;
    private final Button mBtnPickSwipeLeft;
    private final Button mBtnPickSwipeRight;
    private final Button mBtnPickSwipeUp;
    private final Button mBtnPickSwipeDown;
    private final LinearLayout mTrackPointOptions;
    private final Button mBtnTrackPointMode;

    InspectorEventTab(Context ctx, HudInspectorUi.Host host) {
        mCtx = ctx;
        mHost = host;
        LinearLayout content = HudInspectorUi.createTabContent(ctx);

        mSectionPrimaryAction = HudInspectorUi.createSectionHeader(ctx, ctx.getString(R.string.hud_editor_primary_action));
        content.addView(mSectionPrimaryAction);
        mBtnPickMainAction = HudInspectorUi.createBadgeButton(ctx, ctx.getString(R.string.hud_unassigned));
        mBtnPickMainAction.setOnClickListener(v -> host.onPickAction(0));
        content.addView(mBtnPickMainAction);

        boolean isLandscape = ctx.getResources().getConfiguration().orientation
                == Configuration.ORIENTATION_LANDSCAPE;
        mSendModeGroup = new RadioGroup(ctx);
        mSendModeGroup.setOrientation(isLandscape ? LinearLayout.HORIZONTAL : LinearLayout.VERTICAL);
        mSendImmediately = createTriggerRadio(ctx, R.string.hud_send_immediately);
        mSendOnRelease = createTriggerRadio(ctx, R.string.hud_send_on_release);
        mSendModeGroup.addView(mSendImmediately);
        mSendModeGroup.addView(mSendOnRelease);
        mSendModeGroup.setOnCheckedChangeListener((group, checkedId) -> {
            HudButton b = host.activeButton();
            if (host.isProgrammaticChange() || b == null) return;
            b.sendOnRelease = (checkedId == mSendOnRelease.getId());
            host.notifyModelChanged();
        });
        content.addView(mSendModeGroup);

        mRepeatSwitch = EditorialUi.createSwitch(ctx, false, (v, checked) -> {
            HudButton b = host.activeButton();
            if (host.isProgrammaticChange() || b == null || b.action == null) return;
            b.action.repeat = checked;
            host.notifyModelChanged();
        });
        mRepeatSwitch.setText(R.string.hud_hold_to_repeat);
        mRepeatSwitch.setTextColor(HudInspectorUi.COLOR_INK);
        mRepeatSwitch.setTextSize(11.5f);
        content.addView(mRepeatSwitch);

        mSectionPopupAction = HudInspectorUi.createSectionHeader(ctx, ctx.getString(R.string.hud_editor_popup_action));
        content.addView(mSectionPopupAction);
        mBtnPickPopupAction = HudInspectorUi.createBadgeButton(ctx, ctx.getString(R.string.hud_none));
        mBtnPickPopupAction.setOnClickListener(v -> host.onPickAction(1));
        content.addView(mBtnPickPopupAction);

        mSectionLongPressAction = HudInspectorUi.createSectionHeader(ctx, ctx.getString(R.string.hud_long_press_action));
        content.addView(mSectionLongPressAction);
        mBtnPickLongPressAction = HudInspectorUi.createBadgeButton(ctx, ctx.getString(R.string.hud_none));
        mBtnPickLongPressAction.setOnClickListener(v -> host.onPickAction(6));
        content.addView(mBtnPickLongPressAction);

        SeekBar longPressSeekBar = new SeekBar(ctx);
        TextView longPressBadge = HudInspectorUi.createBadgeTextView(ctx, "1000ms");
        mLongPressDelayRow = HudInspectorUi.createSliderRow(
                ctx, host, ctx.getString(R.string.hud_long_press_delay), longPressSeekBar, longPressBadge,
                HudButton.LONG_PRESS_MIN_MS, HudButton.LONG_PRESS_MAX_MS, "ms", val -> {
                    HudButton b = host.activeButton();
                    if (b != null) {
                        b.longPressMs = val;
                        host.notifyModelChanged();
                    }
                });
        content.addView(mLongPressDelayRow);

        mSuperGestureOptions = new LinearLayout(ctx);
        mSuperGestureOptions.setOrientation(LinearLayout.VERTICAL);
        mSuperGestureOptions.addView(HudInspectorUi.createSectionHeader(ctx, ctx.getString(R.string.hud_editor_direction_actions)));
        mBtnPickSwipeLeft = HudInspectorUi.createBadgeButton(ctx, ctx.getString(R.string.hud_direction_left));
        mBtnPickSwipeLeft.setOnClickListener(v -> host.onPickAction(2));
        mBtnPickSwipeRight = HudInspectorUi.createBadgeButton(ctx, ctx.getString(R.string.hud_direction_right));
        mBtnPickSwipeRight.setOnClickListener(v -> host.onPickAction(3));
        mBtnPickSwipeUp = HudInspectorUi.createBadgeButton(ctx, ctx.getString(R.string.hud_direction_up));
        mBtnPickSwipeUp.setOnClickListener(v -> host.onPickAction(4));
        mBtnPickSwipeDown = HudInspectorUi.createBadgeButton(ctx, ctx.getString(R.string.hud_direction_down));
        mBtnPickSwipeDown.setOnClickListener(v -> host.onPickAction(5));
        mSuperGestureOptions.addView(mBtnPickSwipeUp);
        mSuperGestureOptions.addView(mBtnPickSwipeDown);
        mSuperGestureOptions.addView(mBtnPickSwipeLeft);
        mSuperGestureOptions.addView(mBtnPickSwipeRight);
        content.addView(mSuperGestureOptions);

        mTrackPointOptions = new LinearLayout(ctx);
        mTrackPointOptions.setOrientation(LinearLayout.VERTICAL);
        mTrackPointOptions.addView(HudInspectorUi.createSectionHeader(ctx, ctx.getString(R.string.hud_editor_pointer_settings)));
        mBtnTrackPointMode = HudInspectorUi.createBadgeButton(
                ctx, ctx.getString(R.string.hud_editor_mode_format, ctx.getString(R.string.hud_mode_mouse)));
        mBtnTrackPointMode.setOnClickListener(v -> toggleTrackPointMode());
        mTrackPointOptions.addView(mBtnTrackPointMode);

        SeekBar trackSensitivitySeekBar = new SeekBar(ctx);
        TextView trackSensitivityBadge = HudInspectorUi.createBadgeTextView(ctx, "1.5x");
        mTrackPointOptions.addView(HudInspectorUi.createSliderRow(
                ctx, host, ctx.getString(R.string.hud_editor_sensitivity), trackSensitivitySeekBar, trackSensitivityBadge,
                5, 30, "x", val -> {
                    HudButton b = host.activeButton();
                    if (b != null) {
                        b.trackpointSensitivity = val / 10f;
                        host.notifyModelChanged();
                    }
                }));
        content.addView(mTrackPointOptions);

        mRoot = HudInspectorUi.createTabScrollView(ctx, content);
    }

    private static RadioButton createTriggerRadio(Context ctx, int textRes) {
        RadioButton rb = new RadioButton(ctx);
        rb.setText(textRes);
        rb.setTextColor(HudInspectorUi.COLOR_INK);
        rb.setTextSize(11.5f);
        rb.setButtonTintList(ColorStateList.valueOf(HudInspectorUi.COLOR_TAB_ACTIVE));
        return rb;
    }

    ScrollView getView() {
        return mRoot;
    }

    void bind(HudButton b) {
        boolean isDpad = HudButton.WIDGET_DPAD.equals(b.widgetType);
        boolean isTouchpadOrScrollbar = HudButton.WIDGET_TOUCHPAD.equals(b.widgetType)
                || HudButton.WIDGET_SCROLLBAR.equals(b.widgetType);
        boolean isSuperGesture = HudButton.WIDGET_SUPER_GESTURE.equals(b.widgetType);

        int keyVis = (isTouchpadOrScrollbar || isDpad || isSuperGesture) ? View.GONE : View.VISIBLE;
        mSectionPrimaryAction.setVisibility(keyVis);
        mBtnPickMainAction.setVisibility(keyVis);
        mSendModeGroup.setVisibility(keyVis);
        mRepeatSwitch.setVisibility(keyVis);
        mSectionPopupAction.setVisibility(keyVis);
        mBtnPickPopupAction.setVisibility(keyVis);
        mSectionLongPressAction.setVisibility(keyVis);
        mBtnPickLongPressAction.setVisibility(keyVis);
        mLongPressDelayRow.setVisibility(keyVis);

        mBtnPickMainAction.setText(HudInspectorUi.formatActionBadge(mCtx, b.action));
        mBtnPickPopupAction.setText(HudInspectorUi.formatActionBadge(mCtx, b.popupAction));
        mBtnPickLongPressAction.setText(HudInspectorUi.formatActionBadge(mCtx, b.longPressAction));

        mSendOnRelease.setChecked(b.sendOnRelease);
        mSendImmediately.setChecked(!b.sendOnRelease);
        if (b.action != null) {
            mRepeatSwitch.setChecked(b.action.repeat);
        }

        boolean isSuper = isSuperGesture || isDpad;
        mSuperGestureOptions.setVisibility(isSuper ? View.VISIBLE : View.GONE);
        if (isSuper) {
            String prefix = mCtx.getString(isDpad ? R.string.hud_editor_widget_dpad : R.string.hud_editor_swipe_prefix);
            mBtnPickSwipeUp.setText(mCtx.getString(R.string.hud_editor_direction_action, prefix, mCtx.getString(R.string.hud_direction_up), HudInspectorUi.formatActionBadge(mCtx, b.directionalAction(4))));
            mBtnPickSwipeDown.setText(mCtx.getString(R.string.hud_editor_direction_action, prefix, mCtx.getString(R.string.hud_direction_down), HudInspectorUi.formatActionBadge(mCtx, b.directionalAction(5))));
            mBtnPickSwipeLeft.setText(mCtx.getString(R.string.hud_editor_direction_action, prefix, mCtx.getString(R.string.hud_direction_left), HudInspectorUi.formatActionBadge(mCtx, b.directionalAction(2))));
            mBtnPickSwipeRight.setText(mCtx.getString(R.string.hud_editor_direction_action, prefix, mCtx.getString(R.string.hud_direction_right), HudInspectorUi.formatActionBadge(mCtx, b.directionalAction(3))));
        }

        mTrackPointOptions.setVisibility(HudButton.WIDGET_TOUCHPAD.equals(b.widgetType) ? View.VISIBLE : View.GONE);
    }

    private void toggleTrackPointMode() {
        HudButton b = mHost.activeButton();
        if (b == null) return;
        boolean mouse = HudButton.MODE_MOUSE.equals(b.trackpointMode);
        b.trackpointMode = mouse ? HudButton.MODE_SCROLL : HudButton.MODE_MOUSE;
        mBtnTrackPointMode.setText(mCtx.getString(
                R.string.hud_editor_mode_format,
                mCtx.getString(HudButton.MODE_MOUSE.equals(b.trackpointMode)
                        ? R.string.hud_mode_mouse : R.string.hud_mode_scroll)));
        mHost.notifyModelChanged();
    }
}
