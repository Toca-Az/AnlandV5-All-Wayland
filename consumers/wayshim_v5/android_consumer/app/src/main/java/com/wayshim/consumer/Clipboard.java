package com.wayshim.consumer;

import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.os.Handler;
import android.os.Looper;

import java.nio.charset.StandardCharsets;

/**
 * Bridges the Android system clipboard with the remote compositor.
 *
 * An instance is handed to {@code Native.nativeStart} as the callback target, so
 * the native event thread invokes {@link #nativeSetClipboardUtf8},
 * {@link #nativeSetClipboardText}, {@link #nativeClipboardSync} and
 * {@link #nativeClipListening} directly on it (resolved by name via JNI) — those
 * names and signatures must stay in sync with {@code jni/native_consumer.c}.
 */
public final class Clipboard implements Native.ClipboardCallbacks {
    private final Context context;
    private final Native mNative;
    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private final Object lock = new Object();
    // Last text we pushed either way; used to skip the clipListener echo.
    private String mLastSentClip = null;
    // Last text received from the Wayland compositor (for manual pull).
    private String mLastRemoteClip = null;
    private boolean mClipListening = false;

    Clipboard(Context context, Native n) {
        this.context = context;
        this.mNative = n;
    }

    private final ClipboardManager.OnPrimaryClipChangedListener clipListener =
        () -> pushClipboard();

    // Called from the native event thread with raw UTF-8 bytes (avoids JNI Modified UTF-8 crash).
    public void nativeSetClipboardUtf8(byte[] utf8) {
        if (utf8 == null) return;
        nativeSetClipboardText(new String(utf8, StandardCharsets.UTF_8));
    }

    // Called from the native event thread to set clipboard text on Android.
    public void nativeSetClipboardText(String text) {
        if (text == null) return;
        synchronized (lock) {
            mLastRemoteClip = text;
            if (text.equals(mLastSentClip)) {
                return;
            }
            mLastSentClip = text;
        }
        mainHandler.post(() -> {
            ClipboardManager cm = context.getSystemService(ClipboardManager.class);
            if (cm != null) {
                cm.setPrimaryClip(ClipData.newPlainText("wayshim", text));
            }
        });
    }

    // Called from native C on connect to send initial clipboard sync.
    public void nativeClipboardSync() {
        mainHandler.post(() -> {
            synchronized (lock) {
                mLastSentClip = null;
            }
            pushClipboard();
        });
    }

    // Called from native C: true = register clip listener, false = unregister.
    public void nativeClipListening(boolean enable) {
        mainHandler.post(() -> {
            ClipboardManager cm = context.getSystemService(ClipboardManager.class);
            if (cm == null) return;
            if (enable) {
                if (mClipListening) return;
                cm.addPrimaryClipChangedListener(clipListener);
                mClipListening = true;
            } else {
                if (!mClipListening) return;
                cm.removePrimaryClipChangedListener(clipListener);
                mClipListening = false;
            }
        });
    }

    // Push clipboard only if content actually changed.
    public void pushClipboard() {
        ClipboardManager cm = context.getSystemService(ClipboardManager.class);
        if (cm == null) return;
        ClipData clip = cm.getPrimaryClip();
        if (clip != null && clip.getItemCount() > 0) {
            ClipData.Item item = clip.getItemAt(0);
            CharSequence text = item.getText();
            if (text == null) {
                text = item.coerceToText(context);
            }
            if (text != null) {
                String clipText = text.toString();
                synchronized (lock) {
                    if (clipText.equals(mLastSentClip)) {
                        return;
                    }
                    mLastSentClip = clipText;
                }
                mNative.sendClipboard(clipText.getBytes(StandardCharsets.UTF_8));
            }
        }
    }

    /** Manually push current Android clipboard text to Wayland, bypassing dedup. */
    public boolean forcePushClipboard() {
        ClipboardManager cm = context.getSystemService(ClipboardManager.class);
        if (cm == null) return false;
        ClipData clip = cm.getPrimaryClip();
        if (clip != null && clip.getItemCount() > 0) {
            ClipData.Item item = clip.getItemAt(0);
            CharSequence text = item.getText();
            if (text == null) {
                text = item.coerceToText(context);
            }
            if (text != null && text.length() > 0) {
                String clipText = text.toString();
                synchronized (lock) {
                    mLastSentClip = clipText;
                }
                mNative.sendClipboard(clipText.getBytes(StandardCharsets.UTF_8));
                return true;
            }
        }
        return false;
    }

    /** Manually apply the latest Wayland clipboard text onto Android's clipboard. */
    public boolean applyRemoteClipboard() {
        final String remote;
        synchronized (lock) {
            remote = mLastRemoteClip;
            if (remote == null) return false;
            mLastSentClip = remote;
        }
        ClipboardManager cm = context.getSystemService(ClipboardManager.class);
        if (cm == null) return false;
        cm.setPrimaryClip(ClipData.newPlainText("wayshim", remote));
        return true;
    }
}
