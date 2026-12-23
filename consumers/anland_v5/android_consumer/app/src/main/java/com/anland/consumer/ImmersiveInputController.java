package com.anland.consumer;

import android.content.Context;
import android.content.SharedPreferences;
import android.view.KeyEvent;
import android.widget.Toast;

/**
 * Owns immersive input: which source is configured, which one is running, and
 * making sure only one of them ever is.
 */
final class ImmersiveInputController {
    private static final String PREFS_NAME = "anland_settings";

    private final Context ctx;
    private final ImmersiveMode direct;

    private ImmersiveInputSource runningSource = ImmersiveInputSource.DIRECT_EVENT_NODES;

    ImmersiveInputController(ImmersiveMode.Host host) {
        this.ctx = host.context();
        this.direct = new ImmersiveMode(host);
    }

    /** Whether the app enters immersive mode on its own when it comes back up. */
    static final String KEY_AUTO_ENTER = "immersive_auto_enter";

    /**
     * Attempts one automatic entry after the host has focus and a surface.
     * False asks the host to retry: Gold may still be publishing its output, or
     * the previous foreground session may still be releasing its helper.
     * A submitted start is attempted only once; helper failures keep their normal
     * diagnostics instead of producing a loop of root requests and toasts.
     */
    boolean enterAutomatically() {
        SharedPreferences prefs = prefs();
        ImmersiveInputSource current = ImmersiveInputSource.read(prefs);
        boolean autoDefault = current.isLightweightDirect();
        if (!AutomaticImmersiveEntry.enabledFor(
                prefs.getBoolean(ImmersiveMode.KEY_ENABLED, false),
                prefs.getBoolean(KEY_AUTO_ENTER, autoDefault), current))
            return true;
        if (direct.isStopping())
            return false;
        if (isActive())
            return true;
        runningSource = current;
        direct.startWith(null, null, current);
        return true;
    }

    ImmersiveInputSource source() {
        return ImmersiveInputSource.read(prefs());
    }

    boolean isActive() {
        return direct.isActive();
    }

    /** Controllers in physical modes are already visible through desktop evdev. */
    boolean usesDirectControllers() {
        return isActive() && runningSource.takesDevices();
    }

    /** Pointers in physical or keyboard+pointer modes are grabbed at evdev level. */
    boolean usesDirectPointers() {
        return isActive() && runningSource.takesPointers();
    }

    // ---- key routing -------------------------------------------------------

    /**
     * Consumes the bound immersive key, whichever source is configured.
     *
     * @return true when the event was the toggle and must go no further
     */
    boolean handleKey(KeyEvent event) {
        ImmersiveInputSource current = source();
        if (current != runningSource) {
            // The source was changed underneath a live session. Whatever was
            // running ends before the new source can be toggled.
            stop();
            runningSource = current;
        }

        if (!direct.isBoundToggle(event))
            return false;
        if (direct.consumeSuppressedToggle(event))
            return true;

        if (event.getAction() == KeyEvent.ACTION_DOWN && event.getRepeatCount() == 0) {
            if (isActive()) {
                stopSession();
            } else {
                startSession(current, direct.toggleScanCodeFor(event));
            }
        }
        return true;
    }

    /**
     * Start one helper with the selected source, then announce the session.
     */
    private void startSession(ImmersiveInputSource source, int toggleScanCode) {
        boolean started = direct.startWith(null, null, source, toggleScanCode);
        if (!started)
            return;
        direct.announceWhenReady(getString(R.string.immersive_entering_mode, sourceLabel(source)));
    }

    /** The source's own name, the same words the picker lists it under. */
    private String sourceLabel(ImmersiveInputSource source) {
        String[] names = ctx.getResources().getStringArray(R.array.immersive_source_options);
        int index = source.menuIndex();
        return index < names.length ? names[index] : source.preferenceValue;
    }

    private String getString(int res, Object... args) {
        return ctx.getString(res, args);
    }

    private void stopSession() {
        // Leaves the toggle's own release swallowed, so the key that ended the
        // session does not then reach the desktop.
        direct.requestStop();
    }

    void stop() {
        direct.stop();
    }

    private SharedPreferences prefs() {
        return ctx.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE);
    }

    private void toast(int stringRes) {
        Toast.makeText(ctx, stringRes, Toast.LENGTH_SHORT).show();
    }

    /** For messages that need a formatted argument, such as the bound key's name. */
    private void toast(String message) {
        Toast.makeText(ctx, message, Toast.LENGTH_SHORT).show();
    }
}
