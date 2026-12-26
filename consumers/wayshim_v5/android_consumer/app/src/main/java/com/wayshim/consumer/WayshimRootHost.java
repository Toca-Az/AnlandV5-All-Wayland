package com.wayshim.consumer;

import android.app.ActivityManager;
import android.content.AttributionSource;
import android.content.Context;
import android.net.Uri;
import android.os.Binder;
import android.os.Build;
import android.os.Bundle;
import android.os.IBinder;
import android.os.Looper;
import android.os.Parcel;
import android.os.RemoteException;
import android.util.Log;
import android.util.LongSparseArray;
import android.view.Surface;
import android.view.SurfaceControl;

import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.ArrayList;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Root-privileged display host launched via {@code su} + {@code app_process}.
 *
 * <p>Runs in the {@code su}/{@code ksu} SELinux domain so {@code libwayland_core.so}
 * can receive {@code SCM_RIGHTS} FDs ({@code wl_shm} and {@code DMA-BUF}) directly
 * from container processes without any Magisk/KernelSU SELinux module, while
 * rendering directly to the {@link Surface} handed over Binder from the app UI.
 */
public final class WayshimRootHost {
    private static final String TAG = "WayshimRootHost";

    /** Guards {@link Native} lifetime against concurrent Binder RPCs and TX_DESTROY. */
    private static final class SessionEntry {
        final Native nativeInstance;
        final WayshimHostBridge.ChunkAssembler clipAssembler = new WayshimHostBridge.ChunkAssembler();
        int inFlight = 0;
        boolean closing = false;

        SessionEntry(Native nativeInstance) {
            this.nativeInstance = nativeInstance;
        }
    }

    private final LongSparseArray<SessionEntry> sessions = new LongSparseArray<>();
    private long nextSessionId = 1L;
    private volatile IBinder clientBinder;
    private final int expectedClientUid;
    private final AtomicLong nextTransferId = new AtomicLong(1L);
    private final ExecutorService clipCallbackExecutor = Executors.newSingleThreadExecutor(r -> {
        Thread t = new Thread(r, "WayshimHostClipCb");
        t.setDaemon(true);
        return t;
    });

    private WayshimRootHost(int expectedClientUid) {
        this.expectedClientUid = expectedClientUid;
    }

    public static void main(String[] args) {
        if (args.length < 4) {
            Log.e(TAG, "Usage: WayshimRootHost <authority> <token> <nativeLibDir> <clientUid>");
            System.exit(2);
            return;
        }
        String authority = args[0];
        String token = args[1];
        String libDir = args[2];
        int clientUid = Integer.parseInt(args[3]);

        Looper.prepareMainLooper();
        try {
            Native.markInHostProcess();
            System.load(libDir + "/libwayshim_consumer.so");
            WayshimRootHost host = new WayshimRootHost(clientUid);
            host.run(authority, token);
        } catch (Throwable t) {
            Log.e(TAG, "Fatal error in WayshimRootHost", t);
            System.exit(1);
        }
    }

    private void run(String authority, String token) throws Exception {
        HostBinder hostBinder = new HostBinder();
        Bundle extras = new Bundle();
        extras.putBinder(WayshimHostProvider.KEY_HOST_BINDER, hostBinder);

        Bundle reply = callHostProvider(authority, token, extras);
        if (reply == null) {
            throw new IllegalStateException("Null reply from WayshimHostProvider");
        }
        IBinder client = reply.getBinder(WayshimHostProvider.KEY_CLIENT_BINDER);
        if (client == null) {
            throw new IllegalStateException("Missing client binder in provider reply");
        }
        this.clientBinder = client;
        client.linkToDeath(() -> {
            Log.i(TAG, "App client died; shutting down WayshimRootHost");
            shutdownAll();
            System.exit(0);
        }, 0);

        Log.i(TAG, "WayshimRootHost ready (pid=" + android.os.Process.myPid() + ")");
        Looper.loop();
    }

