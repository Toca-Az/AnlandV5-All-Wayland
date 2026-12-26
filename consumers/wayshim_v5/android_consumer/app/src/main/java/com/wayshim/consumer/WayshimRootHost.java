package com.wayshim.consumer;

import android.app.ActivityManager;
import android.content.AttributionSource;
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

    private final LongSparseArray<Native> sessions = new LongSparseArray<>();
    private long nextSessionId = 1L;
    private volatile IBinder clientBinder;
    private final int expectedClientUid;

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

    private synchronized Native getSession(long id) {
        return sessions.get(id);
    }

    private synchronized void shutdownAll() {
        for (int i = 0; i < sessions.size(); i++) {
            Native n = sessions.valueAt(i);
            if (n != null) {
                try {
                    n.stop();
                    n.destroy();
                } catch (Throwable ignored) {
                }
            }
        }
        sessions.clear();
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
            switch (code) {
                case WayshimHostBridge.TX_PING: {
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_CREATE: {
                    Native n = new Native();
                    long id;
                    synchronized (WayshimRootHost.this) {
                        id = nextSessionId++;
                        sessions.put(id, n);
                    }
                    n.setStateTarget(() -> sendCallbackVoid(id, WayshimHostBridge.CB_STATE_RUN));
                    reply.writeNoException();
                    reply.writeLong(id);
                    return true;
                }
                case WayshimHostBridge.TX_DESTROY: {
                    long id = data.readLong();
                    Native removed;
                    synchronized (WayshimRootHost.this) {
                        removed = sessions.get(id);
                        sessions.remove(id);
                    }
                    if (removed != null) {
                        removed.destroy();
                    }
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_CONFIGURE: {
                    long id = data.readLong();
                    String socketPath = data.readString();
                    boolean useRoot = data.readInt() != 0;
                    String helperPath = data.readString();
                    String bridgePath = data.readString();
                    boolean topAppEnable = data.readInt() != 0;
                    String topAppPath = data.readString();
                    String topAppStops = data.readString();
                    boolean hdrEnabled = data.readInt() != 0;
                    boolean hdr10Supported = data.readInt() != 0;
                    Native n = getSession(id);
                    if (n != null) {
                        n.configure(socketPath, useRoot, helperPath, bridgePath,
                                topAppEnable, topAppPath, topAppStops, hdrEnabled, hdr10Supported);
                    }
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_START: {
                    long id = data.readLong();
                    Surface surface = WayshimHostBridge.readSurface(data);
                    SurfaceControl sc = WayshimHostBridge.readSurfaceControl(data);
                    try {
                        boolean hasClip = data.readInt() != 0;
                        boolean hasAct = data.readInt() != 0;
                        Native n = getSession(id);
                        if (n != null) {
                            Object clipTarget = hasClip ? new RemoteClipboardTarget(id) : null;
                            Object actTarget = hasAct ? new RemoteActivityTarget(id) : null;
                            n.start(surface, sc, clipTarget, actTarget);
                        }
                    } finally {
                        if (surface != null) {
                            surface.release();
                        }
                        if (sc != null) {
                            sc.release();
                        }
                    }
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_STOP: {
                    long id = data.readLong();
                    Native n = getSession(id);
                    if (n != null) n.stop();
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_DETACH_SURFACE: {
                    long id = data.readLong();
                    Native n = getSession(id);
                    if (n != null) n.detachSurface();
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_HAS_ACTIVITY_TARGET: {
                    long id = data.readLong();
                    boolean hasAct = data.readInt() != 0;
                    Native n = getSession(id);
                    if (n != null) {
                        n.setActivityTarget(hasAct ? new RemoteActivityTarget(id) : null);
                    }
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_DISCONNECT_CLIENT: {
                    long id = data.readLong();
                    Native n = getSession(id);
                    if (n != null) n.disconnectClient();
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_GET_CLIENT_PID: {
                    long id = data.readLong();
                    Native n = getSession(id);
                    int pid = n != null ? n.getClientPid() : 0;
                    reply.writeNoException();
                    reply.writeInt(pid);
                    return true;
                }
                case WayshimHostBridge.TX_SET_FOCUSED: {
                    long id = data.readLong();
                    boolean focused = data.readInt() != 0;
                    Native n = getSession(id);
                    if (n != null) n.setFocused(focused);
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_SET_CUSTOM_RES: {
                    long id = data.readLong();
                    int w = data.readInt();
                    int h = data.readInt();
                    Native n = getSession(id);
                    if (n != null) n.setCustomResolution(w, h);
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_SET_DISPLAY_SCALE: {
                    long id = data.readLong();
                    int scale = data.readInt();
                    Native n = getSession(id);
                    if (n != null) n.setDisplayScale(scale);
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_SET_SCREEN_SIZE: {
                    long id = data.readLong();
                    int w = data.readInt();
                    int h = data.readInt();
                    Native n = getSession(id);
                    if (n != null) n.setScreenSize(w, h);
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_SEND_TOUCH: {
                    long id = data.readLong();
                    int action = data.readInt();
                    float x = data.readFloat();
                    float y = data.readFloat();
                    int pointerId = data.readInt();
                    Native n = getSession(id);
                    if (n != null) n.sendTouch(action, x, y, pointerId);
                    return true;
                }
                case WayshimHostBridge.TX_SEND_TOUCH_FRAME: {
                    long id = data.readLong();
                    Native n = getSession(id);
                    if (n != null) n.sendTouchFrame();
                    return true;
                }
                case WayshimHostBridge.TX_SEND_KEY: {
                    long id = data.readLong();
                    int action = data.readInt();
                    int keycode = data.readInt();
                    Native n = getSession(id);
                    if (n != null) n.sendKey(action, keycode);
                    return true;
                }
                case WayshimHostBridge.TX_SEND_MOUSE_MOTION: {
                    long id = data.readLong();
                    float x = data.readFloat();
                    float y = data.readFloat();
                    float dx = data.readFloat();
                    float dy = data.readFloat();
                    Native n = getSession(id);
                    if (n != null) n.sendMouseMotion(x, y, dx, dy);
                    return true;
                }
                case WayshimHostBridge.TX_SEND_MOUSE_BUTTON: {
                    long id = data.readLong();
                    int button = data.readInt();
                    boolean pressed = data.readInt() != 0;
                    Native n = getSession(id);
                    if (n != null) n.sendMouseButton(button, pressed);
                    return true;
                }
                case WayshimHostBridge.TX_SEND_MOUSE_SCROLL: {
                    long id = data.readLong();
                    int axis = data.readInt();
                    float value = data.readFloat();
                    Native n = getSession(id);
                    if (n != null) n.sendMouseScroll(axis, value);
                    return true;
                }
                case WayshimHostBridge.TX_SEND_TABLET_SAMPLE: {
                    long id = data.readLong();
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
                    Native n = getSession(id);
                    if (n != null) {
                        n.sendTabletSample(toolId, toolType, capabilities, deviceId,
                                x, y, pressure, tiltX, tiltY, distance, tflags, buttons, timeMsec);
                    }
                    return true;
                }
                case WayshimHostBridge.TX_SET_REFRESH_RATE: {
                    long id = data.readLong();
                    float hz = data.readFloat();
                    Native n = getSession(id);
                    if (n != null) n.setRefreshRate(hz);
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_SEND_CLIPBOARD: {
                    long id = data.readLong();
                    byte[] bytes = data.createByteArray();
                    Native n = getSession(id);
                    if (n != null) n.sendClipboard(bytes);
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_SEND_TEXT_INPUT: {
                    long id = data.readLong();
                    byte[] bytes = data.createByteArray();
                    Native n = getSession(id);
                    if (n != null) n.sendTextInput(bytes);
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_SET_MIC_ENABLED: {
                    long id = data.readLong();
                    boolean enabled = data.readInt() != 0;
                    Native n = getSession(id);
                    if (n != null) n.setMicEnabled(enabled);
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_SET_AUDIO_LATENCY: {
                    long id = data.readLong();
                    int spk = data.readInt();
                    int mic = data.readInt();
                    Native n = getSession(id);
                    if (n != null) n.setAudioLatency(spk, mic);
                    reply.writeNoException();
                    return true;
                }
                case WayshimHostBridge.TX_SET_AUDIO_KEEPALIVE: {
                    long id = data.readLong();
                    boolean enabled = data.readInt() != 0;
                    Native n = getSession(id);
                    if (n != null) n.setAudioKeepalive(enabled);
                    reply.writeNoException();
                    return true;
                }
                default:
                    return super.onTransact(code, data, reply, flags);
            }
        }
    }
}
