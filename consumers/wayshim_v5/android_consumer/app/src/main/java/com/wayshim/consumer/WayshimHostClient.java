package com.wayshim.consumer;

import android.content.Context;
import android.content.pm.ApplicationInfo;
import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.os.RemoteException;
import android.os.SystemClock;
import android.util.Log;
import android.util.LongSparseArray;

import java.util.ArrayList;
import java.util.UUID;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.TimeUnit;

/**
 * App-side Binder client for {@link WayshimRootHost}.
 *
 * <p>Lazily (or asynchronously via {@link #prewarmAsync(Context)}) spawns
 * {@link WayshimRootHost} via {@code su} + {@code app_process} and waits for the
 * {@link WayshimHostProvider} Binder rendezvous. If {@code su} is unavailable or
 * times out, callers fall back seamlessly to in-process JNI.
 */
final class WayshimHostClient {
    private static final String TAG = "WayshimHostClient";
    private static final long CONNECT_TIMEOUT_MS = 3000L;
    private static final long RETRY_COOLDOWN_MS = 5000L;

    interface HostDeathListener {
        void onHostDied();
    }

    static final class CallbackTargets {
        volatile Runnable stateTarget;
        volatile Native.ActivityCallbacks activityTarget;
        volatile Native.ClipboardCallbacks clipboardTarget;
        final WayshimHostBridge.ChunkAssembler clipAssembler = new WayshimHostBridge.ChunkAssembler();
    }

    private static final Object lock = new Object();
    private static IBinder hostBinder;
    private static Process hostProcess;
    private static long lastFailureElapsedMs = 0L;
    private static boolean prewarming = false;
    private static volatile HostDeathListener deathListener;
    private static final LongSparseArray<CallbackTargets> callbackMap = new LongSparseArray<>();
    private static final ClientBinder clientBinder = new ClientBinder();

    private WayshimHostClient() {}

    static void setHostDeathListener(HostDeathListener listener) {
        deathListener = listener;
    }

    static void prewarmAsync(Context context) {
        if (context == null) return;
        final Context appCtx = context.getApplicationContext();
        synchronized (lock) {
            if ((hostBinder != null && hostBinder.isBinderAlive()) || prewarming) {
                return;
            }
            prewarming = true;
        }
        Thread t = new Thread(() -> {
            try {
                getOrStart(appCtx);
            } finally {
                synchronized (lock) {
                    prewarming = false;
                }
            }
        }, "WayshimHostPrewarm");
        t.setDaemon(true);
        t.start();
    }

    static IBinder getOrStart(Context context) {
        if (context == null) {
            return null;
        }
        synchronized (lock) {
            if (hostBinder != null && hostBinder.isBinderAlive()) {
                return hostBinder;
            }
            long now = SystemClock.elapsedRealtime();
            if (lastFailureElapsedMs != 0L && (now - lastFailureElapsedMs) < RETRY_COOLDOWN_MS) {
                return null;
            }
            IBinder connected = startLocked(context.getApplicationContext());
            if (connected == null) {
                lastFailureElapsedMs = SystemClock.elapsedRealtime();
            } else {
                lastFailureElapsedMs = 0L;
            }
            return connected;
        }
    }

    static CallbackTargets getTargets(long sessionId) {
        synchronized (callbackMap) {
            CallbackTargets t = callbackMap.get(sessionId);
            if (t == null) {
                t = new CallbackTargets();
                callbackMap.put(sessionId, t);
            }
            return t;
        }
    }

    static void removeTargets(long sessionId) {
        CallbackTargets removed;
        synchronized (callbackMap) {
            removed = callbackMap.get(sessionId);
            callbackMap.remove(sessionId);
        }
        if (removed != null) {
            removed.clipAssembler.clear();
        }
    }

