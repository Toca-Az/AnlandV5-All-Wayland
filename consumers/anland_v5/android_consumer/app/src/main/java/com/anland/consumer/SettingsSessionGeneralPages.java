package com.anland.consumer;

import android.app.Activity;
import android.content.Intent;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.PowerManager;
import android.provider.Settings;
import android.util.Log;
import android.view.ContextThemeWrapper;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.AdapterView;
import android.widget.LinearLayout;
import android.widget.Spinner;
import android.widget.Switch;
import android.widget.TextView;

import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.function.IntConsumer;

/**
 * Page builders for Session & Performance (06), General & Keepalive (07), and
 * HUD layout import/export extracted from {@link SettingsActivity}.
 */
final class SettingsSessionGeneralPages {
    private static final String TAG = "AnlandSettings";

    private SettingsSessionGeneralPages() {}

    static void buildSessionPerformancePage(Activity act, AppSettingsStore store,
                                            DisplaySessionService sessionService, LinearLayout root) {
        EditorialUi.addSectionHeader(root, R.string.section_session_multiwindow, "SECTION 01", true);

        final List<String> containers = (sessionService != null)
                ? sessionService.getConnectedContainerIdsByPriority(act)
                : new ArrayList<>();
        String activeId = containers.isEmpty() ? "" : containers.get(0);

        if (containers.isEmpty()) {
            EditorialUi.addRow(root, act.getString(R.string.container_switcher_label),
                    act.getString(R.string.container_empty_hint), null);
        } else {
            String[] spinnerLabels = new String[containers.size()];
            for (int i = 0; i < containers.size(); i++) {
                String cid = containers.get(i);
                spinnerLabels[i] = cid + " — " + formatContainerStatus(act, sessionService, cid);
            }
            EditorialUi.addSpinnerRow(root, R.string.container_switcher_label, R.string.container_switcher_hint,
                    spinnerLabels, 0, new AdapterView.OnItemSelectedListener() {
                        private boolean initialized = false;

                        @Override
                        public void onItemSelected(AdapterView<?> parent, View view, int pos, long id) {
                            if (!initialized) {
                                initialized = true;
                                return;
                            }
                            if (pos <= 0 || pos >= containers.size()) return;
                            String chosen = containers.get(pos);
                            ContainerSessionStore.setActiveContainerId(act, chosen);
                            if (sessionService != null) {
                                sessionService.promoteSession(
                                        ContainerSessionStore.resolveSocketPath(act, chosen));
                                sessionService.syncConfiguredSessions();
                            }
                            root.removeAllViews();
                            buildSessionPerformancePage(act, store, sessionService, root);
                        }

                        @Override public void onNothingSelected(AdapterView<?> parent) {}
                    });

            LinearLayout keepAliveAcc = EditorialUi.addAccordion(root, R.string.container_keepalive_label, null, true);
            for (final String cid : containers) {
                LinearLayout controls = new LinearLayout(act);
                controls.setOrientation(LinearLayout.HORIZONTAL);
                controls.setGravity(Gravity.CENTER_VERTICAL);

                Switch keepSwitch = new Switch(
                        new ContextThemeWrapper(act, R.style.EditorialSwitch),
                        null, 0, R.style.EditorialSwitch);
                boolean isActive = cid.equals(activeId);
                keepSwitch.setChecked(ContainerSessionStore.isContainerEnabled(act, cid));
                keepSwitch.setEnabled(!isActive);
                keepSwitch.setOnCheckedChangeListener((v, checked) -> {
                    ContainerSessionStore.setContainerEnabled(act, cid, checked);
                    if (sessionService != null) sessionService.syncConfiguredSessions();
                });
                controls.addView(keepSwitch);

                if (!isActive) {
                    TextView removeLink = new TextView(
                            new ContextThemeWrapper(act, R.style.EditorialTextAction),
                            null, 0, R.style.EditorialTextAction);
                    removeLink.setText(R.string.container_remove_btn);
                    removeLink.setTextColor(act.getColor(R.color.smoke));
                    removeLink.setOnClickListener(v -> {
                        ContainerSessionStore.removeContainer(act, cid);
                        if (sessionService != null) sessionService.syncConfiguredSessions();
                        root.removeAllViews();
                        buildSessionPerformancePage(act, store, sessionService, root);
                    });
                    LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                            ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
                    rlp.setMarginStart(EditorialUi.dp(act, 10));
                    controls.addView(removeLink, rlp);
                }

                View row = EditorialUi.addRow(keepAliveAcc, cid,
                        formatContainerStatus(act, sessionService, cid), controls);
                TextView statusTv = row.findViewById(R.id.txt_row_desc);
                statusTv.setTypeface(Typeface.MONOSPACE);
                statusTv.setFontFeatureSettings("tnum");
            }
        }
        EditorialUi.addSectionEndRule(root);

        EditorialUi.addSectionHeader(root, R.string.section_performance, "SECTION 02", false);

        final List<String> secTargetIds = new ArrayList<>();
        final List<String> secTargetLabels = new ArrayList<>();
        secTargetIds.add("");
        secTargetLabels.add(act.getString(R.string.second_window_default_target));
        for (String cid : containers) {
            if (ContainerSessionStore.DEFAULT_CONTAINER_ID.equals(cid)) continue;
            secTargetIds.add(cid);
            secTargetLabels.add(cid);
        }

        String savedSecSock = store.getSecondWindowSocket();
        int secSelIdx = 0;
        for (int i = 1; i < secTargetIds.size(); i++) {
            String sp = ContainerSessionStore.resolveSocketPath(act, secTargetIds.get(i));
            if (sp.equals(savedSecSock)) {
                secSelIdx = i;
                break;
            }
        }

        final Spinner secTargetSpinner = EditorialUi.createSpinner(
                act, secTargetLabels.toArray(new String[0]), secSelIdx);
        secTargetSpinner.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener() {
            private boolean initialized = false;

            @Override
            public void onItemSelected(AdapterView<?> parent, View view, int pos, long id) {
                if (!initialized) {
                    initialized = true;
                    return;
                }
                String targetId = (pos >= 0 && pos < secTargetIds.size()) ? secTargetIds.get(pos) : "";
                String sockPath = targetId.isEmpty()
                        ? ""
                        : ContainerSessionStore.resolveSocketPath(act, targetId);
                store.setSecondWindowSocket(sockPath);
            }

            @Override public void onNothingSelected(AdapterView<?> parent) {}
        });
        EditorialUi.addRow(root, act.getString(R.string.second_window_label), null, secTargetSpinner);

