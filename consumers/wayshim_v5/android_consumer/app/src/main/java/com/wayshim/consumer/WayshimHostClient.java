package com.wayshim.consumer;

import android.content.Context;
import android.content.pm.ApplicationInfo;
import android.os.Binder;
import android.os.IBinder;
import android.os.Parcel;
import android.os.RemoteException;
import android.util.Log;
import android.util.LongSparseArray;

import java.lang.reflect.Method;
import java.util.UUID;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.TimeUnit;

/**
 * App-side Binder client for {@link WayshimRootHost}.
 *
 * <p>Lazily spawns {@link WayshimRootHost} via {@code su} + {@code app_process}
 * and waits for the {@link WayshimHostProvider} Binder rendezvous. If {@code su}
 * is unavailable or times out, callers fall back seamlessly to in-process JNI.
 */
final class WayshimHostClient {
    private static final String TAG = "WayshimHostClient";
    private static final long CONNECT_TIMEOUT_MS = 3000L;
    private static final long RETRY_COOLDOWN_MS = 5000L;

    static final class CallbackTargets {
        volatile Runnable stateTarget;
        volatile Object activityTarget;
        volatile Object clipboardTarget;
    }

    private static final Object lock = new Object();
    private static IBinder hostBinder;
    private static Process hostProcess;
    private static long lastFailureElapsedMs = 0L;
    private static final LongSparseArray<CallbackTargets> callbackMap = new LongSparseArray<>();
    private static final ClientBinder clientBinder = new ClientBinder();

    private WayshimHostClient() {}

    static IBinder getOrStart(Context context) {
        if (context == null) {
            return null;
        }
        synchronized (lock) {
            if (hostBinder != null && hostBinder.isBinderAlive()) {
                return hostBinder;
            }
            long now = android.os.SystemClock.elapsedRealtime();
            if (lastFailureElapsedMs != 0L && (now - lastFailureElapsedMs) < RETRY_COOLDOWN_MS) {
                return null;
            }
            IBinder connected = startLocked(context.getApplicationContext());
            if (connected == null) {
                lastFailureElapsedMs = android.os.SystemClock.elapsedRealtime();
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
        synchronized (callbackMap) {
            callbackMap.remove(sessionId);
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
        java.util.ArrayList<Object> targets = new java.util.ArrayList<>();
        synchronized (callbackMap) {
            for (int i = 0; i < callbackMap.size(); i++) {
                CallbackTargets t = callbackMap.valueAt(i);
                if (t != null && t.activityTarget != null) {
                    targets.add(t.activityTarget);
                }
            }
        }
        for (Object act : targets) {
            invokeVoid(act, "onFallback");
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
                    invokeVoid(targets.activityTarget, "onFallback");
                    return true;
                }
                case WayshimHostBridge.CB_ON_DISPLAY_ERROR: {
                    int err = data.readInt();
                    invokeInt(targets.activityTarget, "onDisplayError", err);
                    return true;
                }
                case WayshimHostBridge.CB_SET_CONSUMER_VAR: {
                    int var = data.readInt();
                    int val = data.readInt();
                    invokeTwoInts(targets.activityTarget, "nativeSetConsumerVar", var, val);
                    return true;
                }
                case WayshimHostBridge.CB_CLIP_LISTENING: {
                    boolean enable = data.readInt() != 0;
                    invokeBool(targets.clipboardTarget, "nativeClipListening", enable);
                    return true;
                }
                case WayshimHostBridge.CB_CLIP_UTF8: {
                    byte[] utf8 = data.createByteArray();
                    invokeBytes(targets.clipboardTarget, "nativeSetClipboardUtf8", utf8);
                    return true;
                }
                default:
                    return super.onTransact(code, data, reply, flags);
            }
        }
    }

    private static void invokeVoid(Object target, String name) {
        if (target == null) return;
        try {
            Method m = target.getClass().getMethod(name);
            m.invoke(target);
        } catch (Throwable t) {
            Log.w(TAG, "Callback failed: " + name, t);
        }
    }

    private static void invokeInt(Object target, String name, int arg) {
        if (target == null) return;
        try {
            Method m = target.getClass().getMethod(name, int.class);
            m.invoke(target, arg);
        } catch (Throwable t) {
            Log.w(TAG, "Callback failed: " + name, t);
        }
    }

    private static void invokeTwoInts(Object target, String name, int a, int b) {
        if (target == null) return;
        try {
            Method m = target.getClass().getMethod(name, int.class, int.class);
            m.invoke(target, a, b);
        } catch (Throwable t) {
            Log.w(TAG, "Callback failed: " + name, t);
        }
    }

    private static void invokeBool(Object target, String name, boolean arg) {
        if (target == null) return;
        try {
            Method m = target.getClass().getMethod(name, boolean.class);
            m.invoke(target, arg);
        } catch (Throwable t) {
            Log.w(TAG, "Callback failed: " + name, t);
        }
    }

    private static void invokeBytes(Object target, String name, byte[] arg) {
        if (target == null) return;
        try {
            Method m = target.getClass().getMethod(name, byte[].class);
            m.invoke(target, new Object[]{arg});
        } catch (Throwable t) {
            Log.w(TAG, "Callback failed: " + name, t);
        }
    }
}