    private static Bundle callHostProvider(String authority, String token, Bundle extras) throws Exception {
        try {
            return callHostProviderDirect(authority, token, extras);
        } catch (NoSuchMethodException | NoSuchFieldException | IllegalAccessException e) {
            Log.w(TAG, "Direct ContentProvider reflection failed; falling back to ContentResolver.call", e);
            return callHostProviderViaResolver(authority, token, extras);
        }
    }

    private static Bundle callHostProviderViaResolver(String authority, String token, Bundle extras) throws Exception {
        Class<?> at = Class.forName("android.app.ActivityThread");
        Object thread = at.getMethod("systemMain").invoke(null);
        Context sysCtx = (Context) at.getMethod("getSystemContext").invoke(thread);
        return sysCtx.getContentResolver().call(
                Uri.parse("content://" + authority),
                WayshimHostProvider.METHOD_REGISTER_HOST,
                token,
                extras);
    }

    private static Bundle callHostProviderDirect(String authority, String token, Bundle extras) throws Exception {
        Method getService = ActivityManager.class.getMethod("getService");
        Object am = getService.invoke(null);
        IBinder amToken = new Binder();
        Method getCp = am.getClass().getMethod(
                "getContentProviderExternal",
                String.class, int.class, IBinder.class, String.class);
        Object holder = getCp.invoke(am, authority, 0, amToken, TAG);
        if (holder == null) {
            throw new IllegalStateException("getContentProviderExternal returned null for " + authority);
        }
        Field providerField = holder.getClass().getField("provider");
        Object provider = providerField.get(holder);
        if (provider == null) {
            throw new IllegalStateException("ContentProviderHolder.provider is null");
        }
        try {
            if (Build.VERSION.SDK_INT >= 31) {
                AttributionSource attr = new AttributionSource.Builder(0)
                        .setPackageName("android")
                        .build();
                Method call = provider.getClass().getMethod(
                        "call", AttributionSource.class, String.class, String.class, String.class, Bundle.class);
                return (Bundle) call.invoke(
                        provider, attr, authority, WayshimHostProvider.METHOD_REGISTER_HOST, token, extras);
            } else {
                Method call = provider.getClass().getMethod(
                        "call", String.class, String.class, String.class, String.class, Bundle.class);
                return (Bundle) call.invoke(
                        provider, "android", authority, WayshimHostProvider.METHOD_REGISTER_HOST, token, extras);
            }
        } finally {
            try {
                Method removeCp = am.getClass().getMethod(
                        "removeContentProviderExternal", String.class, IBinder.class);
                removeCp.invoke(am, authority, amToken);
            } catch (Throwable ignored) {
            }
        }
    }

    private SessionEntry acquireSession(long id) {
        SessionEntry entry;
        synchronized (this) {
            entry = sessions.get(id);
        }
        if (entry == null) {
            return null;
        }
        synchronized (entry) {
            if (entry.closing) {
                return null;
            }
            entry.inFlight++;
            return entry;
        }
    }

    private static void releaseSession(SessionEntry entry) {
        if (entry == null) {
            return;
        }
        synchronized (entry) {
            entry.inFlight--;
            if (entry.inFlight <= 0) {
                entry.notifyAll();
            }
        }
    }

    private void destroySessionEntry(SessionEntry entry) {
        if (entry == null) {
            return;
        }
        boolean interrupted = false;
        synchronized (entry) {
            entry.closing = true;
            while (entry.inFlight > 0) {
                try {
                    entry.wait();
                } catch (InterruptedException e) {
                    interrupted = true;
                }
            }
        }
        if (interrupted) {
            Thread.currentThread().interrupt();
        }
        entry.clipAssembler.clear();
        entry.nativeInstance.destroy();
    }

    private void shutdownAll() {
        clipCallbackExecutor.shutdownNow();
        ArrayList<SessionEntry> snapshot = new ArrayList<>();
        synchronized (this) {
            for (int i = 0; i < sessions.size(); i++) {
                SessionEntry e = sessions.valueAt(i);
                if (e != null) {
                    snapshot.add(e);
                }
            }
            sessions.clear();
        }
        for (SessionEntry entry : snapshot) {
            try {
                destroySessionEntry(entry);
            } catch (Throwable ignored) {
            }
        }
    }

