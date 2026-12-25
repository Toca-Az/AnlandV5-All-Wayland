package com.wayshim.consumer;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Path;
import android.graphics.Rect;
import android.graphics.RectF;
import android.view.KeyEvent;

import com.wayshim.consumer.hud.HudAction;

import org.json.JSONArray;
import org.json.JSONObject;

import java.util.HashMap;
import java.util.List;
import java.util.Map;

/**
 * Key model and key-table builders (portrait QWERTY, split-arc thumb clusters,
 * and customizable top wings) for {@link VirtualKeyboardView}.
 */
final class VirtualKeyboardKey {
    Rect rect = new Rect();
    String defaultLabel;
    int defaultKeyCode;
    String internalLabel;
    boolean hasSymbol;
    String symbolChar;
    String currentLabel;
    int currentKeyCode;
    float weight;
    boolean pressed = false;
    boolean modActive = false;
    boolean comboFired = false;

    // Gboard Long-press numbers
    String longPressNumber = null;
    boolean longPressFired = false;

    // Split Arc specific attributes
    boolean isArc = false;
    boolean isRight = false;
    int ringIndex = 0;
    int colIndex = 0;
    int ringTotalKeys = 1;
    float keyWidth = 0f;
    float keyHeight = 0f;
    float currentCx = 0f;
    float currentCy = 0f;

    // Top Wing specific attributes
    boolean isWing = false;
    int wingIndex = -1;
    RectF wingBounds = new RectF();
    Path beveledPath = null;
    HudAction customAction = null;

    // Bottom special keys
    boolean isSpace = false;
    boolean isSymbolToggle = false;
    boolean isCornerDismiss = false;
    boolean isTouchScrollPad = false;

    VirtualKeyboardKey(String label, int keyCode, float weight, boolean hasSymbol) {
        this.defaultLabel = label;
        this.defaultKeyCode = keyCode;
        this.currentLabel = label;
        this.currentKeyCode = keyCode;
        this.weight = weight;
        this.hasSymbol = hasSymbol;
    }

    static void buildStandardKeys(List<VirtualKeyboardKey> out) {
        out.clear();
        for (int r = 0; r < KeyboardKeySpecs.STANDARD_ROWS.length; r++) {
            String[] row = KeyboardKeySpecs.STANDARD_ROWS[r];
            for (int c = 0; c < row.length; c++) {
                String rawLabel = row[c];
                String internalLabel = resolveInternalLabel(rawLabel, r, c);
                String displayLabel = resolveDisplayLabel(internalLabel);
                int keyCode = KeyboardKeySpecs.getKeyCodeForLabel(internalLabel);
                float weight = KeyboardKeySpecs.getWeightForLabel(internalLabel);
                boolean hasSym = KeyboardKeySpecs.SYMBOL_CHAR_MAP.containsKey(rawLabel);

                VirtualKeyboardKey k = new VirtualKeyboardKey(displayLabel, keyCode, weight, hasSym);
                k.internalLabel = internalLabel;
                if ("HIDE".equals(internalLabel)) {
                    k.isCornerDismiss = true;
                }
                k.symbolChar = hasSym ? KeyboardKeySpecs.SYMBOL_CHAR_MAP.get(rawLabel) : null;
                k.currentLabel = displayLabel;
                k.currentKeyCode = keyCode;
                out.add(k);
            }
        }
    }

    static void buildArcKeys(List<VirtualKeyboardKey> out, int symbolLayer, boolean rightHanded) {
        out.clear();
        addArcKeysSide(out, KeyboardKeySpecs.splitArcRows(symbolLayer, rightHanded, false),
                false, symbolLayer);
        addArcKeysSide(out, KeyboardKeySpecs.splitArcRows(symbolLayer, rightHanded, true),
                true, symbolLayer);
    }

