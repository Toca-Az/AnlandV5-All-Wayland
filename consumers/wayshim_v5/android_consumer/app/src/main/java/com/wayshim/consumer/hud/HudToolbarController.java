package com.wayshim.consumer.hud;

import android.app.AlertDialog;
import android.content.Context;
import android.content.res.Configuration;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.Typeface;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;

import com.wayshim.consumer.EditorialUi;
import com.wayshim.consumer.R;

/**
 * Floating editorial toolbar and widget/layout chooser dialogs for {@link HudOverlayView}.
 */
final class HudToolbarController {

    interface Host {
        Context getContext();
        HudLayout getActiveLayout();
        int getLayoutSlot();
        boolean isEditMode();
        boolean isSnapEnabled();
        void setSnapEnabled(boolean enabled);
        void saveProfile();
        void requestExit();
        void switchLayoutSlot(int slot);
        void onLayoutModified(boolean clearSelection);
        void onWidgetAdded(HudButton b);
        void hideInspector();
    }

    private final Host mHost;

    HudToolbarController(Host host) {
        mHost = host;
    }

    LinearLayout createTopToolbar() {
        Context ctx = mHost.getContext();
        LinearLayout bar = new LinearLayout(ctx);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        bar.setBackgroundResource(R.drawable.bg_editorial_popup);
        bar.setPadding(dp(6), dp(5), dp(6), dp(5));
        bar.setElevation(0f);

        addTool(bar, ctx.getString(R.string.hud_overlay_toolbar_save),
                HudVectorIcons.ICON_SAVE, false, mHost::saveProfile);

        addTool(bar, ctx.getString(R.string.hud_overlay_toolbar_add),
                HudVectorIcons.ICON_ADD, true, this::showAddWidgetChooser);

        View btnSnap = addTool(bar, ctx.getString(R.string.hud_editor_snap),
                HudVectorIcons.ICON_SNAP, true, null);
        btnSnap.setOnClickListener(v -> {
            boolean next = !mHost.isSnapEnabled();
            mHost.setSnapEnabled(next);
            btnSnap.invalidate();
            EditorialUi.showToast(mHost.getContext(),
                    next ? R.string.hud_editor_snap_on : R.string.hud_editor_snap_off);
        });

        addTool(bar, ctx.getString(R.string.hud_overlay_toolbar_layout),
                HudVectorIcons.ICON_LAYOUT, true, this::showLayoutOptionsChooser);

        addTool(bar, ctx.getString(R.string.hud_overlay_toolbar_exit),
                HudVectorIcons.ICON_EXIT, true, mHost::requestExit);

        return bar;
    }

    LinearLayout.LayoutParams createToolButtonLayoutParams(boolean hasLeftMargin) {
        int orientation = mHost.getContext().getResources().getConfiguration().orientation;
        boolean isLandscape = (orientation == Configuration.ORIENTATION_LANDSCAPE);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(dp(36), dp(32));
        if (hasLeftMargin) lp.leftMargin = isLandscape ? dp(6) : dp(5);
        return lp;
    }

    View addTool(LinearLayout bar, CharSequence label, String iconId,
                 boolean hasLeftMargin, Runnable onClick) {
        View b = createToolButton(label.toString(), iconId);
        if (onClick != null) b.setOnClickListener(v -> onClick.run());
        bar.addView(b, createToolButtonLayoutParams(hasLeftMargin));
        return b;
    }

    static void updateToolbarButtonIcon(View buttonView, String newIconId, String contentDescription) {
        if (buttonView == null) return;
        buttonView.setContentDescription(contentDescription);
        buttonView.setTag(newIconId);
        buttonView.invalidate();
    }

    private void showLayoutOptionsChooser() {
        Context ctx = mHost.getContext();
        int orientation = ctx.getResources().getConfiguration().orientation;
        boolean isLandscape = (orientation == Configuration.ORIENTATION_LANDSCAPE);

        LinearLayout root = new LinearLayout(ctx);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(20), dp(18), dp(20), dp(16));

