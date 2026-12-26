package com.wayshim.consumer;

import android.content.Context;
import android.os.IBinder;
import android.os.Parcel;
import android.os.RemoteException;
import android.util.Log;
import android.view.Surface;
import android.view.SurfaceControl;

/**
 * JNI transport surface for the display consumer. All native methods bind by name to
 * {@code Java_com_wayshim_consumer_Native_*} in {@code jni/native_consumer.c}.
 *
 * <p>When {@link #initHostContext(Context, boolean)} enables root host mode and {@code su}
 * is available, calls are transparently routed through {@link BinderTransport} to
 * {@link WayshimRootHost}; otherwise {@link LocalTransport} invokes in-process JNI directly.
 */
public final class Native {
    private static final String TAG = "WayshimNative";
    private static volatile boolean inHostProcess = false;
    private static volatile boolean rootHostEnabled = false;
    private static volatile Context appContext;

    public interface ActivityCallbacks {
        void onFallback();
        void onDisplayError(int error);
        void nativeSetConsumerVar(int var, int value);
    }

    public interface ClipboardCallbacks {
        void nativeClipListening(boolean enable);
        void nativeSetClipboardUtf8(byte[] utf8);
    }

    private interface Transport {
        void destroy();
        void configure(String socketPath, boolean useRoot, String helperPath, String bridgePath,
                       boolean topAppEnable, String topAppPath, String topAppStops,
                       boolean hdrEnabled, boolean hdr10Supported);
        void start(Surface surface, SurfaceControl surfaceControl,
                   Object clipboardTarget, Object activityTarget);
        void stop();
        void detachSurface();
        void setActivityTarget(Object activityTarget);
        void setStateTarget(Runnable stateTarget);
        void disconnectClient();
        int getClientPid();
        void setFocused(boolean focused);
        void setCustomResolution(int width, int height);
        void setDisplayScale(int scale120);
        void setScreenSize(int width, int height);
        void sendTouch(int action, float x, float y, int pointerId);
        void sendTouchFrame();
        void sendTouchBatch(int[] actions, float[] xs, float[] ys, int[] pointerIds,
                            int count, boolean withFrame);
        void sendKey(int action, int keycode);
        void sendMouseMotion(float x, float y, float dx, float dy);
        void sendMouseButton(int button, boolean pressed);
        void sendMouseScroll(int axis, float value);
        void sendTabletSample(int toolId, int toolType, int capabilities, int deviceId,
                              float x, float y, float pressure, float tiltX, float tiltY,
                              float distance, int flags, int buttons, long timeMsec);
        void setRefreshRate(float hz);
        void sendClipboard(byte[] data);
        void sendTextInput(byte[] data);
        void setMicEnabled(boolean enabled);
        void setAudioLatency(int speakerMs, int micMs);
        void setAudioKeepalive(boolean enabled);
    }

    private final Transport transport;

    static void markInHostProcess() {
        inHostProcess = true;
    }

    static void initHostContext(Context context, boolean enableRootHost) {
        Context app = context != null ? context.getApplicationContext() : null;
        appContext = app;
        rootHostEnabled = enableRootHost;
        if (!inHostProcess && enableRootHost && app != null) {
            WayshimHostClient.prewarmAsync(app);
        }
    }

    public Native() {
        Transport selected = null;
        if (!inHostProcess && rootHostEnabled && appContext != null) {
            WayshimHostClient.HostConnection conn = WayshimHostClient.getOrStartConnection(appContext);
            if (conn != null) {
                long id = BinderTransport.remoteCreate(conn.binder);
                if (id > 0) {
                    selected = new BinderTransport(conn.binder, conn.generation, id);
                }
            }
        }
        this.transport = selected != null ? selected : new LocalTransport(nativeCreate());
    }