    private static void addArcKeysSide(List<VirtualKeyboardKey> out, String[][] source,
                                       boolean right, int symbolLayer) {
        for (int r = 0; r < source.length; r++) {
            String[] row = source[r];
            for (int c = 0; c < row.length; c++) {
                String raw = row[c];
                String display = resolveDisplayLabel(raw);
                int keyCode = KeyboardKeySpecs.getKeyCodeForLabel(raw);

                VirtualKeyboardKey k = new VirtualKeyboardKey(display, keyCode, 1f, false);
                k.internalLabel = raw;
                k.currentLabel = display;
                k.currentKeyCode = keyCode;
                k.isArc = true;
                k.isRight = right;
                k.ringIndex = r;
                k.colIndex = c;
                k.ringTotalKeys = row.length;
                if (symbolLayer == 0) {
                    k.longPressNumber = KeyboardKeySpecs.NUMBER_SUBSCRIPTS.get(display.toUpperCase());
                }
                out.add(k);
            }
        }
    }

    static void buildTopWings(Context ctx, String prefsName, List<VirtualKeyboardKey> out) {
        out.clear();
        String[] leftDefLabels = {"ESC", "TAB", "CTRL", "ALT", "SHIFT", "SUPER"};
        int[] leftDefCodes = {KeyEvent.KEYCODE_ESCAPE, KeyEvent.KEYCODE_TAB,
                KeyEvent.KEYCODE_CTRL_LEFT, KeyEvent.KEYCODE_ALT_LEFT,
                KeyEvent.KEYCODE_SHIFT_LEFT, KeyEvent.KEYCODE_META_LEFT};

        String[] rightDefLabels = {"DEL", "▲", "PGUP", "◀", "▼", "▶"};
        int[] rightDefCodes = {KeyEvent.KEYCODE_FORWARD_DEL, KeyEvent.KEYCODE_DPAD_UP,
                KeyEvent.KEYCODE_PAGE_UP, KeyEvent.KEYCODE_DPAD_LEFT,
                KeyEvent.KEYCODE_DPAD_DOWN, KeyEvent.KEYCODE_DPAD_RIGHT};

        SharedPreferences prefs = ctx.getSharedPreferences(prefsName, Context.MODE_PRIVATE);
        String customJson = prefs.getString(VirtualKeyboardView.KEY_SPLIT_ARC_TOP_WINGS, null);
        Map<Integer, String> customLabels = new HashMap<>();
        Map<Integer, HudAction> customActions = new HashMap<>();
        if (customJson != null && !customJson.isEmpty()) {
            try {
                JSONArray arr = new JSONArray(customJson);
                for (int i = 0; i < arr.length(); i++) {
                    JSONObject obj = arr.getJSONObject(i);
                    int idx = obj.optInt("index", -1);
                    if (idx >= 0) {
                        customLabels.put(idx, obj.optString("label", ""));
                        if (obj.has("action")) {
                            customActions.put(idx, HudAction.fromJSON(obj.optJSONObject("action")));
                        }
                    }
                }
            } catch (Exception ignored) {
            }
        }

        // Legacy 4+4 wing index migration
        if (customLabels.containsKey(4) || customLabels.containsKey(5)
                || customLabels.containsKey(6) || customLabels.containsKey(7)) {
            boolean hasNew = customLabels.containsKey(8) || customLabels.containsKey(9)
                    || customLabels.containsKey(10) || customLabels.containsKey(11)
                    || customLabels.containsKey(6);
            if (!hasNew) {
                for (int old = 4; old <= 7; old++) {
                    if (customLabels.containsKey(old)) {
                        int nw = 6 + (old - 4);
                        customLabels.put(nw, customLabels.get(old));
                        if (customActions.containsKey(old)) {
                            customActions.put(nw, customActions.get(old));
                        }
                    }
                }
            }
        }

        for (int i = 0; i < 6; i++) {
            String lbl = customLabels.containsKey(i) ? customLabels.get(i) : leftDefLabels[i];
            HudAction act = customActions.get(i);
            int code = (act != null && act.code > 0) ? act.code : leftDefCodes[i];

            VirtualKeyboardKey k = new VirtualKeyboardKey(lbl, code, 1f, false);
            k.isWing = true;
            k.isRight = false;
            k.wingIndex = i;
            k.customAction = act;
            k.internalLabel = wingInternalLabel(lbl, code, false);
            out.add(k);
        }

        for (int i = 0; i < 6; i++) {
            int slotIdx = 6 + i;
            String lbl = customLabels.containsKey(slotIdx) ? customLabels.get(slotIdx) : rightDefLabels[i];
            HudAction act = customActions.get(slotIdx);
            int code = (act != null && act.code > 0) ? act.code : rightDefCodes[i];

            VirtualKeyboardKey k = new VirtualKeyboardKey(lbl, code, 1f, false);
            k.isWing = true;
            k.isRight = true;
            k.wingIndex = slotIdx;
            k.customAction = act;
            k.internalLabel = wingInternalLabel(lbl, code, true);
            out.add(k);
        }

        String[] extraDefLabels = {"CLIP↑", "CLIP↓"};
        HudAction[] extraDefActions = {
                HudAction.system("clipboard_push"),
                HudAction.system("clipboard_pull")
        };
        String[] extraDefInternal = {"CLIP_PUSH", "CLIP_PULL"};
        for (int i = 0; i < 2; i++) {
            int slotIdx = 12 + i;
            String lbl = customLabels.containsKey(slotIdx) ? customLabels.get(slotIdx) : extraDefLabels[i];
            HudAction act = customActions.get(slotIdx);
            boolean hasCustom = (act != null);
            if (!hasCustom) {
                act = extraDefActions[i];
            }
            int code = (act != null && act.code > 0) ? act.code : 0;

            VirtualKeyboardKey k = new VirtualKeyboardKey(lbl, code, 1f, false);
            k.isWing = true;
            k.isRight = true;
            k.wingIndex = slotIdx;
            k.customAction = act;
            k.internalLabel = hasCustom ? wingInternalLabel(lbl, code, true) : extraDefInternal[i];
            out.add(k);
        }
    }