        View topRule = new View(ctx);
        LinearLayout.LayoutParams trLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(3));
        trLp.bottomMargin = dp(10);
        topRule.setBackgroundColor(ctx.getColor(R.color.violet));
        root.addView(topRule, trLp);

        TextView title = new TextView(ctx);
        title.setText(R.string.hud_overlay_layout_options_title);
        title.setTextColor(ctx.getColor(R.color.ink));
        title.setTextSize(17f);
        title.setTypeface(Typeface.SERIF, Typeface.BOLD);
        title.setPadding(0, 0, 0, dp(10));
        root.addView(title);

        AlertDialog dialog = new AlertDialog.Builder(ctx).setView(root).create();
        if (dialog.getWindow() != null) {
            dialog.getWindow().setBackgroundDrawableResource(R.drawable.bg_editorial_popup);
        }

        EditorialUi.addSectionHeader(root, R.string.hud_editor_select_layout, "SLOTS", true);

        LinearLayout slotRow = new LinearLayout(ctx);
        slotRow.setOrientation(LinearLayout.HORIZONTAL);
        for (int s = 0; s < 3; s++) {
            final int slotIdx = s;
            Button sb = EditorialUi.createCompactButton(ctx,
                    ctx.getString(R.string.hud_editor_layout_number, s + 1),
                    mHost.getLayoutSlot() == s ? R.style.EditorialButtonPrimary : R.style.EditorialButtonSecondary);
            sb.setTypeface(Typeface.MONOSPACE, Typeface.BOLD);
            sb.setTextSize(12f);
            sb.setOnClickListener(v -> {
                dialog.dismiss();
                mHost.switchLayoutSlot(slotIdx);
            });
            LinearLayout.LayoutParams slp = new LinearLayout.LayoutParams(0, dp(38), 1f);
            if (s > 0) slp.leftMargin = dp(6);
            slotRow.addView(sb, slp);
        }
        root.addView(slotRow);

        EditorialUi.addSectionHeader(root, R.string.hud_editor_preset_actions, "PRESETS", false);

        EditorialUi.addTextActionRow(root, R.string.hud_editor_portrait_layout, null,
                R.string.hud_editor_portrait_layout, v -> {
                    dialog.dismiss();
                    HudLayout dst = mHost.getActiveLayout();
                    dst.floatingButtons.clear();
                    HudLayout preset = HudLayoutProfile.createDefaultPortraitLayout();
                    for (HudButton b : preset.floatingButtons) dst.floatingButtons.add(b.duplicate());
                    mHost.onLayoutModified(true);
                    EditorialUi.showToast(ctx, R.string.hud_overlay_user_portrait_layout_loaded);
                });

        EditorialUi.addTextActionRow(root, R.string.hud_editor_clear_layout, null,
                R.string.hud_editor_clear_layout, v -> {
                    dialog.dismiss();
                    HudLayout dst = mHost.getActiveLayout();
                    dst.floatingButtons.clear();
                    mHost.onLayoutModified(true);
                    EditorialUi.showToast(ctx, R.string.hud_overlay_layout_cleared);
                });
        EditorialUi.addSectionEndRule(root);

        mHost.hideInspector();
        dialog.show();
        if (dialog.getWindow() != null) {
            dialog.getWindow().setLayout(dp(isLandscape ? 460 : 350), ViewGroup.LayoutParams.WRAP_CONTENT);
        }
    }

    private void showAddWidgetChooser() {
        Context ctx = mHost.getContext();
        LinearLayout root = new LinearLayout(ctx);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(20), dp(18), dp(20), dp(18));

        View topRule = new View(ctx);
        LinearLayout.LayoutParams trLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(3));
        trLp.bottomMargin = dp(10);
        topRule.setBackgroundColor(ctx.getColor(R.color.violet));
        root.addView(topRule, trLp);

        TextView title = new TextView(ctx);
        title.setText(R.string.hud_overlay_add_widget_title);
        title.setTextColor(ctx.getColor(R.color.ink));
        title.setTextSize(17f);
        title.setTypeface(Typeface.SERIF, Typeface.BOLD);
        title.setPadding(0, 0, 0, dp(12));
        root.addView(title);

        AlertDialog dialog = new AlertDialog.Builder(ctx).setView(root).create();
        if (dialog.getWindow() != null) {
            dialog.getWindow().setBackgroundDrawableResource(R.drawable.bg_editorial_popup);
        }

        LinearLayout row1 = new LinearLayout(ctx);
        row1.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rlp.bottomMargin = dp(8);
        row1.setLayoutParams(rlp);

        LinearLayout row2 = new LinearLayout(ctx);
        row2.setOrientation(LinearLayout.HORIZONTAL);
        row2.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        row1.addView(createWidgetChoiceCard(ctx, ctx.getString(R.string.hud_editor_widget_key),
                ctx.getString(R.string.hud_editor_widget_standard), () -> {
                    dialog.dismiss();
                    if (mHost.isEditMode()) addWidgetOfKind(HudButton.WidgetKind.KEY);
                }), new LinearLayout.LayoutParams(0, dp(58), 1f));

        addChoiceCard(row1, ctx, R.string.hud_editor_widget_dpad, R.string.hud_editor_widget_directional,
                () -> {
                    dialog.dismiss();
                    if (mHost.isEditMode()) addWidgetOfKind(HudButton.WidgetKind.DPAD);
                });

        addChoiceCard(row1, ctx, R.string.hud_editor_widget_touchpad, R.string.hud_editor_widget_mouse_trackpad,
                () -> {
                    dialog.dismiss();
                    if (mHost.isEditMode()) addWidgetOfKind(HudButton.WidgetKind.TOUCHPAD);
                });

        row2.addView(createWidgetChoiceCard(ctx, ctx.getString(R.string.hud_editor_widget_slider),
                ctx.getString(R.string.hud_editor_widget_scrollbar), () -> {
                    dialog.dismiss();
                    if (mHost.isEditMode()) addWidgetOfKind(HudButton.WidgetKind.SCROLLBAR);
                }), new LinearLayout.LayoutParams(0, dp(58), 1f));

        addChoiceCard(row2, ctx, R.string.hud_editor_widget_gesture, R.string.hud_editor_widget_swipe,
                () -> {
                    dialog.dismiss();
                    if (mHost.isEditMode()) addWidgetOfKind(HudButton.WidgetKind.SUPER_GESTURE);
                });

        addChoiceCard(row2, ctx, R.string.hud_editor_widget_group, R.string.hud_editor_widget_container,
                () -> {
                    dialog.dismiss();
                    if (mHost.isEditMode()) addWidgetOfKind(HudButton.WidgetKind.GROUP);
                });

        root.addView(row1);
        root.addView(row2);

        dialog.show();
        boolean isLandscape = ctx.getResources().getConfiguration().orientation
                == Configuration.ORIENTATION_LANDSCAPE;
        if (dialog.getWindow() != null) {
            dialog.getWindow().setLayout(dp(isLandscape ? 440 : 340), ViewGroup.LayoutParams.WRAP_CONTENT);
        }
    }

    private void addChoiceCard(LinearLayout row, Context ctx, int titleRes, int subRes, Runnable onClick) {
        View card = createWidgetChoiceCard(ctx, ctx.getString(titleRes), ctx.getString(subRes), onClick);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, dp(58), 1f);
        lp.leftMargin = dp(8);
        row.addView(card, lp);
    }

    private View createWidgetChoiceCard(Context ctx, String title, String subtitle, Runnable onClick) {
        LinearLayout card = new LinearLayout(ctx);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setGravity(Gravity.CENTER);
        card.setBackgroundResource(R.drawable.bg_editorial_card);
        card.setPadding(dp(6), dp(8), dp(6), dp(8));
        card.setClickable(true);
        card.setOnClickListener(v -> onClick.run());

        TextView t = new TextView(ctx);
        t.setText(title);
        t.setTextColor(ctx.getColor(R.color.ink));
        t.setTextSize(12f);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setGravity(Gravity.CENTER);
        t.setSingleLine(true);
        card.addView(t);

        TextView sub = new TextView(ctx);
        sub.setText(subtitle);
        sub.setTextColor(ctx.getColor(R.color.ink_muted));
        sub.setTextSize(9.5f);
        sub.setGravity(Gravity.CENTER);
        sub.setSingleLine(true);
        sub.setPadding(0, dp(2), 0, 0);
        card.addView(sub);

        return card;
    }

    private void addWidgetOfKind(HudButton.WidgetKind kind) {
        Context ctx = mHost.getContext();
        HudButton b = new HudButton();
        switch (kind) {
            case KEY:
                b.label = ctx.getString(R.string.hud_overlay_label_key);
                b.action = HudAction.key(1);
                b.posXPercent = 0.5f;
                b.posYPercent = 0.4f;
                break;
            case SUPER_GESTURE:
                b.widgetType = HudButton.WIDGET_SUPER_GESTURE;
                b.label = ctx.getString(R.string.hud_overlay_label_super);
                b.widthDp = 58;
                b.heightDp = 58;
                b.cornerRadiusDp = 29;
                b.posXPercent = 0.5f;
                b.posYPercent = 0.5f;
                break;
            case TRACKPOINT:
                b.widgetType = HudButton.WIDGET_TRACKPOINT;
                b.label = ctx.getString(R.string.hud_overlay_label_mouse);
                b.widthDp = 60;
                b.heightDp = 60;
                b.cornerRadiusDp = 30;
                b.posXPercent = 0.2f;
                b.posYPercent = 0.5f;
                break;
            case TOUCHPAD:
                b.widgetType = HudButton.WIDGET_TOUCHPAD;
                b.label = ctx.getString(R.string.hud_overlay_label_touchpad);
                b.widthDp = 92;
                b.heightDp = 92;
                b.cornerRadiusDp = 18;
                b.posXPercent = 0.85f;
                b.posYPercent = 0.65f;
                break;
            case SCROLLBAR:
                b.widgetType = HudButton.WIDGET_SCROLLBAR;
                b.label = ctx.getString(R.string.hud_overlay_label_scroll);
                b.trackpointMode = "vertical";
                b.widthDp = 34;
                b.heightDp = 130;
                b.cornerRadiusDp = 17;
                b.posXPercent = 0.95f;
                b.posYPercent = 0.5f;
                break;
            case DPAD:
                b.widgetType = HudButton.WIDGET_DPAD;
                b.label = ctx.getString(R.string.hud_overlay_label_dpad);
                b.widthDp = 130;
                b.heightDp = 130;
                b.cornerRadiusDp = 65;
                b.posXPercent = 0.15f;
                b.posYPercent = 0.6f;
                break;
            case GROUP:
                b.widgetType = HudButton.WIDGET_GROUP;
                b.label = ctx.getString(R.string.hud_widget_group);
                b.widthDp = 180;
                b.heightDp = 120;
                b.cornerRadiusDp = 14;
                b.padDp = 8;
                b.opacity = 0.25f;
                b.posXPercent = 0.5f;
                b.posYPercent = 0.5f;
                break;
        }
        avoidOverlap(b);
        mHost.getActiveLayout().floatingButtons.add(b);
        mHost.onWidgetAdded(b);
    }

    private void avoidOverlap(HudButton widget) {
        if (widget == null) return;
        HudLayout layout = mHost.getActiveLayout();
        final float step = 0.09f;
        for (int attempt = 0; attempt < 30; attempt++) {
            boolean clash = false;
            for (HudButton other : layout.floatingButtons) {
                if (other == widget) continue;
                if (Math.abs(other.posXPercent - widget.posXPercent) < 0.02f
                        && Math.abs(other.posYPercent - widget.posYPercent) < 0.02f) {
                    clash = true;
                    break;
                }
            }
            if (!clash) return;
            widget.posXPercent += step;
            if (widget.posXPercent > 0.94f) {
                widget.posXPercent = 0.14f;
                widget.posYPercent = Math.min(0.92f, widget.posYPercent + step);
            }
        }
    }

    private View createToolButton(String label, String iconId) {
        Context ctx = mHost.getContext();
        if (iconId == null || iconId.isEmpty()) {
            Button b = EditorialUi.createCompactButton(ctx, label, R.style.EditorialButtonSecondary);
            b.setTextSize(11f);
            b.setPadding(dp(8), dp(4), dp(8), dp(4));
            return b;
        }

        final int ink = ctx.getColor(R.color.ink);
        final int violet = ctx.getColor(R.color.violet);
        final int rule = ctx.getColor(R.color.rule);

        View iconBtn = new View(ctx) {
            private final Paint mPaint = new Paint(Paint.ANTI_ALIAS_FLAG);

            @Override
            protected void onDraw(Canvas canvas) {
                super.onDraw(canvas);
                String activeIcon = (getTag() instanceof String) ? (String) getTag() : iconId;
                boolean isExit = getContext().getString(R.string.hud_overlay_toolbar_exit).equals(label);
                mPaint.setColor(isExit ? violet : ink);
                float density = getResources().getDisplayMetrics().density;
                float iconSize = 18f * density;
                HudVectorIcons.drawIcon(canvas, activeIcon, getWidth() * 0.5f, getHeight() * 0.5f, iconSize, mPaint);

                if (HudVectorIcons.ICON_SNAP.equals(iconId)) {
                    mPaint.setStyle(Paint.Style.FILL);
                    mPaint.setColor(mHost.isSnapEnabled() ? violet : rule);
                    canvas.drawRect(getWidth() - 7f * density, 3f * density,
                            getWidth() - 3f * density, 7f * density, mPaint);
                }
            }
        };

        iconBtn.setContentDescription(label);
        iconBtn.setTag(iconId);
        iconBtn.setClickable(true);
        iconBtn.setBackgroundResource(R.drawable.bg_editorial_card);
        return iconBtn;
    }

    private int dp(int val) {
        return EditorialUi.dp(mHost.getContext(), val);
    }
}
