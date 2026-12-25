package com.wayshim.consumer;

import android.content.Context;
import android.content.SharedPreferences;
import android.content.res.Configuration;

import java.util.Locale;

/**
 * Applies the user-selected app UI language ("system", "zh-CN", "zh-TW", "en")
 * consistently across Activities and Services.
 */
final class LocaleHelper {
    static final String KEY_APP_LANGUAGE = "app_language";
    static final String LANG_SYSTEM = "system";
    static final String LANG_ZH_CN = "zh-CN";
    static final String LANG_ZH_TW = "zh-TW";
    static final String LANG_EN = "en";
    static final String[] LANGUAGE_VALUES = {LANG_SYSTEM, LANG_ZH_CN, LANG_ZH_TW, LANG_EN};

    private LocaleHelper() {}

    static String getSavedLanguage(Context context) {
        if (context == null) return LANG_SYSTEM;
        SharedPreferences prefs = context.getSharedPreferences("wayshim_settings", Context.MODE_PRIVATE);
        String lang = prefs.getString(KEY_APP_LANGUAGE, LANG_SYSTEM);
        return lang != null ? lang : LANG_SYSTEM;
    }

    static int indexOf(String lang) {
        for (int i = 0; i < LANGUAGE_VALUES.length; i++) {
            if (LANGUAGE_VALUES[i].equals(lang)) return i;
        }
        return 0;
    }

    static Context wrap(Context base) {
        String lang = getSavedLanguage(base);
        Locale target;
        if (LANG_ZH_CN.equals(lang)) {
            target = Locale.SIMPLIFIED_CHINESE;
        } else if (LANG_ZH_TW.equals(lang)) {
            target = Locale.TRADITIONAL_CHINESE;
        } else if (LANG_EN.equals(lang)) {
            target = Locale.ENGLISH;
        } else {
            return base;
        }
        Locale.setDefault(target);
        Configuration config = new Configuration(base.getResources().getConfiguration());
        config.setLocale(target);
        config.setLayoutDirection(target);
        return base.createConfigurationContext(config);
    }
}