    private void sendCallbackInt(long sessionId, int code, int arg1) {
        IBinder cb = clientBinder;
        if (cb == null) return;
        Parcel data = Parcel.obtain();
        try {
            data.writeInterfaceToken(WayshimHostBridge.CLIENT_DESCRIPTOR);
            data.writeLong(sessionId);
            data.writeInt(arg1);
            cb.transact(code, data, null, IBinder.FLAG_ONEWAY);
        } catch (RemoteException ignored) {
        } finally {
            data.recycle();
        }
    }

    private void sendCallbackTwoInts(long sessionId, int code, int arg1, int arg2) {
        IBinder cb = clientBinder;
        if (cb == null) return;
        Parcel data = Parcel.obtain();
        try {
            data.writeInterfaceToken(WayshimHostBridge.CLIENT_DESCRIPTOR);
            data.writeLong(sessionId);
            data.writeInt(arg1);
            data.writeInt(arg2);
            cb.transact(code, data, null, IBinder.FLAG_ONEWAY);
        } catch (RemoteException ignored) {
        } finally {
            data.recycle();
        }
    }

    private void sendCallbackVoid(long sessionId, int code) {
        IBinder cb = clientBinder;
        if (cb == null) return;
        Parcel data = Parcel.obtain();
        try {
            data.writeInterfaceToken(WayshimHostBridge.CLIENT_DESCRIPTOR);
            data.writeLong(sessionId);
            cb.transact(code, data, null, IBinder.FLAG_ONEWAY);
        } catch (RemoteException ignored) {
        } finally {
            data.recycle();
        }
    }

    private void sendCallbackBool(long sessionId, int code, boolean val) {
        IBinder cb = clientBinder;
        if (cb == null) return;
        Parcel data = Parcel.obtain();
        try {
            data.writeInterfaceToken(WayshimHostBridge.CLIENT_DESCRIPTOR);
            data.writeLong(sessionId);
            data.writeInt(val ? 1 : 0);
            cb.transact(code, data, null, IBinder.FLAG_ONEWAY);
        } catch (RemoteException ignored) {
        } finally {
            data.recycle();
        }
    }

    private void sendCallbackBytes(long sessionId, int code, byte[] bytes) {
        IBinder cb = clientBinder;
        if (cb == null) return;
        if (bytes == null || bytes.length <= WayshimHostBridge.CLIP_CHUNK_THRESHOLD) {
            Parcel data = Parcel.obtain();
            try {
                data.writeInterfaceToken(WayshimHostBridge.CLIENT_DESCRIPTOR);
                data.writeLong(sessionId);
                data.writeByteArray(bytes);
                cb.transact(code, data, null, IBinder.FLAG_ONEWAY);
            } catch (RemoteException ignored) {
            } finally {
                data.recycle();
            }
            return;
        }
        if (bytes.length > WayshimHostBridge.MAX_CLIPBOARD_BYTES) {
            Log.w(TAG, "Clipboard callback exceeds max size: " + bytes.length);
            return;
        }
        final long transferId = nextTransferId.getAndIncrement();
        final int totalLen = bytes.length;
        try {
            clipCallbackExecutor.execute(() -> {
                IBinder activeCb = clientBinder;
                if (activeCb == null || !activeCb.isBinderAlive()) {
                    return;
                }
                for (int offset = 0; offset < totalLen; offset += WayshimHostBridge.CLIP_CHUNK_THRESHOLD) {
                    int len = Math.min(WayshimHostBridge.CLIP_CHUNK_THRESHOLD, totalLen - offset);
                    Parcel data = Parcel.obtain();
                    try {
                        data.writeInterfaceToken(WayshimHostBridge.CLIENT_DESCRIPTOR);
                        data.writeLong(sessionId);
                        data.writeLong(transferId);
                        data.writeInt(totalLen);
                        data.writeInt(offset);
                        data.writeByteArray(bytes, offset, len);
                        activeCb.transact(WayshimHostBridge.CB_CLIP_UTF8_CHUNK, data, null, 0);
                    } catch (RemoteException ignored) {
                        break;
                    } finally {
                        data.recycle();
                    }
                }
            });
        } catch (java.util.concurrent.RejectedExecutionException ignored) {
        }
    }

