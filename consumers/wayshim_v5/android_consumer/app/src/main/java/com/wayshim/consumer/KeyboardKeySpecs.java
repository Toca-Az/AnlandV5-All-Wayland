package com.wayshim.consumer;

import android.view.KeyEvent;

import java.util.HashMap;
import java.util.Map;

/**
 * Static key-layout data, symbol mappings, and label-to-keycode/weight tables
 * for {@link VirtualKeyboardView}.
 */
final class KeyboardKeySpecs {
    private KeyboardKeySpecs() {}

    static final class SymbolInfo {
        final int baseKeyCode;
        final boolean needsShift;

        SymbolInfo(int baseKeyCode, boolean needsShift) {
            this.baseKeyCode = baseKeyCode;
            this.needsShift = needsShift;
        }
    }

    static final String[][] STANDARD_ROWS = {
            {"ESC", "F1", "F2", "F3", "F4", "F5", "F6", "F7", "F8", "F9", "F10", "F11", "F12"},
            {"`", "1", "2", "3", "4", "5", "6", "7", "8", "9", "0", "-", "=", "BKSP"},
            {"Tab", "Q", "W", "E", "R", "T", "Y", "U", "I", "O", "P", "[", "]", "\\"},
            {"Caps", "A", "S", "D", "F", "G", "H", "J", "K", "L", ";", "'", "Enter"},
            {"Shift", "Z", "X", "C", "V", "B", "N", "M", ",", "UP", ".", "/", "Shift"},
            {"Ctrl", "Alt", "Space", "Alt", "Home", "LT", "DN", "RT", "End", "Ctrl", "HIDE"}
    };

    private static final String[][] LEFT_LETTERS_LH = {
            {"Z", "X", "C", "V"},
            {"A", "S", "D", "F", "G"},
            {"Q", "W", "E", "R", "T"}
    };
    private static final String[][] RIGHT_LETTERS_LH = {
            {"B", "N", "M"},
            {"H", "J", "K", "L"},
            {"Y", "U", "I", "O", "P"}
    };
    private static final String[][] LEFT_LETTERS_RH = {
            {"Z", "X", "C"},
            {"A", "S", "D", "F"},
            {"Q", "W", "E", "R", "T"}
    };
    private static final String[][] RIGHT_LETTERS_RH = {
            {"V", "B", "N", "M"},
            {"G", "H", "J", "K", "L"},
            {"Y", "U", "I", "O", "P"}
    };

    private static final String[][] LEFT_SYMBOLS_1_LH = {
            {"+", "(", ")", "/"},
            {"@", "#", "$", "_", "&"},
            {"1", "2", "3", "4", "5"}
    };
    private static final String[][] RIGHT_SYMBOLS_1_LH = {
            {";", "!", "?"},
            {"*", "\"", "'", ":"},
            {"6", "7", "8", "9", "0"}
    };
    private static final String[][] LEFT_SYMBOLS_1_RH = {
            {"+", "(", ")"},
            {"@", "#", "$", "_"},
            {"1", "2", "3", "4", "5"}
    };
    private static final String[][] RIGHT_SYMBOLS_1_RH = {
            {"/", ";", "!", "?"},
            {"&", "*", "\"", "'", ":"},
            {"6", "7", "8", "9", "0"}
    };

    private static final String[][] LEFT_SYMBOLS_2_LH = {
            {"^", "°", "=", "§"},
            {"[", "]", "{", "}", "%"},
            {"~", "\\", "|", "<", ">"}
    };
    private static final String[][] RIGHT_SYMBOLS_2_LH = {
            {"_", "+", "*"},
            {"©", "®", "™", "•"},
            {"€", "£", "¥", "¢", "₹"}
    };
    private static final String[][] LEFT_SYMBOLS_2_RH = {
            {"^", "°", "="},
            {"[", "]", "{", "}"},
            {"~", "\\", "|", "<", ">"}
    };
    private static final String[][] RIGHT_SYMBOLS_2_RH = {
            {"§", "_", "+", "*"},
            {"%", "©", "®", "™", "•"},
            {"€", "£", "¥", "¢", "₹"}
    };

    static String[][] splitArcRows(int symbolLayer, boolean rightHanded, boolean rightSide) {
        if (symbolLayer == 1) {
            return rightHanded
                    ? (rightSide ? RIGHT_SYMBOLS_1_RH : LEFT_SYMBOLS_1_RH)
                    : (rightSide ? RIGHT_SYMBOLS_1_LH : LEFT_SYMBOLS_1_LH);
        }
        if (symbolLayer == 2) {
            return rightHanded
                    ? (rightSide ? RIGHT_SYMBOLS_2_RH : LEFT_SYMBOLS_2_RH)
                    : (rightSide ? RIGHT_SYMBOLS_2_LH : LEFT_SYMBOLS_2_LH);
        }
        return rightHanded
                ? (rightSide ? RIGHT_LETTERS_RH : LEFT_LETTERS_RH)
                : (rightSide ? RIGHT_LETTERS_LH : LEFT_LETTERS_LH);
    }

