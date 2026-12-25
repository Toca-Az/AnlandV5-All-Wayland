package com.wayshim.consumer.hud;

import android.app.AlertDialog;
import android.content.Context;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.TextView;

import com.wayshim.consumer.EditorialUi;
import com.wayshim.consumer.R;

/** Shared UI builders and formatting helpers for {@link HudPropertyInspectorView} tabs. */
final class HudInspectorUi {
    static final int COLOR_BODY_BG = 0xFFFFFFFF;
    static final int COLOR_TAB_ACTIVE = 0xFF5B1987;
    static final int COLOR_TEXT_MUTED = 0xFF4A4256;
    static final int COLOR_DIVIDER = 0xFFD9D9D9;
    static final int COLOR_INK = 0xFF121212;
    static final int COLOR_NESTED = 0xFFF5F2F8;

    static final int SIZE_MAX_DP = 240;
    static final int GROUP_SIZE_MAX_DP = 480;
    static final int SIZE_MIN_DP = 20;

    interface Host {
        HudButton activeButton();
        boolean isProgrammaticChange();
        void notifyModelChanged();
        void onPickAction(int slot);
        void onSliderDragStart();
        void onSliderDragEnd();
    }

    interface ValueConsumer {
        void accept(int val);
    }

    interface ColorPickAction {
        void apply(HudButton button, int color);
    }

    private HudInspectorUi() {}

    static int dp(Context ctx, float value) {
        return Math.round(value * ctx.getResources().getDisplayMetrics().density);
    }

    static int sizeMaxDp(HudButton b) {
        return b != null && HudButton.WIDGET_GROUP.equals(b.widgetType)
                ? GROUP_SIZE_MAX_DP : SIZE_MAX_DP;
    }

    static ScrollView createTabScrollView(Context ctx, LinearLayout content) {
        ScrollView sv = new ScrollView(ctx);
        sv.setVerticalScrollBarEnabled(true);
        sv.setScrollbarFadingEnabled(false);
        sv.setScrollBarStyle(View.SCROLLBARS_INSIDE_INSET);
        GradientDrawable thumb = new GradientDrawable();
        thumb.setShape(GradientDrawable.RECTANGLE);
        thumb.setCornerRadius(dp(ctx, 4));
        thumb.setColor(COLOR_TAB_ACTIVE);
        thumb.setSize(dp(ctx, 4), dp(ctx, 40));
        sv.setVerticalScrollbarThumbDrawable(thumb);
        sv.addView(content);
        return sv;
    }

    static LinearLayout createTabContent(Context ctx) {
        LinearLayout content = new LinearLayout(ctx);
        content.setOrientation(LinearLayout.VERTICAL);
        content.setPadding(0, 0, dp(ctx, 14), 0);
        return content;
    }

    static TextView createSectionHeader(Context ctx, String title) {
        TextView tv = new TextView(ctx);
        tv.setText(title);
        tv.setTextColor(COLOR_TEXT_MUTED);
        tv.setTextSize(10.5f);
        tv.setTypeface(Typeface.SERIF, Typeface.BOLD);
        tv.setPadding(0, dp(ctx, 10), 0, dp(ctx, 4));
        return tv;
    }

    static TextView createBadgeTextView(Context ctx, String defaultText) {
        TextView tv = new TextView(ctx);
        tv.setText(defaultText);
        tv.setTextSize(11);
        tv.setTypeface(Typeface.MONOSPACE, Typeface.BOLD);
        tv.setFontFeatureSettings("tnum");
        tv.setTextColor(COLOR_TAB_ACTIVE);
        tv.setGravity(Gravity.CENTER);
        tv.setBackgroundResource(R.drawable.bg_editorial_card);
        tv.setPadding(dp(ctx, 8), dp(ctx, 2), dp(ctx, 8), dp(ctx, 2));
        tv.setLayoutParams(new LinearLayout.LayoutParams(dp(ctx, 76), dp(ctx, 26)));
        return tv;
    }