    /** Callback proxy passed to {@code nativeStart} for clipboard events. */
    private final class RemoteClipboardTarget {
        private final long sessionId;

        RemoteClipboardTarget(long sessionId) {
            this.sessionId = sessionId;
        }

        @SuppressWarnings("unused")
        public void nativeClipListening(boolean enable) {
            sendCallbackBool(sessionId, WayshimHostBridge.CB_CLIP_LISTENING, enable);
        }

        @SuppressWarnings("unused")
        public void nativeSetClipboardUtf8(byte[] utf8) {
            sendCallbackBytes(sessionId, WayshimHostBridge.CB_CLIP_UTF8, utf8);
        }
    }

    /** Callback proxy passed to {@code nativeStart} / {@code nativeSetActivityTarget}. */
    private final class RemoteActivityTarget {
        private final long sessionId;

        RemoteActivityTarget(long sessionId) {
            this.sessionId = sessionId;
        }

        @SuppressWarnings("unused")
        public void onFallback() {
            sendCallbackVoid(sessionId, WayshimHostBridge.CB_ON_FALLBACK);
        }

        @SuppressWarnings("unused")
        public void onDisplayError(int error) {
            sendCallbackInt(sessionId, WayshimHostBridge.CB_ON_DISPLAY_ERROR, error);
        }

        @SuppressWarnings("unused")
        public void nativeSetConsumerVar(int var, int value) {
            sendCallbackTwoInts(sessionId, WayshimHostBridge.CB_SET_CONSUMER_VAR, var, value);
        }
    }