    private static IBinder startLocked(Context appContext) {
        ApplicationInfo ai = appContext.getApplicationInfo();
        String apkPath = ai.sourceDir;
        String libDir = ai.nativeLibraryDir;
        String authority = appContext.getPackageName() + ".host_bridge";
        String token = UUID.randomUUID().toString();

        CompletableFuture<IBinder> future = WayshimHostProvider.expectHost(token, clientBinder);
        String cmd = "export LD_LIBRARY_PATH='" + shellEscape(libDir) + "'; "
                + "export CLASSPATH='" + shellEscape(apkPath) + "'; "
                + "exec /system/bin/app_process /system/bin "
                + WayshimRootHost.class.getName() + " '"
                + shellEscape(authority) + "' '"
                + shellEscape(token) + "' '"
                + shellEscape(libDir) + "' '"
                + android.os.Process.myUid() + "' </dev/null >/dev/null 2>&1";
        try {
            Process proc = new ProcessBuilder("su", "-c", cmd).start();
            hostProcess = proc;
            IBinder binder = future.get(CONNECT_TIMEOUT_MS, TimeUnit.MILLISECONDS);
            binder.linkToDeath(() -> {
                Log.w(TAG, "WayshimRootHost died");
                synchronized (lock) {
                    if (hostBinder == binder) {
                        hostBinder = null;
                        hostProcess = null;
                    }
                }
                notifyAllHostDied();
            }, 0);
            hostBinder = binder;
            Log.i(TAG, "Connected to WayshimRootHost via su Binder");
            return binder;
        } catch (Throwable t) {
            Log.w(TAG, "Unable to start WayshimRootHost via su; falling back to in-process", t);
            WayshimHostProvider.cancelExpectation(token);
            if (hostProcess != null) {
                hostProcess.destroy();
                hostProcess = null;
            }
            return null;
        }
    }

    private static void notifyAllHostDied() {
        ArrayList<Native.ActivityCallbacks> targets = new ArrayList<>();
        synchronized (callbackMap) {
            for (int i = 0; i < callbackMap.size(); i++) {
                CallbackTargets t = callbackMap.valueAt(i);
                if (t != null && t.activityTarget != null) {
                    targets.add(t.activityTarget);
                }
            }
        }
        for (Native.ActivityCallbacks act : targets) {
            act.onFallback();
        }
        HostDeathListener listener = deathListener;
        if (listener != null) {
            listener.onHostDied();
        }
    }

    private static String shellEscape(String s) {
        return s.replace("'", "'\\''");
    }

    private static final class ClientBinder extends Binder {
        @Override
        protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
            if (code == INTERFACE_TRANSACTION) {
                reply.writeString(WayshimHostBridge.CLIENT_DESCRIPTOR);
                return true;
            }
            data.enforceInterface(WayshimHostBridge.CLIENT_DESCRIPTOR);
            long sessionId = data.readLong();
            CallbackTargets targets;
            synchronized (callbackMap) {
                targets = callbackMap.get(sessionId);
            }
            if (targets == null) {
                return true;
            }
            switch (code) {
                case WayshimHostBridge.CB_STATE_RUN: {
                    Runnable r = targets.stateTarget;
                    if (r != null) r.run();
                    return true;
                }
                case WayshimHostBridge.CB_ON_FALLBACK: {
                    Native.ActivityCallbacks act = targets.activityTarget;
                    if (act != null) act.onFallback();
                    return true;
                }
                case WayshimHostBridge.CB_ON_DISPLAY_ERROR: {
                    int err = data.readInt();
                    Native.ActivityCallbacks act = targets.activityTarget;
                    if (act != null) act.onDisplayError(err);
                    return true;
                }
                case WayshimHostBridge.CB_SET_CONSUMER_VAR: {
                    int var = data.readInt();
                    int val = data.readInt();
                    Native.ActivityCallbacks act = targets.activityTarget;
                    if (act != null) act.nativeSetConsumerVar(var, val);
                    return true;
                }
                case WayshimHostBridge.CB_CLIP_LISTENING: {
                    boolean enable = data.readInt() != 0;
                    Native.ClipboardCallbacks cb = targets.clipboardTarget;
                    if (cb != null) cb.nativeClipListening(enable);
                    return true;
                }
                case WayshimHostBridge.CB_CLIP_UTF8: {
                    byte[] utf8 = data.createByteArray();
                    Native.ClipboardCallbacks cb = targets.clipboardTarget;
                    if (cb != null) cb.nativeSetClipboardUtf8(utf8);
                    return true;
                }
                case WayshimHostBridge.CB_CLIP_UTF8_CHUNK: {
                    long transferId = data.readLong();
                    int totalLen = data.readInt();
                    int offset = data.readInt();
                    byte[] chunk = data.createByteArray();
                    byte[] full = targets.clipAssembler.accept(transferId, totalLen, offset, chunk);
                    if (full != null) {
                        Native.ClipboardCallbacks cb = targets.clipboardTarget;
                        if (cb != null) cb.nativeSetClipboardUtf8(full);
                    }
                    return true;
                }
                default:
                    return super.onTransact(code, data, reply, flags);
            }
        }
    }
}
