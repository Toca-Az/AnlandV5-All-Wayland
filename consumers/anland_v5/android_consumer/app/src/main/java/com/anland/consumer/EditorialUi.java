package com.anland.consumer;

import android.app.AlertDialog;
import android.content.Context;
import android.graphics.Typeface;
import android.view.ContextThemeWrapper;
import android.view.LayoutInflater;
import android.view.View;
import android.view.ViewGroup;
import android.widget.AdapterView;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.CompoundButton;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.SeekBar;
import android.widget.Spinner;
import android.widget.Switch;
import android.widget.TextView;

import java.util.function.IntConsumer;

/**
 * Shared Economist Editorial UI factory used across Settings, HUD Editor,
 * and configuration dialogs. Eliminates per-Activity UI boilerplate and M3
 * dark-card duplication.
 */
public final class EditorialUi {
    private EditorialUi() {}

    public static int dp(Context ctx, float dp) {
        return Math.round(dp * ctx.getResources().getDisplayMetrics().density);
    }

    public static void addSectionHeader(LinearLayout root, int titleRes,
                                        String indexLabel, boolean primary) {
        Context ctx = root.getContext();
        View v = LayoutInflater.from(ctx).inflate(R.layout.item_editorial_section, root, false);
        View rule = v.findViewById(R.id.section_top_rule);
        rule.setBackgroundColor(ctx.getColor(primary ? R.color.violet : R.color.rule_strong));
        ((TextView) v.findViewById(R.id.txt_section_title)).setText(titleRes);
        ((TextView) v.findViewById(R.id.txt_section_index)).setText(indexLabel);
        root.addView(v);
    }