    public void destroy() { transport.destroy(); }
    public void configure(String socketPath, boolean useRoot, String helperPath, String bridgePath,
                          boolean topAppEnable, String topAppPath, String topAppStops,
                          boolean hdrEnabled, boolean hdr10Supported) {
        transport.configure(socketPath, useRoot, helperPath, bridgePath,
                topAppEnable, topAppPath, topAppStops, hdrEnabled, hdr10Supported);
    }
    public void start(Surface surface, SurfaceControl surfaceControl, Object clipboardTarget, Object activityTarget) {
        transport.start(surface, surfaceControl, clipboardTarget, activityTarget);
    }
    public void stop() { transport.stop(); }
    public void detachSurface() { transport.detachSurface(); }
    public void setActivityTarget(Object activityTarget) { transport.setActivityTarget(activityTarget); }
    public void setStateTarget(Runnable stateTarget) { transport.setStateTarget(stateTarget); }
    public void disconnectClient() { transport.disconnectClient(); }
    public int getClientPid() { return transport.getClientPid(); }
    public void setFocused(boolean focused) { transport.setFocused(focused); }
    public void setCustomResolution(int width, int height) { transport.setCustomResolution(width, height); }
    public void setDisplayScale(int scale120) { transport.setDisplayScale(scale120); }
    public void setScreenSize(int width, int height) { transport.setScreenSize(width, height); }
    public void sendTouch(int action, float x, float y, int pointerId) { transport.sendTouch(action, x, y, pointerId); }
    public void sendTouchFrame() { transport.sendTouchFrame(); }
    public void sendTouchBatch(int[] actions, float[] xs, float[] ys, int[] pointerIds,
                               int count, boolean withFrame) {
        transport.sendTouchBatch(actions, xs, ys, pointerIds, count, withFrame);
    }
    public void sendKey(int action, int keycode) { transport.sendKey(action, keycode); }
    public void sendMouseMotion(float x, float y, float dx, float dy) { transport.sendMouseMotion(x, y, dx, dy); }
    public void sendMouseButton(int button, boolean pressed) { transport.sendMouseButton(button, pressed); }
    public void sendMouseScroll(int axis, float value) { transport.sendMouseScroll(axis, value); }
    public void sendTabletSample(int toolId, int toolType, int capabilities, int deviceId,
                                 float x, float y, float pressure, float tiltX, float tiltY,
                                 float distance, int flags, int buttons, long timeMsec) {
        transport.sendTabletSample(toolId, toolType, capabilities, deviceId,
                x, y, pressure, tiltX, tiltY, distance, flags, buttons, timeMsec);
    }
    public void setRefreshRate(float hz) { transport.setRefreshRate(hz); }
    public void sendClipboard(byte[] data) { transport.sendClipboard(data); }
    public void sendTextInput(byte[] data) { transport.sendTextInput(data); }
    public void setMicEnabled(boolean enabled) { transport.setMicEnabled(enabled); }
    public void setAudioLatency(int speakerMs, int micMs) { transport.setAudioLatency(speakerMs, micMs); }
    public void setAudioKeepalive(boolean enabled) { transport.setAudioKeepalive(enabled); }

    // ---- In-process JNI transport ----

    private static final class LocalTransport implements Transport {
        private final Object stateLock = new Object();
        private long handle;
        private int inFlight = 0;
        private boolean closing = false;

        LocalTransport(long handle) { this.handle = handle; }

        private long acquireHandle() {
            synchronized (stateLock) {
                if (closing || handle == 0) {
                    return 0;
                }
                inFlight++;
                return handle;
            }
        }

        private void releaseHandle() {
            synchronized (stateLock) {
                inFlight--;
                if (inFlight <= 0) {
                    stateLock.notifyAll();
                }
            }
        }