    static View createSliderRow(Context ctx, Host host, String label, SeekBar bar, TextView badge,
                                int min, int max, String unit, ValueConsumer consumer) {
        LinearLayout row = new LinearLayout(ctx);
        row.setOrientation(LinearLayout.VERTICAL);
        row.setPadding(0, dp(ctx, 4), 0, dp(ctx, 6));

        LinearLayout top = new LinearLayout(ctx);
        top.setOrientation(LinearLayout.HORIZONTAL);
        top.setGravity(Gravity.CENTER_VERTICAL);

        TextView lbl = new TextView(ctx);
        lbl.setText(label);
        lbl.setTextColor(COLOR_INK);
        lbl.setTextSize(12.5f);
        lbl.setTypeface(Typeface.DEFAULT_BOLD);
        top.addView(lbl, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        LinearLayout.LayoutParams badgeLp = new LinearLayout.LayoutParams(dp(ctx, 76), dp(ctx, 26));
        badgeLp.rightMargin = dp(ctx, 8);
        top.addView(badge, badgeLp);
        row.addView(top);

        badge.setClickable(true);
        badge.setOnClickListener(v -> showNumberInputDialog(ctx, label, min, max, unit, bar, badge, consumer));

        bar.setPadding(dp(ctx, 6), dp(ctx, 6), dp(ctx, 6), dp(ctx, 6));
        bar.setThumbOffset(0);
        bar.setSplitTrack(false);
        bar.setProgressDrawable(ctx.getDrawable(R.drawable.seekbar_editorial_track));
        bar.setThumb(ctx.getDrawable(R.drawable.seekbar_editorial_thumb));
        bar.setMax(max - min);
        bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onStartTrackingTouch(SeekBar seekBar) {
                host.onSliderDragStart();
            }

            @Override
            public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                if (fromUser) {
                    host.onSliderDragStart();
                    int val = min + progress;
                    badge.setText(val + unit + " ✎");
                    consumer.accept(val);
                }
            }

            @Override
            public void onStopTrackingTouch(SeekBar seekBar) {
                host.onSliderDragEnd();
            }
        });

        row.addView(bar);
        return row;
    }

    static void showNumberInputDialog(Context ctx, String label, int min, int max, String unit,
                                      SeekBar bar, TextView badge, ValueConsumer consumer) {
        AlertDialog.Builder builder = new AlertDialog.Builder(ctx);

        LinearLayout root = new LinearLayout(ctx);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundResource(R.drawable.bg_editorial_popup);
        root.setPadding(dp(ctx, 20), dp(ctx, 18), dp(ctx, 20), dp(ctx, 16));

        View topRule = new View(ctx);
        LinearLayout.LayoutParams trLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(ctx, 3));
        trLp.bottomMargin = dp(ctx, 10);
        topRule.setBackgroundColor(ctx.getColor(R.color.violet));
        root.addView(topRule, trLp);

        TextView title = new TextView(ctx);
        title.setText(ctx.getString(R.string.hud_editor_set_value, label));
        title.setTextColor(ctx.getColor(R.color.ink));
        title.setTextSize(16);
        title.setTypeface(Typeface.SERIF, Typeface.BOLD);
        title.setPadding(0, 0, 0, dp(ctx, 10));
        root.addView(title);

        EditText input = new EditText(ctx);
        input.setInputType(android.text.InputType.TYPE_CLASS_NUMBER);
        input.setText(String.valueOf(min + bar.getProgress()));
        input.setSelectAllOnFocus(true);
        input.setTextColor(ctx.getColor(R.color.ink));
        input.setTextSize(16);
        input.setTypeface(Typeface.MONOSPACE, Typeface.BOLD);
        input.setFontFeatureSettings("tnum");
        input.setGravity(Gravity.CENTER);
        input.setBackgroundResource(R.drawable.bg_editorial_input);
        input.setPadding(dp(ctx, 10), dp(ctx, 8), dp(ctx, 10), dp(ctx, 8));
        root.addView(input);

        TextView rangeHint = new TextView(ctx);
        rangeHint.setText(ctx.getString(R.string.hud_editor_range, min, max, unit));
        rangeHint.setTextColor(ctx.getColor(R.color.smoke));
        rangeHint.setTextSize(11);
        rangeHint.setTypeface(Typeface.MONOSPACE);
        rangeHint.setGravity(Gravity.CENTER);
        rangeHint.setPadding(0, dp(ctx, 6), 0, dp(ctx, 14));
        root.addView(rangeHint);

        LinearLayout btnRow = new LinearLayout(ctx);
        btnRow.setOrientation(LinearLayout.HORIZONTAL);
        btnRow.setGravity(Gravity.END | Gravity.CENTER_VERTICAL);

        AlertDialog dialog = builder.setView(root).create();
        if (dialog.getWindow() != null) {
            dialog.getWindow().setBackgroundDrawableResource(R.drawable.bg_editorial_popup);
        }

        TextView btnCancel = EditorialUi.createTextAction(ctx,
                ctx.getString(R.string.hud_overlay_cancel), v -> dialog.dismiss());
        btnCancel.setTextColor(ctx.getColor(R.color.smoke));
        LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        clp.setMarginEnd(dp(ctx, 14));
        btnRow.addView(btnCancel, clp);

        Button btnOk = EditorialUi.createCompactButton(ctx,
                ctx.getString(R.string.hud_editor_apply), R.style.EditorialButtonPrimary);
        btnOk.setOnClickListener(v -> {
            try {
                int val = Integer.parseInt(input.getText().toString().trim());
                val = Math.max(min, Math.min(max, val));
                bar.setProgress(val - min);
                badge.setText(val + unit + " ✎");
                consumer.accept(val);
            } catch (Exception ignored) {}
            dialog.dismiss();
        });
        LinearLayout.LayoutParams okLp = new LinearLayout.LayoutParams(0, dp(ctx, 34), 1f);
        okLp.leftMargin = dp(ctx, 8);
        btnRow.addView(btnOk, okLp);

        root.addView(btnRow);
        dialog.show();
        if (dialog.getWindow() != null) {
            dialog.getWindow().setLayout(dp(ctx, 260), ViewGroup.LayoutParams.WRAP_CONTENT);
        }
    }

    static Button createBadgeButton(Context ctx, String label) {
        Button b = EditorialUi.createCompactButton(ctx, label, R.style.EditorialButtonSecondary);
        b.setTextSize(11.5f);
        b.setPadding(dp(ctx, 12), 0, dp(ctx, 12), 0);
        b.setMinHeight(0);
        b.setMinimumHeight(0);
        b.setGravity(Gravity.START | Gravity.CENTER_VERTICAL);
        b.setSingleLine(true);
        b.setEllipsize(TextUtils.TruncateAt.END);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(ctx, 36));
        lp.setMargins(0, dp(ctx, 2), 0, dp(ctx, 6));
        b.setLayoutParams(lp);
        return b;
    }

    static LinearLayout createColorSwatchRow(Context ctx, Host host, int[] colors, int sizeDp, int marginDp,
                                             boolean mapZeroToHint, ColorPickAction onPick) {
        LinearLayout row = new LinearLayout(ctx);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setPadding(0, dp(ctx, 4), 0, dp(ctx, 4));
        for (int c : colors) {
            View dot = new View(ctx);
            GradientDrawable d = new GradientDrawable();
            d.setShape(GradientDrawable.OVAL);
            d.setColor((mapZeroToHint && c == 0) ? 0x22FFFFFF : c);
            d.setStroke(dp(ctx, 1), Color.WHITE);
            dot.setBackground(d);
            dot.setOnClickListener(v -> {
                HudButton active = host.activeButton();
                if (active != null) {
                    onPick.apply(active, c);
                    host.notifyModelChanged();
                }
            });
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(dp(ctx, sizeDp), dp(ctx, sizeDp));
            lp.rightMargin = dp(ctx, marginDp);
            row.addView(dot, lp);
        }
        return row;
    }

    static void syncSliderAndBadge(SeekBar bar, TextView badge, int value, int min, String unit) {
        bar.setProgress(value - min);
        badge.setText(value + unit + " ✎");
    }

    static String formatActionBadge(Context ctx, HudAction a) {
        if (a == null) return ctx.getString(R.string.hud_none);
        switch (a.type) {
            case HudAction.TYPE_KEY:
            case HudAction.TYPE_MODIFIER:
                return a.code > 0
                        ? HudPropertyInspectorView.labelForEvdev(ctx, a.code)
                        : ctx.getString(R.string.hud_unassigned);
            case HudAction.TYPE_COMBO:
                if (a.comboKeys == null || a.comboKeys.isEmpty()) {
                    return ctx.getString(R.string.hud_editor_empty_combo);
                }
                StringBuilder sb = new StringBuilder();
                for (int i = 0; i < a.comboKeys.size(); i++) {
                    if (i > 0) sb.append(" + ");
                    sb.append(HudPropertyInspectorView.labelForEvdev(ctx, a.comboKeys.get(i)));
                }
                return sb.toString();
            case HudAction.TYPE_TEXT:
                return a.text != null && !a.text.isEmpty() ? a.text : ctx.getString(R.string.hud_editor_text);
            case HudAction.TYPE_SYSTEM:
                return ctx.getString(R.string.hud_system_action, systemActionLabel(ctx, a.systemCommand));
            default:
                return a.code > 0
                        ? HudPropertyInspectorView.labelForEvdev(ctx, a.code)
                        : ctx.getString(R.string.hud_editor_configured);
        }
    }

    private static String systemActionLabel(Context ctx, String command) {
        if (command == null) return ctx.getString(R.string.hud_none);
        int label;
        switch (command) {
            case "toggle_ime": label = R.string.hud_system_soft_keyboard; break;
            case "toggle_vk": label = R.string.hud_system_virtual_keyboard; break;
            case "toggle_hud_hidden": label = R.string.hud_system_toggle_hud_hidden; break;
            case "open_settings": label = R.string.hud_system_settings; break;
            case "clipboard_push": label = R.string.hud_system_clip_push; break;
            case "clipboard_pull": label = R.string.hud_system_clip_pull; break;
            case "mouse_left": label = R.string.hud_system_mouse_left; break;
            case "mouse_right": label = R.string.hud_system_mouse_right; break;
            case "mouse_middle": label = R.string.hud_system_mouse_middle; break;
            case "mouse_scroll_up": label = R.string.hud_system_scroll_up; break;
            case "mouse_scroll_down": label = R.string.hud_system_scroll_down; break;
            case "switch_layout_1": label = R.string.hud_layout_1; break;
            case "switch_layout_2": label = R.string.hud_layout_2; break;
            case "switch_layout_3": label = R.string.hud_layout_3; break;
            default: return command;
        }
        return ctx.getString(label);
    }
}