    public static void addSectionEndRule(LinearLayout root) {
        Context ctx = root.getContext();
        View rule = new View(ctx);
        rule.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(ctx, 1))));
        rule.setBackgroundColor(ctx.getColor(R.color.rule));
        root.addView(rule);
    }

    public static View addRow(LinearLayout root, CharSequence title,
                              CharSequence desc, View control) {
        Context ctx = root.getContext();
        View row = LayoutInflater.from(ctx).inflate(R.layout.item_editorial_row, root, false);
        ((TextView) row.findViewById(R.id.txt_row_title)).setText(title);
        TextView descTv = row.findViewById(R.id.txt_row_desc);
        if (desc != null && desc.length() > 0) {
            descTv.setText(desc);
            descTv.setVisibility(View.VISIBLE);
        }
        FrameLayout slot = row.findViewById(R.id.row_control_slot);
        if (control != null) {
            slot.addView(control);
        } else {
            slot.setVisibility(View.GONE);
        }
        root.addView(row);
        return row;
    }

    public static Switch createSwitch(Context ctx, boolean checked,
                                      CompoundButton.OnCheckedChangeListener listener) {
        Switch sw = new Switch(
                new ContextThemeWrapper(ctx, R.style.EditorialSwitch),
                null, 0, R.style.EditorialSwitch);
        sw.setChecked(checked);
        if (listener != null) {
            sw.setOnCheckedChangeListener(listener);
        }
        return sw;
    }

    public static void addSwitchRow(LinearLayout root, int labelRes, Integer hintRes,
                                    boolean checked,
                                    CompoundButton.OnCheckedChangeListener listener) {
        Context ctx = root.getContext();
        Switch sw = createSwitch(ctx, checked, listener);
        addRow(root, ctx.getString(labelRes),
                hintRes != null ? ctx.getString(hintRes) : null, sw);
    }

    public static void addPrefSwitchRow(LinearLayout root, AppSettingsStore store,
                                        int labelRes, Integer hintRes,
                                        final String key, boolean defValue) {
        addSwitchRow(root, labelRes, hintRes, store.getBoolean(key, defValue),
                (v, checked) -> store.putBoolean(key, checked));
    }

    public static Spinner createSpinner(Context ctx, String[] items, int selection) {
        Spinner sp = new Spinner(ctx);
        ArrayAdapter<String> adapter = new ArrayAdapter<>(
                ctx, R.layout.item_editorial_spinner, items);
        adapter.setDropDownViewResource(R.layout.item_editorial_spinner_dropdown);
        sp.setAdapter(adapter);
        sp.setPopupBackgroundResource(R.drawable.bg_editorial_popup);
        sp.setSelection(Math.max(0, Math.min(items.length - 1, selection)), false);
        sp.setBackgroundResource(R.drawable.bg_editorial_card);
        sp.setPadding(dp(ctx, 10), dp(ctx, 6), dp(ctx, 10), dp(ctx, 6));
        return sp;
    }

    public static void addSpinnerRow(LinearLayout root, int labelRes, Integer hintRes,
                                     String[] items, int selection,
                                     AdapterView.OnItemSelectedListener listener) {
        Context ctx = root.getContext();
        Spinner sp = createSpinner(ctx, items, selection);
        if (listener != null) {
            sp.setOnItemSelectedListener(listener);
        }
        addRow(root, ctx.getString(labelRes),
                hintRes != null ? ctx.getString(hintRes) : null, sp);
    }

    public static TextView createTextAction(Context ctx, CharSequence text,
                                            View.OnClickListener onClick) {
        TextView tv = new TextView(
                new ContextThemeWrapper(ctx, R.style.EditorialTextAction),
                null, 0, R.style.EditorialTextAction);
        tv.setText(text);
        tv.setClickable(true);
        if (onClick != null) {
            tv.setOnClickListener(onClick);
        }
        return tv;
    }

    public static void addTextActionRow(LinearLayout root, int titleRes, Integer descRes,
                                        int actionTextRes, View.OnClickListener onClick) {
        Context ctx = root.getContext();
        TextView action = createTextAction(ctx, ctx.getString(actionTextRes) + " ›", onClick);
        View row = addRow(root, ctx.getString(titleRes),
                descRes != null ? ctx.getString(descRes) : null, action);
        row.setOnClickListener(onClick);
    }

    public static Button createCompactButton(Context ctx, CharSequence text, int styleRes) {
        Button b = new Button(new ContextThemeWrapper(ctx, styleRes), null, 0, styleRes);
        b.setText(text);
        b.setStateListAnimator(null);
        return b;
    }

    public static void addCompactButtonRow(LinearLayout root, int titleRes, Integer descRes,
                                           int btnTextRes, int styleRes,
                                           View.OnClickListener onClick) {
        Context ctx = root.getContext();
        Button b = createCompactButton(ctx, ctx.getString(btnTextRes), styleRes);
        b.setOnClickListener(onClick);
        addRow(root, ctx.getString(titleRes),
                descRes != null ? ctx.getString(descRes) : null, b);
    }

    public static void addFloatSliderRow(LinearLayout root, AppSettingsStore store,
                                         int labelRes, int valueFormatRes,
                                         Integer hintRes, final String key,
                                         final float min, float max, final float step,
                                         float defValue) {
        Context ctx = root.getContext();
        View row = LayoutInflater.from(ctx).inflate(R.layout.item_editorial_seekbar, root, false);
        ((TextView) row.findViewById(R.id.txt_seek_label)).setText(labelRes);
        final TextView valueTv = row.findViewById(R.id.txt_seek_value);
        TextView hintTv = row.findViewById(R.id.txt_seek_hint);
        if (hintRes != null) {
            hintTv.setText(hintRes);
            hintTv.setVisibility(View.VISIBLE);
        }
        SeekBar seek = row.findViewById(R.id.sb_editorial);
        seek.setMax(Math.round((max - min) / step));
        float cur = Math.max(min, Math.min(max, store.getFloat(key, defValue)));
        seek.setProgress(Math.round((cur - min) / step));
        valueTv.setText(ctx.getString(valueFormatRes, cur));
        seek.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override
            public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                float val = min + progress * step;
                valueTv.setText(ctx.getString(valueFormatRes, val));
                if (fromUser) store.putFloat(key, val);
            }
            @Override public void onStartTrackingTouch(SeekBar seekBar) {}
            @Override public void onStopTrackingTouch(SeekBar seekBar) {}
        });
        root.addView(row);
    }

    public static LinearLayout addAccordion(LinearLayout root, int titleRes,
                                            Integer descRes, boolean initiallyOpen) {
        Context ctx = root.getContext();
        View view = LayoutInflater.from(ctx).inflate(R.layout.item_editorial_accordion, root, false);
        View header = view.findViewById(R.id.accordion_header);
        TextView titleTv = view.findViewById(R.id.txt_accordion_title);
        TextView descTv = view.findViewById(R.id.txt_accordion_desc);
        TextView glyphTv = view.findViewById(R.id.txt_accordion_glyph);
        View bodyWrapper = view.findViewById(R.id.accordion_body_wrapper);
        LinearLayout body = view.findViewById(R.id.accordion_body);

        titleTv.setText(titleRes);
        if (descRes != null) {
            descTv.setText(descRes);
            descTv.setVisibility(View.VISIBLE);
        }

        Runnable syncState = () -> {
            boolean open = bodyWrapper.getVisibility() == View.VISIBLE;
            glyphTv.setText(open ? "−" : "+");
            glyphTv.setTextColor(ctx.getColor(open ? R.color.violet : R.color.smoke));
            if (open) {
                header.setBackgroundResource(R.drawable.bg_accordion_open);
                header.setPadding(dp(ctx, 14), dp(ctx, 14), dp(ctx, 14), dp(ctx, 14));
            } else {
                header.setBackgroundResource(R.drawable.bg_editorial_row_selector);
                header.setPadding(0, dp(ctx, 14), 0, dp(ctx, 14));
            }
        };
        bodyWrapper.setVisibility(initiallyOpen ? View.VISIBLE : View.GONE);
        syncState.run();

        header.setOnClickListener(v -> {
            boolean next = bodyWrapper.getVisibility() != View.VISIBLE;
            bodyWrapper.setVisibility(next ? View.VISIBLE : View.GONE);
            syncState.run();
        });

        root.addView(view);
        return body;
    }

    public static AlertDialog showDialog(Context ctx, View content, int maxWidthDp, int maxHeightDp) {
        AlertDialog dialog = new AlertDialog.Builder(ctx)
                .setView(content)
                .create();
        dialog.show();
        if (dialog.getWindow() != null) {
            dialog.getWindow().setBackgroundDrawableResource(R.drawable.bg_editorial_popup);
            int w = maxWidthDp > 0
                    ? Math.min(dp(ctx, maxWidthDp),
                            ctx.getResources().getDisplayMetrics().widthPixels - dp(ctx, 32))
                    : ViewGroup.LayoutParams.WRAP_CONTENT;
            int h = maxHeightDp > 0
                    ? Math.min(dp(ctx, maxHeightDp),
                            ctx.getResources().getDisplayMetrics().heightPixels - dp(ctx, 40))
                    : ViewGroup.LayoutParams.WRAP_CONTENT;
            if (maxWidthDp > 0 || maxHeightDp > 0) {
                dialog.getWindow().setLayout(w, h);
            }
        }
        return dialog;
    }

    public static void showListDialog(Context ctx, int titleRes, CharSequence[] items,
                                      int checkedIndex, IntConsumer onSelected) {
        View view = LayoutInflater.from(ctx).inflate(R.layout.dialog_editorial_list, null);
        ((TextView) view.findViewById(R.id.txt_list_dialog_title)).setText(titleRes);
        LinearLayout container = view.findViewById(R.id.list_dialog_items);

        AlertDialog dialog = new AlertDialog.Builder(ctx)
                .setView(view)
                .create();

        for (int i = 0; i < items.length; i++) {
            final int idx = i;
            LinearLayout row = new LinearLayout(ctx);
            row.setOrientation(LinearLayout.HORIZONTAL);
            row.setGravity(android.view.Gravity.CENTER_VERTICAL);
            row.setBackgroundResource(R.drawable.bg_editorial_row_selector);
            row.setPadding(dp(ctx, 4), dp(ctx, 12), dp(ctx, 4), dp(ctx, 12));

            if (checkedIndex >= 0) {
                TextView mark = new TextView(ctx);
                mark.setTypeface(Typeface.MONOSPACE);
                mark.setTextSize(13);
                boolean selected = (i == checkedIndex);
                mark.setText(selected ? "■ " : "□ ");
                mark.setTextColor(ctx.getColor(selected ? R.color.violet : R.color.smoke));
                row.addView(mark);
            }

            TextView label = new TextView(ctx);
            label.setText(items[i]);
            label.setTextSize(14);
            boolean selected = (i == checkedIndex);
            label.setTypeface(null, selected ? Typeface.BOLD : Typeface.NORMAL);
            label.setTextColor(ctx.getColor(selected ? R.color.violet : R.color.ink));
            row.addView(label);

            row.setOnClickListener(v -> {
                dialog.dismiss();
                onSelected.accept(idx);
            });
            container.addView(row);

            View divider = new View(ctx);
            divider.setLayoutParams(new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, Math.max(1, dp(ctx, 1))));
            divider.setBackgroundColor(ctx.getColor(R.color.rule));
            container.addView(divider);
        }

        view.findViewById(R.id.btn_list_dialog_cancel).setOnClickListener(v -> dialog.dismiss());
        dialog.show();
        if (dialog.getWindow() != null) {
            dialog.getWindow().setBackgroundDrawableResource(R.drawable.bg_editorial_popup);
        }
    }
}