        @Override public void destroy() {
            long toDestroy;
            boolean interrupted = false;
            synchronized (stateLock) {
                closing = true;
                while (inFlight > 0) {
                    try {
                        stateLock.wait();
                    } catch (InterruptedException e) {
                        interrupted = true;
                    }
                }
                toDestroy = handle;
                handle = 0;
            }
            if (interrupted) {
                Thread.currentThread().interrupt();
            }
            if (toDestroy != 0) {
                nativeDestroy(toDestroy);
            }
        }
        @Override public void configure(String s, boolean r, String h, String b, boolean te, String tp, String ts, boolean hdr, boolean h10) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeConfigure(hnd, s, r, h, b, te, tp, ts, hdr, h10); } finally { releaseHandle(); }
        }
        @Override public void start(Surface s, SurfaceControl sc, Object cb, Object act) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeStart(hnd, s, sc, cb, act); } finally { releaseHandle(); }
        }
        @Override public void stop() {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeStop(hnd); } finally { releaseHandle(); }
        }
        @Override public void detachSurface() {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeDetachSurface(hnd); } finally { releaseHandle(); }
        }
        @Override public void setActivityTarget(Object act) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSetActivityTarget(hnd, act); } finally { releaseHandle(); }
        }
        @Override public void setStateTarget(Runnable st) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSetStateTarget(hnd, st); } finally { releaseHandle(); }
        }
        @Override public void disconnectClient() {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeDisconnectClient(hnd); } finally { releaseHandle(); }
        }
        @Override public int getClientPid() {
            long hnd = acquireHandle(); if (hnd == 0) return 0;
            try { return nativeGetClientPid(hnd); } finally { releaseHandle(); }
        }
        @Override public void setFocused(boolean f) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSetFocused(hnd, f); } finally { releaseHandle(); }
        }
        @Override public void setCustomResolution(int w, int h) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSetCustomResolution(hnd, w, h); } finally { releaseHandle(); }
        }
        @Override public void setDisplayScale(int sc) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSetDisplayScale(hnd, sc); } finally { releaseHandle(); }
        }
        @Override public void setScreenSize(int w, int h) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSetScreenSize(hnd, w, h); } finally { releaseHandle(); }
        }
        @Override public void sendTouch(int a, float x, float y, int id) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSendTouch(hnd, a, x, y, id); } finally { releaseHandle(); }
        }
        @Override public void sendTouchFrame() {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSendTouchFrame(hnd); } finally { releaseHandle(); }
        }
        @Override public void sendTouchBatch(int[] actions, float[] xs, float[] ys, int[] ids,
                                             int count, boolean withFrame) {
            int safeCount = (actions == null || xs == null || ys == null || ids == null)
                    ? 0
                    : Math.min(count, Math.min(actions.length,
                            Math.min(xs.length, Math.min(ys.length, ids.length))));
            long hnd = acquireHandle(); if (hnd == 0) return;
            try {
                for (int i = 0; i < safeCount; i++) {
                    nativeSendTouch(hnd, actions[i], xs[i], ys[i], ids[i]);
                }
                if (withFrame) {
                    nativeSendTouchFrame(hnd);
                }
            } finally {
                releaseHandle();
            }
        }
        @Override public void sendKey(int a, int k) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSendKey(hnd, a, k); } finally { releaseHandle(); }
        }
        @Override public void sendMouseMotion(float x, float y, float dx, float dy) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSendMouseMotion(hnd, x, y, dx, dy); } finally { releaseHandle(); }
        }
        @Override public void sendMouseButton(int b, boolean p) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSendMouseButton(hnd, b, p); } finally { releaseHandle(); }
        }
        @Override public void sendMouseScroll(int ax, float v) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSendMouseScroll(hnd, ax, v); } finally { releaseHandle(); }
        }
        @Override public void sendTabletSample(int tid, int tt, int cap, int did, float x, float y, float p,
                                               float tx, float ty, float d, int fl, int btn, long tm) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSendTabletSample(hnd, tid, tt, cap, did, x, y, p, tx, ty, d, fl, btn, tm); } finally { releaseHandle(); }
        }
        @Override public void setRefreshRate(float hz) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSetRefreshRate(hnd, hz); } finally { releaseHandle(); }
        }
        @Override public void sendClipboard(byte[] d) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSendClipboard(hnd, d); } finally { releaseHandle(); }
        }
        @Override public void sendTextInput(byte[] d) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSendTextInput(hnd, d); } finally { releaseHandle(); }
        }
        @Override public void setMicEnabled(boolean e) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSetMicEnabled(hnd, e); } finally { releaseHandle(); }
        }
        @Override public void setAudioLatency(int s, int m) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSetAudioLatency(hnd, s, m); } finally { releaseHandle(); }
        }
        @Override public void setAudioKeepalive(boolean e) {
            long hnd = acquireHandle(); if (hnd == 0) return;
            try { nativeSetAudioKeepalive(hnd, e); } finally { releaseHandle(); }
        }
    }

    // ---- Remote Binder transport (WayshimRootHost) ----

    private static final class BinderTransport implements Transport {
        private interface ParcelWriter { void write(Parcel p); }

        private static final java.util.concurrent.atomic.AtomicLong nextTransferId =
                new java.util.concurrent.atomic.AtomicLong(1L);

        private final Object stateLock = new Object();
        private final long hostGeneration;
        private IBinder hostBinder;
        private long sessionId;

        BinderTransport(IBinder hostBinder, long hostGeneration, long sessionId) {
            this.hostBinder = hostBinder;
            this.hostGeneration = hostGeneration;
            this.sessionId = sessionId;
        }

        private long snapshotSessionId() {
            synchronized (stateLock) {
                return (hostBinder != null && sessionId != 0) ? sessionId : 0;
            }
        }

        private void clearIfMatches(IBinder expectedBinder, long expectedId) {
            boolean cleared = false;
            synchronized (stateLock) {
                if (hostBinder == expectedBinder && sessionId == expectedId && expectedId != 0) {
                    hostBinder = null;
                    sessionId = 0;
                    cleared = true;
                }
            }
            if (cleared) {
                WayshimHostClient.removeTargets(hostGeneration, expectedId);
            }
        }

        static long remoteCreate(IBinder binder) {
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(WayshimHostBridge.HOST_DESCRIPTOR);
                binder.transact(WayshimHostBridge.TX_CREATE, data, reply, 0);
                reply.readException();
                return reply.readLong();
            } catch (RemoteException e) {
                Log.w(TAG, "remoteCreate failed", e);
                return 0;
            } finally {
                data.recycle();
                reply.recycle();
            }
        }

        private boolean transactVoid(int code, boolean oneway, ParcelWriter writer) {
            final IBinder binder;
            final long id;
            synchronized (stateLock) {
                binder = hostBinder;
                id = sessionId;
            }
            if (binder == null || id == 0) return false;
            Parcel data = Parcel.obtain();
            Parcel reply = oneway ? null : Parcel.obtain();
            try {
                data.writeInterfaceToken(WayshimHostBridge.HOST_DESCRIPTOR);
                data.writeLong(id);
                if (writer != null) writer.write(data);
                binder.transact(code, data, reply, oneway ? IBinder.FLAG_ONEWAY : 0);
                if (reply != null) reply.readException();
                return true;
            } catch (android.os.DeadObjectException e) {
                Log.w(TAG, "Remote host dead during code=" + code, e);
                clearIfMatches(binder, id);
                return false;
            } catch (RemoteException e) {
                Log.w(TAG, "Remote call failed code=" + code, e);
                return false;
            } finally {
                data.recycle();
                if (reply != null) reply.recycle();
            }
        }

        private int transactInt(int code, int fallback) {
            final IBinder binder;
            final long id;
            synchronized (stateLock) {
                binder = hostBinder;
                id = sessionId;
            }
            if (binder == null || id == 0) return fallback;
            Parcel data = Parcel.obtain();
            Parcel reply = Parcel.obtain();
            try {
                data.writeInterfaceToken(WayshimHostBridge.HOST_DESCRIPTOR);
                data.writeLong(id);
                binder.transact(code, data, reply, 0);
                reply.readException();
                return reply.readInt();
            } catch (android.os.DeadObjectException e) {
                Log.w(TAG, "Remote host dead during int code=" + code, e);
                clearIfMatches(binder, id);
                return fallback;
            } catch (RemoteException e) {
                Log.w(TAG, "Remote int call failed code=" + code, e);
                return fallback;
            } finally {
                data.recycle();
                reply.recycle();
            }
        }

        @Override public void destroy() {
            final IBinder binder;
            final long id;
            synchronized (stateLock) {
                binder = hostBinder;
                id = sessionId;
                hostBinder = null;
                sessionId = 0;
            }
            if (id != 0) {
                if (binder != null && binder.isBinderAlive()) {
                    Parcel data = Parcel.obtain();
                    Parcel reply = Parcel.obtain();
                    try {
                        data.writeInterfaceToken(WayshimHostBridge.HOST_DESCRIPTOR);
                        data.writeLong(id);
                        binder.transact(WayshimHostBridge.TX_DESTROY, data, reply, 0);
                        reply.readException();
                    } catch (RemoteException ignored) {
                    } finally {
                        data.recycle();
                        reply.recycle();
                    }
                }
                WayshimHostClient.removeTargets(hostGeneration, id);
            }
        }

        @Override public void configure(String s, boolean r, String h, String b, boolean te, String tp, String ts, boolean hdr, boolean h10) {
            transactVoid(WayshimHostBridge.TX_CONFIGURE, false, p -> {
                p.writeString(s);
                p.writeInt(r ? 1 : 0);
                p.writeString(h);
                p.writeString(b);
                p.writeInt(te ? 1 : 0);
                p.writeString(tp);
                p.writeString(ts);
                p.writeInt(hdr ? 1 : 0);
                p.writeInt(h10 ? 1 : 0);
            });
        }

        @Override public void start(Surface s, SurfaceControl sc, Object cb, Object act) {
            long id = snapshotSessionId();
            if (id == 0) return;
            WayshimHostClient.CallbackTargets targets = WayshimHostClient.getTargets(hostGeneration, id);
            targets.clipboardTarget = cb instanceof ClipboardCallbacks ? (ClipboardCallbacks) cb : null;
            targets.activityTarget = act instanceof ActivityCallbacks ? (ActivityCallbacks) act : null;
            transactVoid(WayshimHostBridge.TX_START, false, p -> {
                WayshimHostBridge.writeSurface(p, s);
                WayshimHostBridge.writeSurfaceControl(p, sc);
                p.writeInt(targets.clipboardTarget != null ? 1 : 0);
                p.writeInt(targets.activityTarget != null ? 1 : 0);
            });
        }

        @Override public void stop() { transactVoid(WayshimHostBridge.TX_STOP, false, null); }
        @Override public void detachSurface() { transactVoid(WayshimHostBridge.TX_DETACH_SURFACE, false, null); }

        @Override public void setActivityTarget(Object act) {
            long id = snapshotSessionId();
            if (id == 0) return;
            ActivityCallbacks cb = act instanceof ActivityCallbacks ? (ActivityCallbacks) act : null;
            WayshimHostClient.getTargets(hostGeneration, id).activityTarget = cb;
            transactVoid(WayshimHostBridge.TX_HAS_ACTIVITY_TARGET, false, p -> p.writeInt(cb != null ? 1 : 0));
        }

        @Override public void setStateTarget(Runnable st) {
            long id = snapshotSessionId();
            if (id == 0) return;
            WayshimHostClient.getTargets(hostGeneration, id).stateTarget = st;
        }
        @Override public void disconnectClient() { transactVoid(WayshimHostBridge.TX_DISCONNECT_CLIENT, false, null); }
        @Override public int getClientPid() { return transactInt(WayshimHostBridge.TX_GET_CLIENT_PID, 0); }
        @Override public void setFocused(boolean f) { transactVoid(WayshimHostBridge.TX_SET_FOCUSED, false, p -> p.writeInt(f ? 1 : 0)); }
        @Override public void setCustomResolution(int w, int h) { transactVoid(WayshimHostBridge.TX_SET_CUSTOM_RES, false, p -> { p.writeInt(w); p.writeInt(h); }); }
        @Override public void setDisplayScale(int sc) { transactVoid(WayshimHostBridge.TX_SET_DISPLAY_SCALE, false, p -> p.writeInt(sc)); }
        @Override public void setScreenSize(int w, int h) { transactVoid(WayshimHostBridge.TX_SET_SCREEN_SIZE, false, p -> { p.writeInt(w); p.writeInt(h); }); }
        @Override public void sendTouch(int a, float x, float y, int id) { transactVoid(WayshimHostBridge.TX_SEND_TOUCH, true, p -> { p.writeInt(a); p.writeFloat(x); p.writeFloat(y); p.writeInt(id); }); }
        @Override public void sendTouchFrame() { transactVoid(WayshimHostBridge.TX_SEND_TOUCH_FRAME, true, null); }
        @Override public void sendTouchBatch(int[] actions, float[] xs, float[] ys, int[] ids,
                                             int count, boolean withFrame) {
            int safeCount = (actions == null || xs == null || ys == null || ids == null)
                    ? 0
                    : Math.min(count, Math.min(actions.length,
                            Math.min(xs.length, Math.min(ys.length, ids.length))));
            if (safeCount <= 0) {
                if (withFrame) sendTouchFrame();
                return;
            }
            WayshimHostBridge.forEachTouchBatchChunk(safeCount, withFrame, (offset, chunkLen, chunkWithFrame) ->
                    transactVoid(WayshimHostBridge.TX_SEND_TOUCH_BATCH, true, p -> {
                        p.writeInt(chunkLen);
                        p.writeInt(chunkWithFrame ? 1 : 0);
                        for (int i = 0; i < chunkLen; i++) {
                            int idx = offset + i;
                            p.writeInt(actions[idx]);
                            p.writeFloat(xs[idx]);
                            p.writeFloat(ys[idx]);
                            p.writeInt(ids[idx]);
                        }
                    }));
        }
        @Override public void sendKey(int a, int k) { transactVoid(WayshimHostBridge.TX_SEND_KEY, true, p -> { p.writeInt(a); p.writeInt(k); }); }
        @Override public void sendMouseMotion(float x, float y, float dx, float dy) { transactVoid(WayshimHostBridge.TX_SEND_MOUSE_MOTION, true, p -> { p.writeFloat(x); p.writeFloat(y); p.writeFloat(dx); p.writeFloat(dy); }); }
        @Override public void sendMouseButton(int b, boolean pr) { transactVoid(WayshimHostBridge.TX_SEND_MOUSE_BUTTON, true, p -> { p.writeInt(b); p.writeInt(pr ? 1 : 0); }); }
        @Override public void sendMouseScroll(int ax, float v) { transactVoid(WayshimHostBridge.TX_SEND_MOUSE_SCROLL, true, p -> { p.writeInt(ax); p.writeFloat(v); }); }
        @Override public void sendTabletSample(int tid, int tt, int cap, int did, float x, float y, float pr,
                                               float tx, float ty, float d, int fl, int btn, long tm) {
            transactVoid(WayshimHostBridge.TX_SEND_TABLET_SAMPLE, true, p -> {
                p.writeInt(tid); p.writeInt(tt); p.writeInt(cap); p.writeInt(did);
                p.writeFloat(x); p.writeFloat(y); p.writeFloat(pr);
                p.writeFloat(tx); p.writeFloat(ty); p.writeFloat(d);
                p.writeInt(fl); p.writeInt(btn); p.writeLong(tm);
            });
        }
        @Override public void setRefreshRate(float hz) { transactVoid(WayshimHostBridge.TX_SET_REFRESH_RATE, false, p -> p.writeFloat(hz)); }
        @Override public void sendClipboard(byte[] d) {
            if (d == null || d.length <= WayshimHostBridge.CLIP_CHUNK_THRESHOLD) {
                transactVoid(WayshimHostBridge.TX_SEND_CLIPBOARD, false, p -> p.writeByteArray(d));
                return;
            }
            if (d.length > WayshimHostBridge.MAX_CLIPBOARD_BYTES) {
                Log.w(TAG, "Clipboard payload exceeds max size: " + d.length);
                return;
            }
            long transferId = nextTransferId.getAndIncrement();
            int totalLen = d.length;
            for (int offset = 0; offset < totalLen; offset += WayshimHostBridge.CLIP_CHUNK_THRESHOLD) {
                int len = Math.min(WayshimHostBridge.CLIP_CHUNK_THRESHOLD, totalLen - offset);
                final int chunkOffset = offset;
                if (!transactVoid(WayshimHostBridge.TX_SEND_CLIPBOARD_CHUNK, false, p -> {
                    p.writeLong(transferId);
                    p.writeInt(totalLen);
                    p.writeInt(chunkOffset);
                    p.writeByteArray(d, chunkOffset, len);
                })) {
                    break;
                }
            }
        }
        @Override public void sendTextInput(byte[] d) { transactVoid(WayshimHostBridge.TX_SEND_TEXT_INPUT, false, p -> p.writeByteArray(d)); }
        @Override public void setMicEnabled(boolean e) { transactVoid(WayshimHostBridge.TX_SET_MIC_ENABLED, false, p -> p.writeInt(e ? 1 : 0)); }
        @Override public void setAudioLatency(int s, int m) { transactVoid(WayshimHostBridge.TX_SET_AUDIO_LATENCY, false, p -> { p.writeInt(s); p.writeInt(m); }); }
        @Override public void setAudioKeepalive(boolean e) { transactVoid(WayshimHostBridge.TX_SET_AUDIO_KEEPALIVE, false, p -> p.writeInt(e ? 1 : 0)); }
    }

    // ---- native handle lifecycle + handle-taking entry points ----

    private static native long nativeCreate();
    private static native void nativeDestroy(long handle);
    private static native void nativeSetFocused(long handle, boolean focused);

    private static native void nativeConfigure(long handle, String socketPath, boolean useRoot,
                                               String helperPath, String bridgePath,
                                               boolean topAppEnable, String topAppPath,
                                               String topAppStops,
                                               boolean hdrEnabled, boolean hdr10Supported);

    private static native void nativeStart(long handle, Surface surface,
                                           SurfaceControl surfaceControl,
                                           Object clipboardTarget,
                                           Object activityTarget);
    private static native void nativeStop(long handle);
    private static native void nativeDetachSurface(long handle);
    private static native void nativeSetActivityTarget(long handle, Object activityTarget);
    private static native void nativeSetStateTarget(long handle, Runnable stateTarget);
    private static native void nativeDisconnectClient(long handle);
    private static native int nativeGetClientPid(long handle);
    private static native void nativeSetCustomResolution(long handle, int width, int height);
    private static native void nativeSetDisplayScale(long handle, int scale120);
    private static native void nativeSetScreenSize(long handle, int width, int height);
    private static native void nativeSendTouch(long handle, int action, float x, float y, int pointerId);
    private static native void nativeSendTouchFrame(long handle);
    private static native void nativeSendKey(long handle, int action, int keycode);
    private static native void nativeSendMouseMotion(long handle, float x, float y, float dx, float dy);
    private static native void nativeSendMouseButton(long handle, int button, boolean pressed);
    private static native void nativeSendMouseScroll(long handle, int axis, float value);
    private static native void nativeSendTabletSample(long handle, int toolId, int toolType,
                                                       int capabilities, int deviceId,
                                                       float x, float y, float pressure,
                                                       float tiltX, float tiltY, float distance,
                                                       int flags, int buttons, long timeMsec);
    private static native void nativeSetRefreshRate(long handle, float hz);
    private static native void nativeSendClipboard(long handle, byte[] data);
    private static native void nativeSendTextInput(long handle, byte[] data);
    private static native void nativeSetMicEnabled(long handle, boolean enabled);
    private static native void nativeSetAudioLatency(long handle, int speakerMs, int micMs);
    private static native void nativeSetAudioKeepalive(long handle, boolean enabled);
}
