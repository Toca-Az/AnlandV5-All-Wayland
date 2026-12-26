package com.wayshim.consumer;

import android.content.Context;
import android.content.pm.ApplicationInfo;
import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.os.RemoteException;
import android.os.SystemClock;
import android.util.Log;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.Iterator;
import java.util.Map;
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

    static final class HostConnection {
        final IBinder binder;
        final long generation;

        HostConnection(IBinder binder, long generation) {
            this.binder = binder;
            this.generation = generation;
        }
    }

    static final class SessionKey {
        final long generation;
        final long sessionId;

        SessionKey(long generation, long sessionId) {
            this.generation = generation;
            this.sessionId = sessionId;
        }

        @Override
        public boolean equals(Object o) {
            if (this == o) return true;
            if (!(o instanceof SessionKey)) return false;
            SessionKey other = (SessionKey) o;
            return generation == other.generation && sessionId == other.sessionId;
        }

        @Override
        public int hashCode() {
            int result = Long.hashCode(generation);
            return 31 * result + Long.hashCode(sessionId);
        }
    }

    static final class CallbackTargets {
        volatile Runnable stateTarget;
        volatile Native.ActivityCallbacks activityTarget;
        volatile Native.ClipboardCallbacks clipboardTarget;
        final WayshimHostBridge.ChunkAssembler clipAssembler = new WayshimHostBridge.ChunkAssembler();
    }

    private static final Object lock = new Object();
    private static IBinder hostBinder;
    private static long currentHostGeneration = 0L;
    private static volatile long activeCallbackGeneration = 0L;
    private static Process hostProcess;
    private static long lastFailureElapsedMs = 0L;
    private static boolean prewarming = false;
    private static volatile HostDeathListener deathListener;
    private static final Map<SessionKey, CallbackTargets> callbackMap = new HashMap<>();
    private static final ClientBinder clientBinder = new ClientBinder();

    private WayshimHostClient() {}

    static void setHostDeathListener(HostDeathListener listener) {
        deathListener = listener;
    }

    static void clearHostDeathListener(HostDeathListener expected) {
        if (deathListener == expected) {
            deathListener = null;
        }
    }

    static void resetRetryCooldown() {
        synchronized (lock) {
            lastFailureElapsedMs = 0L;
        }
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

    static HostConnection getOrStartConnection(Context context) {
        if (context == null) {
            return null;
        }
        synchronized (lock) {
            if (hostBinder != null && hostBinder.isBinderAlive()) {
                return new HostConnection(hostBinder, currentHostGeneration);
            }
            long now = SystemClock.elapsedRealtime();
            if (lastFailureElapsedMs != 0L && (now - lastFailureElapsedMs) < RETRY_COOLDOWN_MS) {
                return null;
            }
            HostConnection connected = startLocked(context.getApplicationContext());
            if (connected == null) {
                lastFailureElapsedMs = SystemClock.elapsedRealtime();
            } else {
                lastFailureElapsedMs = 0L;
            }
            return connected;
        }
    }

    static IBinder getOrStart(Context context) {
        HostConnection conn = getOrStartConnection(context);
        return conn != null ? conn.binder : null;
    }

    static CallbackTargets getTargets(long generation, long sessionId) {
        SessionKey key = new SessionKey(generation, sessionId);
        synchronized (callbackMap) {
            CallbackTargets t = callbackMap.get(key);
            if (t == null) {
                t = new CallbackTargets();
                callbackMap.put(key, t);
            }
            return t;
        }
    }

    static CallbackTargets findTargets(long generation, long sessionId) {
        synchronized (callbackMap) {
            return callbackMap.get(new SessionKey(generation, sessionId));
        }
    }

    static void removeTargets(long generation, long sessionId) {
        CallbackTargets removed;
        synchronized (callbackMap) {
            removed = callbackMap.remove(new SessionKey(generation, sessionId));
        }
        if (removed != null) {
            removed.clipAssembler.clear();
        }
    }

    static void clearGenerationTargets(long generation) {
        ArrayList<CallbackTargets> removed = new ArrayList<>();
        synchronized (callbackMap) {
            Iterator<Map.Entry<SessionKey, CallbackTargets>> it = callbackMap.entrySet().iterator();
            while (it.hasNext()) {
                Map.Entry<SessionKey, CallbackTargets> e = it.next();
                if (e.getKey().generation == generation) {
                    removed.add(e.getValue());
                    it.remove();
                }
            }
        }
        for (CallbackTargets t : removed) {
            t.clipAssembler.clear();
        }
    }

    private static HostConnection startLocked(Context appContext) {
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
            final long generation = currentHostGeneration + 1L;
            binder.linkToDeath(() -> {
                Log.w(TAG, "WayshimRootHost died (gen=" + generation + ")");
                synchronized (lock) {
                    if (hostBinder == binder) {
                        hostBinder = null;
                        hostProcess = null;
                    }
                    if (activeCallbackGeneration == generation) {
                        activeCallbackGeneration = 0L;
                    }
                }
                notifyAllHostDied(generation);
            }, 0);
            hostBinder = binder;
            currentHostGeneration = generation;
            activeCallbackGeneration = generation;
            Log.i(TAG, "Connected to WayshimRootHost via su Binder (gen=" + generation + ")");
            return new HostConnection(binder, generation);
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

    private static void notifyAllHostDied(long deadGeneration) {
        ArrayList<Native.ActivityCallbacks> targets = new ArrayList<>();
        ArrayList<CallbackTargets> removed = new ArrayList<>();
        synchronized (callbackMap) {
            Iterator<Map.Entry<SessionKey, CallbackTargets>> it = callbackMap.entrySet().iterator();
            while (it.hasNext()) {
                Map.Entry<SessionKey, CallbackTargets> e = it.next();
                if (e.getKey().generation == deadGeneration) {
                    CallbackTargets t = e.getValue();
                    if (t != null) {
                        removed.add(t);
                        if (t.activityTarget != null) {
                            targets.add(t.activityTarget);
                        }
                    }
                    it.remove();
                }
            }
        }
        for (CallbackTargets t : removed) {
            t.clipAssembler.clear();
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
            long generation = activeCallbackGeneration;
            CallbackTargets targets;
            synchronized (callbackMap) {
                targets = callbackMap.get(new SessionKey(generation, sessionId));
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