        EditorialUi.addCompactButtonRow(root, R.string.second_window_open, null,
                R.string.second_window_open, R.style.EditorialButtonDark, v -> {
                    Intent i = new Intent(act, SecondaryActivity.class);
                    int pos = secTargetSpinner.getSelectedItemPosition();
                    String targetId = (pos >= 0 && pos < secTargetIds.size()) ? secTargetIds.get(pos) : "";
                    String sp = targetId.isEmpty()
                            ? ""
                            : ContainerSessionStore.resolveSocketPath(act, targetId);
                    if (!targetId.isEmpty()) {
                        ContainerSessionStore.setContainerEnabled(act, targetId, true);
                        if (sessionService != null) sessionService.syncConfiguredSessions();
                    }
                    if (!sp.isEmpty()) i.putExtra(MainActivity.EXTRA_SOCKET_PATH, sp);
                    if (!targetId.isEmpty()) i.putExtra(MainActivity.EXTRA_WINDOW_NAME, targetId);
                    i.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_MULTIPLE_TASK);
                    act.startActivity(i);
                });

        boolean topappEnabled = store.isTopAppScheduling();
        EditorialUi.addPrefSwitchRow(root, store, R.string.topapp_switch, R.string.topapp_hint,
                AppSettingsStore.KEY_TOPAPP_SCHEDULING, topappEnabled);

        EditorialUi.addSectionEndRule(root);
    }

    static void buildGeneralPage(Activity act, AppSettingsStore store, LinearLayout root) {
        EditorialUi.addSectionHeader(root, R.string.section_language, "SECTION 01", true);

        String saved = LocaleHelper.getSavedLanguage(act);
        final int currentIdx = LocaleHelper.indexOf(saved);

        EditorialUi.addSpinnerRow(root, R.string.language_label, R.string.language_hint,
                act.getResources().getStringArray(R.array.language_options), currentIdx,
                new AdapterView.OnItemSelectedListener() {
                    @Override
                    public void onItemSelected(AdapterView<?> parent, View v, int pos, long id) {
                        if (pos < 0 || pos >= LocaleHelper.LANGUAGE_VALUES.length || pos == currentIdx) return;
                        store.putString(LocaleHelper.KEY_APP_LANGUAGE, LocaleHelper.LANGUAGE_VALUES[pos]);
                        act.recreate();
                    }
                    @Override public void onNothingSelected(AdapterView<?> parent) {}
                });
        EditorialUi.addSectionEndRule(root);

        EditorialUi.addSectionHeader(root, R.string.section_keepalive, "SECTION 02", false);

        PowerManager pm = act.getSystemService(PowerManager.class);
        boolean ignoring = pm != null && pm.isIgnoringBatteryOptimizations(act.getPackageName());

        TextView badge = new TextView(act);
        badge.setText(ignoring ? R.string.keepalive_battery_status_granted
                : R.string.keepalive_battery_status_denied);
        badge.setTypeface(Typeface.MONOSPACE);
        badge.setTextSize(11);
        badge.setTextColor(act.getColor(ignoring ? R.color.ink : R.color.violet));
        EditorialUi.addRow(root, act.getString(R.string.section_keepalive),
                act.getString(R.string.keepalive_hint), badge);

        EditorialUi.addTextActionRow(root, R.string.keepalive_btn_app_details, null,
                R.string.keepalive_btn_app_details, v -> {
                    Intent intent = new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS);
                    intent.setData(Uri.parse("package:" + act.getPackageName()));
                    act.startActivity(intent);
                });
        EditorialUi.addTextActionRow(root, R.string.keepalive_btn_guide, null,
                R.string.keepalive_btn_guide, v -> SettingsActivity.showKeepaliveGuideDialog(act, null));
        EditorialUi.addSectionEndRule(root);
    }

    static void chooseHudSlot(Activity act, int title, IntConsumer onSelected) {
        String[] slots = {
                act.getString(R.string.hud_slot_1),
                act.getString(R.string.hud_slot_2),
                act.getString(R.string.hud_slot_3)
        };
        EditorialUi.showListDialog(act, title, slots, -1, onSelected);
    }

    static void writeTextToUri(Activity act, Uri uri, String text) {
        try (OutputStream out = act.getContentResolver().openOutputStream(uri, "wt")) {
            if (out == null) throw new java.io.IOException("no output stream");
            out.write(text.getBytes(StandardCharsets.UTF_8));
            out.flush();
            EditorialUi.showToast(act, R.string.hud_export_done);
        } catch (Exception e) {
            Log.w(TAG, "writeTextToUri failed", e);
            EditorialUi.showToast(act, R.string.hud_export_failed);
        }
    }

    static void applyImportedHudLayout(Activity act, AppSettingsStore store,
                                       JSONObject document, int source, int destination) {
        try {
            com.anland.consumer.hud.HudLayoutProfile profile =
                    com.anland.consumer.hud.HudLayoutProfile.fromJSON(
                            store.getString(AppSettingsStore.KEY_HUD_LAYOUT_PROFILE, null));
            profile.importSlot(document, source, destination);
            store.raw().edit()
                    .putString(AppSettingsStore.KEY_HUD_LAYOUT_PROFILE, profile.toJSON().toString())
                    .putBoolean(AppSettingsStore.KEY_USE_HUD_OVERLAY, true)
                    .apply();
            EditorialUi.showToast(act, R.string.hud_import_done);
        } catch (Exception e) {
            Log.w(TAG, "Invalid HUD layout import", e);
            EditorialUi.showToast(act, R.string.hud_import_failed);
        }
    }

    static String readTextFromUri(Activity act, Uri uri) {
        try (InputStream in = act.getContentResolver().openInputStream(uri);
             ByteArrayOutputStream bos = new ByteArrayOutputStream()) {
            if (in == null) return null;
            byte[] buf = new byte[4096];
            int n;
            while ((n = in.read(buf)) != -1) bos.write(buf, 0, n);
            return new String(bos.toByteArray(), StandardCharsets.UTF_8);
        } catch (Exception e) {
            Log.w(TAG, "readTextFromUri failed", e);
            return null;
        }
    }

    private static String formatContainerStatus(Activity act, DisplaySessionService sessionService, String containerId) {
        if (sessionService == null) {
            return act.getString(R.string.container_status_stopped);
        }
        String sockPath = ContainerSessionStore.resolveSocketPath(act, containerId);
        int status = sessionService.getSessionClientStatus(sockPath);
        if (status > 1) return act.getString(R.string.container_status_connected, status);
        if (status == 1) return act.getString(R.string.container_status_waiting);
        return act.getString(R.string.container_status_stopped);
    }
}