    private final class HostBinder extends Binder {
        @Override
        protected boolean onTransact(int code, Parcel data, Parcel reply, int flags) throws RemoteException {
            if (code == INTERFACE_TRANSACTION) {
                reply.writeString(WayshimHostBridge.HOST_DESCRIPTOR);
                return true;
            }
            int callingUid = Binder.getCallingUid();
            if (callingUid != expectedClientUid && callingUid != 0) {
                Log.w(TAG, "Rejected unauthorized caller uid=" + callingUid);
                throw new SecurityException("Unauthorized caller uid=" + callingUid);
            }
            data.enforceInterface(WayshimHostBridge.HOST_DESCRIPTOR);
            if (code == WayshimHostBridge.TX_PING) {
                reply.writeNoException();
                return true;
            }
            if (code == WayshimHostBridge.TX_CREATE) {
                Native n = new Native();
                SessionEntry entry = new SessionEntry(n);
                long id;
                synchronized (WayshimRootHost.this) {
                    id = nextSessionId++;
                    sessions.put(id, entry);
                }
                n.setStateTarget(() -> sendCallbackVoid(id, WayshimHostBridge.CB_STATE_RUN));
                reply.writeNoException();
                reply.writeLong(id);
                return true;
            }
            if (code == WayshimHostBridge.TX_DESTROY) {
                long id = data.readLong();
                SessionEntry removed;
                synchronized (WayshimRootHost.this) {
                    removed = sessions.get(id);
                    sessions.remove(id);
                }
                destroySessionEntry(removed);
                reply.writeNoException();
                return true;
            }

            long id = data.readLong();
            SessionEntry entry = acquireSession(id);
            try {
                Native n = entry != null ? entry.nativeInstance : null;
                switch (code) {
                    case WayshimHostBridge.TX_CONFIGURE: {
                        String socketPath = data.readString();
                        boolean useRoot = data.readInt() != 0;
                        String helperPath = data.readString();
                        String bridgePath = data.readString();
                        boolean topAppEnable = data.readInt() != 0;
                        String topAppPath = data.readString();
                        String topAppStops = data.readString();
                        boolean hdrEnabled = data.readInt() != 0;
                        boolean hdr10Supported = data.readInt() != 0;
                        if (n != null) {
                            n.configure(socketPath, useRoot, helperPath, bridgePath,
                                    topAppEnable, topAppPath, topAppStops, hdrEnabled, hdr10Supported);
                        }
                        reply.writeNoException();
                        return true;
                    }
                    case WayshimHostBridge.TX_START: {
                        Surface surface = WayshimHostBridge.readSurface(data);
                        SurfaceControl sc = WayshimHostBridge.readSurfaceControl(data);
                        try {
                            boolean hasClip = data.readInt() != 0;
                            boolean hasAct = data.readInt() != 0;
                            if (n != null) {
                                Object clipTarget = hasClip ? new RemoteClipboardTarget(id) : null;
                                Object actTarget = hasAct ? new RemoteActivityTarget(id) : null;
                                n.start(surface, sc, clipTarget, actTarget);
                            }
                        } finally {
                            if (surface != null) surface.release();
                            if (sc != null) sc.release();
                        }
                        reply.writeNoException();
                        return true;
                    }
                    case WayshimHostBridge.TX_STOP: {
                        if (n != null) n.stop();
                        reply.writeNoException();
                        return true;
                    }
                    case WayshimHostBridge.TX_DETACH_SURFACE: {
                        if (n != null) n.detachSurface();
                        reply.writeNoException();
                        return true;
                    }
                    case WayshimHostBridge.TX_HAS_ACTIVITY_TARGET: {
                        boolean hasAct = data.readInt() != 0;
                        if (n != null) {
                            n.setActivityTarget(hasAct ? new RemoteActivityTarget(id) : null);
                        }
                        reply.writeNoException();
                        return true;
                    }
                    case WayshimHostBridge.TX_DISCONNECT_CLIENT: {
                        if (n != null) n.disconnectClient();
                        reply.writeNoException();
                        return true;
                    }
                    case WayshimHostBridge.TX_GET_CLIENT_PID: {
                        int pid = n != null ? n.getClientPid() : 0;
                        reply.writeNoException();
                        reply.writeInt(pid);
                        return true;
                    }
                    case WayshimHostBridge.TX_SET_FOCUSED: {
                        boolean focused = data.readInt() != 0;
                        if (n != null) n.setFocused(focused);
                        reply.writeNoException();
                        return true;
                    }
                    case WayshimHostBridge.TX_SET_CUSTOM_RES: {
                        int w = data.readInt();
                        int h = data.readInt();
                        if (n != null) n.setCustomResolution(w, h);
                        reply.writeNoException();
                        return true;
                    }
                    case WayshimHostBridge.TX_SET_DISPLAY_SCALE: {
                        int scale = data.readInt();
                        if (n != null) n.setDisplayScale(scale);
                        reply.writeNoException();
                        return true;
                    }
                    case WayshimHostBridge.TX_SET_SCREEN_SIZE: {
                        int w = data.readInt();
                        int h = data.readInt();
                        if (n != null) n.setScreenSize(w, h);
                        reply.writeNoException();
                        return true;
                    }
                    case WayshimHostBridge.TX_SEND_TOUCH: {
                        int action = data.readInt();
                        float x = data.readFloat();
                        float y = data.readFloat();
                        int pointerId = data.readInt();
                        if (n != null) n.sendTouch(action, x, y, pointerId);
                        return true;
                    }
                    case WayshimHostBridge.TX_SEND_TOUCH_FRAME: {
                        if (n != null) n.sendTouchFrame();
                        return true;
                    }
                    case WayshimHostBridge.TX_SEND_TOUCH_BATCH: {
                        int count = data.readInt();
                        boolean withFrame = data.readInt() != 0;
                        if (count > 0 && count <= WayshimHostBridge.MAX_TOUCH_BATCH) {
                            int[] actions = new int[count];
                            float[] xs = new float[count];
                            float[] ys = new float[count];
                            int[] ids = new int[count];
                            for (int i = 0; i < count; i++) {
                                actions[i] = data.readInt();
                                xs[i] = data.readFloat();
                                ys[i] = data.readFloat();
                                ids[i] = data.readInt();
                            }
                            if (n != null) {
                                n.sendTouchBatch(actions, xs, ys, ids, count, withFrame);
                            }
                        } else if (withFrame && n != null) {
                            n.sendTouchFrame();
                        }
                        return true;
                    }
                    case WayshimHostBridge.TX_SEND_KEY: {
                        int action = data.readInt();
                        int keycode = data.readInt();
                        if (n != null) n.sendKey(action, keycode);
                        return true;
                    }
                    case WayshimHostBridge.TX_SEND_MOUSE_MOTION: {
                        float x = data.readFloat();
                        float y = data.readFloat();
                        float dx = data.readFloat();
                        float dy = data.readFloat();
                        if (n != null) n.sendMouseMotion(x, y, dx, dy);
                        return true;
                    }
                    case WayshimHostBridge.TX_SEND_MOUSE_BUTTON: {
                        int button = data.readInt();
                        boolean pressed = data.readInt() != 0;
                        if (n != null) n.sendMouseButton(button, pressed);
                        return true;
                    }
                    case WayshimHostBridge.TX_SEND_MOUSE_SCROLL: {
                        int axis = data.readInt();
                        float value = data.readFloat();
                        if (n != null) n.sendMouseScroll(axis, value);
                        return true;
                    }
                    case WayshimHostBridge.TX_SEND_TABLET_SAMPLE: {
                        int toolId = data.readInt();
                        int toolType = data.readInt();
                        int capabilities = data.readInt();
                        int deviceId = data.readInt();
                        float x = data.readFloat();
                        float y = data.readFloat();
                        float pressure = data.readFloat();
                        float tiltX = data.readFloat();
                        float tiltY = data.readFloat();
                        float distance = data.readFloat();
                        int tflags = data.readInt();
                        int buttons = data.readInt();
                        long timeMsec = data.readLong();
                        if (n != null) {
                            n.sendTabletSample(toolId, toolType, capabilities, deviceId,
                                    x, y, pressure, tiltX, tiltY, distance, tflags, buttons, timeMsec);
                        }
                        return true;
                    }
                    case WayshimHostBridge.TX_SET_REFRESH_RATE: {
                        float hz = data.readFloat();
                        if (n != null) n.setRefreshRate(hz);
                        reply.writeNoException();
                        return true;
                    }
                    case WayshimHostBridge.TX_SEND_CLIPBOARD: {
                        byte[] bytes = data.createByteArray();
                        if (n != null) n.sendClipboard(bytes);
                        reply.writeNoException();
                        return true;
                    }
                    case WayshimHostBridge.TX_SEND_CLIPBOARD_CHUNK: {
                        long transferId = data.readLong();
                        int totalLen = data.readInt();
                        int offset = data.readInt();
                        byte[] chunk = data.createByteArray();
                        if (entry != null && n != null) {
                            byte[] full = entry.clipAssembler.accept(transferId, totalLen, offset, chunk);
                            if (full != null) {
                                n.sendClipboard(full);
                            }
                        }
                        reply.writeNoException();
                        return true;
                    }
                    case WayshimHostBridge.TX_SEND_TEXT_INPUT: {
                        byte[] bytes = data.createByteArray();
                        if (n != null) n.sendTextInput(bytes);
                        reply.writeNoException();
                        return true;
                    }
                    case WayshimHostBridge.TX_SET_MIC_ENABLED: {
                        boolean enabled = data.readInt() != 0;
                        if (n != null) n.setMicEnabled(enabled);
                        reply.writeNoException();
                        return true;
                    }
                    case WayshimHostBridge.TX_SET_AUDIO_LATENCY: {
                        int spk = data.readInt();
                        int mic = data.readInt();
                        if (n != null) n.setAudioLatency(spk, mic);
                        reply.writeNoException();
                        return true;
                    }
                    case WayshimHostBridge.TX_SET_AUDIO_KEEPALIVE: {
                        boolean enabled = data.readInt() != 0;
                        if (n != null) n.setAudioKeepalive(enabled);
                        reply.writeNoException();
                        return true;
                    }
                    default:
                        return super.onTransact(code, data, reply, flags);
                }
            } finally {
                releaseSession(entry);
            }
        }
    }
}