    static final Map<String, String> NUMBER_SUBSCRIPTS = new HashMap<>();
    static final Map<String, SymbolInfo> SYMBOL_MAP = new HashMap<>();
    static final Map<String, String> SYMBOL_CHAR_MAP = new HashMap<>();
    private static final Map<String, Integer> KEYCODE_BY_LABEL = new HashMap<>();
    private static final Map<String, Float> WEIGHT_BY_LABEL = new HashMap<>();

    static {
        String topLetters = "QWERTYUIOP";
        String topDigits = "1234567890";
        for (int i = 0; i < topLetters.length(); i++) {
            NUMBER_SUBSCRIPTS.put(topLetters.substring(i, i + 1), topDigits.substring(i, i + 1));
        }

        // Shifted number row & punctuation
        putSymbol("!", KeyEvent.KEYCODE_1, true);
        putSymbol("@", KeyEvent.KEYCODE_2, true);
        putSymbol("#", KeyEvent.KEYCODE_3, true);
        putSymbol("$", KeyEvent.KEYCODE_4, true);
        putSymbol("%", KeyEvent.KEYCODE_5, true);
        putSymbol("^", KeyEvent.KEYCODE_6, true);
        putSymbol("&", KeyEvent.KEYCODE_7, true);
        putSymbol("*", KeyEvent.KEYCODE_8, true);
        putSymbol("(", KeyEvent.KEYCODE_9, true);
        putSymbol(")", KeyEvent.KEYCODE_0, true);
        putSymbol("_", KeyEvent.KEYCODE_MINUS, true);
        putSymbol("+", KeyEvent.KEYCODE_EQUALS, true);
        putSymbol("{", KeyEvent.KEYCODE_LEFT_BRACKET, true);
        putSymbol("}", KeyEvent.KEYCODE_RIGHT_BRACKET, true);
        putSymbol("|", KeyEvent.KEYCODE_BACKSLASH, true);
        putSymbol(":", KeyEvent.KEYCODE_SEMICOLON, true);
        putSymbol("\"", KeyEvent.KEYCODE_APOSTROPHE, true);
        putSymbol("<", KeyEvent.KEYCODE_COMMA, true);
        putSymbol(">", KeyEvent.KEYCODE_PERIOD, true);
        putSymbol("?", KeyEvent.KEYCODE_SLASH, true);
        putSymbol("~", KeyEvent.KEYCODE_GRAVE, true);

        // Unshifted symbols
        putSymbol("-", KeyEvent.KEYCODE_MINUS, false);
        putSymbol("=", KeyEvent.KEYCODE_EQUALS, false);
        putSymbol("[", KeyEvent.KEYCODE_LEFT_BRACKET, false);
        putSymbol("]", KeyEvent.KEYCODE_RIGHT_BRACKET, false);
        putSymbol("\\", KeyEvent.KEYCODE_BACKSLASH, false);
        putSymbol(";", KeyEvent.KEYCODE_SEMICOLON, false);
        putSymbol("'", KeyEvent.KEYCODE_APOSTROPHE, false);
        putSymbol(",", KeyEvent.KEYCODE_COMMA, false);
        putSymbol(".", KeyEvent.KEYCODE_PERIOD, false);
        putSymbol("/", KeyEvent.KEYCODE_SLASH, false);
        putSymbol("`", KeyEvent.KEYCODE_GRAVE, false);

        // Portrait symbol layer pairs
        String[] digits = {"1", "2", "3", "4", "5", "6", "7", "8", "9", "0"};
        String[] digitSymbols = {"!", "@", "#", "$", "%", "^", "&", "*", "(", ")"};
        for (int i = 0; i < digits.length; i++) {
            SYMBOL_CHAR_MAP.put(digits[i], digitSymbols[i]);
        }
        SYMBOL_CHAR_MAP.put("`", "~");
        SYMBOL_CHAR_MAP.put("-", "_");
        SYMBOL_CHAR_MAP.put("=", "+");
        SYMBOL_CHAR_MAP.put("[", "{");
        SYMBOL_CHAR_MAP.put("]", "}");
        SYMBOL_CHAR_MAP.put("\\", "|");
        SYMBOL_CHAR_MAP.put(";", ":");
        SYMBOL_CHAR_MAP.put("'", "\"");
        SYMBOL_CHAR_MAP.put(",", "<");
        SYMBOL_CHAR_MAP.put(".", ">");
        SYMBOL_CHAR_MAP.put("/", "?");

        // Label -> KeyEvent keyCode
        for (int i = 0; i < 26; i++) {
            KEYCODE_BY_LABEL.put(String.valueOf((char) ('A' + i)), KeyEvent.KEYCODE_A + i);
        }
        for (int i = 0; i < 10; i++) {
            KEYCODE_BY_LABEL.put(String.valueOf(i), KeyEvent.KEYCODE_0 + i);
        }
        for (int i = 1; i <= 12; i++) {
            KEYCODE_BY_LABEL.put("F" + i, KeyEvent.KEYCODE_F1 + (i - 1));
        }
        KEYCODE_BY_LABEL.put("ESC", KeyEvent.KEYCODE_ESCAPE);
        KEYCODE_BY_LABEL.put("`", KeyEvent.KEYCODE_GRAVE);
        KEYCODE_BY_LABEL.put("-", KeyEvent.KEYCODE_MINUS);
        KEYCODE_BY_LABEL.put("=", KeyEvent.KEYCODE_EQUALS);
        KEYCODE_BY_LABEL.put("+", KeyEvent.KEYCODE_PLUS);
        KEYCODE_BY_LABEL.put("@", KeyEvent.KEYCODE_AT);
        KEYCODE_BY_LABEL.put("#", KeyEvent.KEYCODE_POUND);
        KEYCODE_BY_LABEL.put("$", KeyEvent.KEYCODE_4);
        KEYCODE_BY_LABEL.put("_", KeyEvent.KEYCODE_MINUS);
        KEYCODE_BY_LABEL.put("/", KeyEvent.KEYCODE_SLASH);
        KEYCODE_BY_LABEL.put("%", KeyEvent.KEYCODE_5);
        KEYCODE_BY_LABEL.put("&", KeyEvent.KEYCODE_7);
        KEYCODE_BY_LABEL.put("*", KeyEvent.KEYCODE_STAR);
        KEYCODE_BY_LABEL.put("(", KeyEvent.KEYCODE_NUMPAD_LEFT_PAREN);
        KEYCODE_BY_LABEL.put(")", KeyEvent.KEYCODE_NUMPAD_RIGHT_PAREN);
        KEYCODE_BY_LABEL.put("\"", KeyEvent.KEYCODE_APOSTROPHE);
        KEYCODE_BY_LABEL.put("'", KeyEvent.KEYCODE_APOSTROPHE);
        KEYCODE_BY_LABEL.put(":", KeyEvent.KEYCODE_SEMICOLON);
        KEYCODE_BY_LABEL.put(";", KeyEvent.KEYCODE_SEMICOLON);
        KEYCODE_BY_LABEL.put("!", KeyEvent.KEYCODE_1);
        KEYCODE_BY_LABEL.put("?", KeyEvent.KEYCODE_SLASH);
        KEYCODE_BY_LABEL.put("BKSP", KeyEvent.KEYCODE_DEL);
        KEYCODE_BY_LABEL.put("Tab", KeyEvent.KEYCODE_TAB);
        KEYCODE_BY_LABEL.put("[", KeyEvent.KEYCODE_LEFT_BRACKET);
        KEYCODE_BY_LABEL.put("]", KeyEvent.KEYCODE_RIGHT_BRACKET);
        KEYCODE_BY_LABEL.put("\\", KeyEvent.KEYCODE_BACKSLASH);
        KEYCODE_BY_LABEL.put("Caps", KeyEvent.KEYCODE_CAPS_LOCK);
        KEYCODE_BY_LABEL.put("Enter", KeyEvent.KEYCODE_ENTER);
        KEYCODE_BY_LABEL.put("Shift", KeyEvent.KEYCODE_SHIFT_LEFT);
        KEYCODE_BY_LABEL.put("ShiftL", KeyEvent.KEYCODE_SHIFT_LEFT);
        KEYCODE_BY_LABEL.put("ShiftR", KeyEvent.KEYCODE_SHIFT_RIGHT);
        KEYCODE_BY_LABEL.put(",", KeyEvent.KEYCODE_COMMA);
        KEYCODE_BY_LABEL.put("UP", KeyEvent.KEYCODE_DPAD_UP);
        KEYCODE_BY_LABEL.put("▲", KeyEvent.KEYCODE_DPAD_UP);
        KEYCODE_BY_LABEL.put("↑", KeyEvent.KEYCODE_DPAD_UP);
        KEYCODE_BY_LABEL.put("DN", KeyEvent.KEYCODE_DPAD_DOWN);
        KEYCODE_BY_LABEL.put("DOWN", KeyEvent.KEYCODE_DPAD_DOWN);
        KEYCODE_BY_LABEL.put("▼", KeyEvent.KEYCODE_DPAD_DOWN);
        KEYCODE_BY_LABEL.put("↓", KeyEvent.KEYCODE_DPAD_DOWN);
        KEYCODE_BY_LABEL.put("LT", KeyEvent.KEYCODE_DPAD_LEFT);
        KEYCODE_BY_LABEL.put("LEFT", KeyEvent.KEYCODE_DPAD_LEFT);
        KEYCODE_BY_LABEL.put("◀", KeyEvent.KEYCODE_DPAD_LEFT);
        KEYCODE_BY_LABEL.put("←", KeyEvent.KEYCODE_DPAD_LEFT);
        KEYCODE_BY_LABEL.put("RT", KeyEvent.KEYCODE_DPAD_RIGHT);
        KEYCODE_BY_LABEL.put("RIGHT", KeyEvent.KEYCODE_DPAD_RIGHT);
        KEYCODE_BY_LABEL.put("▶", KeyEvent.KEYCODE_DPAD_RIGHT);
        KEYCODE_BY_LABEL.put("→", KeyEvent.KEYCODE_DPAD_RIGHT);
        KEYCODE_BY_LABEL.put("PGUP", KeyEvent.KEYCODE_PAGE_UP);
        KEYCODE_BY_LABEL.put("PGDN", KeyEvent.KEYCODE_PAGE_DOWN);
        KEYCODE_BY_LABEL.put("DEL", KeyEvent.KEYCODE_FORWARD_DEL);
        KEYCODE_BY_LABEL.put(".", KeyEvent.KEYCODE_PERIOD);
        KEYCODE_BY_LABEL.put("Ctrl", KeyEvent.KEYCODE_CTRL_LEFT);
        KEYCODE_BY_LABEL.put("CtrlL", KeyEvent.KEYCODE_CTRL_LEFT);
        KEYCODE_BY_LABEL.put("CtrlR", KeyEvent.KEYCODE_CTRL_RIGHT);
        KEYCODE_BY_LABEL.put("Alt", KeyEvent.KEYCODE_ALT_LEFT);
        KEYCODE_BY_LABEL.put("AltL", KeyEvent.KEYCODE_ALT_LEFT);
        KEYCODE_BY_LABEL.put("AltR", KeyEvent.KEYCODE_ALT_RIGHT);
        KEYCODE_BY_LABEL.put("Home", KeyEvent.KEYCODE_MOVE_HOME);
        KEYCODE_BY_LABEL.put("End", KeyEvent.KEYCODE_MOVE_END);
        KEYCODE_BY_LABEL.put("SUPER", KeyEvent.KEYCODE_META_LEFT);
        KEYCODE_BY_LABEL.put("Meta", KeyEvent.KEYCODE_META_LEFT);
        KEYCODE_BY_LABEL.put("MetaL", KeyEvent.KEYCODE_META_LEFT);
        KEYCODE_BY_LABEL.put("Space", KeyEvent.KEYCODE_SPACE);

        // Label -> layout weight
        WEIGHT_BY_LABEL.put("BKSP", 2.0f);
        WEIGHT_BY_LABEL.put("Tab", 1.5f);
        WEIGHT_BY_LABEL.put("Caps", 1.5f);
        WEIGHT_BY_LABEL.put("Enter", 1.5f);
        WEIGHT_BY_LABEL.put("ShiftL", 1.75f);
        WEIGHT_BY_LABEL.put("ShiftR", 1.75f);
        WEIGHT_BY_LABEL.put("CtrlL", 1.5f);
        WEIGHT_BY_LABEL.put("CtrlR", 1.5f);
        WEIGHT_BY_LABEL.put("AltL", 1.5f);
        WEIGHT_BY_LABEL.put("AltR", 1.5f);
        WEIGHT_BY_LABEL.put("Space", 3.0f);
    }

    private static void putSymbol(String sym, int baseKeyCode, boolean needsShift) {
        SYMBOL_MAP.put(sym, new SymbolInfo(baseKeyCode, needsShift));
    }

    static int getKeyCodeForLabel(String label) {
        Integer code = KEYCODE_BY_LABEL.get(label);
        return code != null ? code : KeyEvent.KEYCODE_UNKNOWN;
    }

    static float getWeightForLabel(String label) {
        Float w = WEIGHT_BY_LABEL.get(label);
        return w != null ? w : 1.0f;
    }
}