    private static String resolveInternalLabel(String rawLabel, int r, int c) {
        if ("Shift".equals(rawLabel) && r == 4) {
            return (c == 0) ? "ShiftL" : "ShiftR";
        }
        if ("Ctrl".equals(rawLabel) && r == 5) {
            return (c == 0) ? "CtrlL" : "CtrlR";
        }
        if ("Alt".equals(rawLabel) && r == 5) {
            return (c == 1) ? "AltL" : "AltR";
        }
        return rawLabel;
    }

    private static String resolveDisplayLabel(String internalLabel) {
        if (internalLabel.startsWith("Shift")) return "Shift";
        if (internalLabel.startsWith("Ctrl")) return "Ctrl";
        if (internalLabel.startsWith("Alt")) return "Alt";
        return internalLabel;
    }

    private static String wingInternalLabel(String lbl, int code, boolean right) {
        if (code == KeyEvent.KEYCODE_CTRL_LEFT) return "CtrlL";
        if (code == KeyEvent.KEYCODE_ALT_LEFT) return "AltL";
        if (code == KeyEvent.KEYCODE_SHIFT_LEFT) return "ShiftL";
        if (code == KeyEvent.KEYCODE_META_LEFT) return "MetaL";
        if (code == KeyEvent.KEYCODE_CTRL_RIGHT) return "CtrlR";
        if (code == KeyEvent.KEYCODE_ALT_RIGHT) return "AltR";
        if (code == KeyEvent.KEYCODE_SHIFT_RIGHT) return "ShiftR";
        if (code == KeyEvent.KEYCODE_META_RIGHT) return "MetaL";
        if (code == KeyEvent.KEYCODE_CAPS_LOCK) return "Caps";
        if (lbl == null) return "Wing";
        String u = lbl.trim().toUpperCase();
        if ("CTRL".equals(u)) return right ? "CtrlR" : "CtrlL";
        if ("ALT".equals(u)) return right ? "AltR" : "AltL";
        if ("SHIFT".equals(u)) return right ? "ShiftR" : "ShiftL";
        if ("SUPER".equals(u) || "META".equals(u)) return "MetaL";
        if ("CAPS".equals(u)) return "Caps";
        return lbl;
    }
}
