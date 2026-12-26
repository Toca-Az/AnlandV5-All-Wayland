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
 * is available, calls are transparently proxied over Binder to {@link WayshimRootHost}
 * so {@code libwayland_core.so} runs in the {@code su} domain and receives container
 * {@code SCM_RIGHTS} FDs without requiring any SELinux policy module.
 */
public final class Native {
    private static final String TAG = "WayshimNative";
    private static volatile boolean inHostProcess = false;
    private static volatile boolean rootHostEnabled = false;
    private static volatile Context appContext;

    private long handle;
    private IBinder hostBinder;
    private long remoteSessionId;

    static void markInHostProcess() {
        inHostProcess = true;
    }

    static void initHostContext(Context context, boolean enableRootHost) {
        appContext = context != null ? context.getApplicationContext() : null;
        rootHostEnabled = enableRootHost;
    }

    public Native() {
        if (!inHostProcess && rootHostEnabled && appContext != null) {
            IBinder binder = WayshimHostClient.getOrStart(appContext);
            if (binder != null) {
                long id = remoteCreate(binder);
                if (id > 0) {
                    this.hostBinder = binder;
                    this.remoteSessionId = id;
                    return;
                }
            }
        }
        handle = nativeCreate();
    }

    /** Release the native instance. Idempotent; the object is unusable afterwards. */
    public void destroy() {
        if (remoteSessionId != 0) {
            final long id = remoteSessionId;
            if (hostBinder != null && hostBinder.isBinderAlive()) {
                transactVoid(WayshimHostBridge.TX_DESTROY, false, p -> p.writeLong(id));
            }
            WayshimHostClient.removeTargets(id);
            remoteSessionId = 0;
            hostBinder = null;
            return;
        }
        if (handle != 0) {
            nativeDestroy(handle);
            handle = 0;
        }
    }

    // ---- instance API (delegates to remote host or local JNI) ----

    /** Full configure, including the foreground-scheduling (top-app) helper. */
    public void configure(String socketPath, boolean useRoot, String helperPath, String bridgePath,
                          boolean topAppEnable, String topAppPath,
                          String topAppStops, boolean hdrEnabled, boolean hdr10Supported) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_CONFIGURE, false, p -> {
                p.writeLong(remoteSessionId);
                p.writeString(socketPath);
                p.writeInt(useRoot ? 1 : 0);
                p.writeString(helperPath);
                p.writeString(bridgePath);
                p.writeInt(topAppEnable ? 1 : 0);
                p.writeString(topAppPath);
                p.writeString(topAppStops);
                p.writeInt(hdrEnabled ? 1 : 0);
                p.writeInt(hdr10Supported ? 1 : 0);
            });
            return;
        }
        nativeConfigure(handle, socketPath, useRoot, helperPath, bridgePath,
                        topAppEnable, topAppPath, topAppStops,
                        hdrEnabled, hdr10Supported);
    }

    public void start(Surface surface, SurfaceControl surfaceControl, Object clipboardTarget, Object activityTarget) {
        if (remoteSessionId != 0 && hostBinder != null) {
            WayshimHostClient.CallbackTargets targets = WayshimHostClient.getTargets(remoteSessionId);
            targets.clipboardTarget = clipboardTarget;
            targets.activityTarget = activityTarget;
            transactVoid(WayshimHostBridge.TX_START, false, p -> {
                p.writeLong(remoteSessionId);
                WayshimHostBridge.writeSurface(p, surface);
                WayshimHostBridge.writeSurfaceControl(p, surfaceControl);
                p.writeInt(clipboardTarget != null ? 1 : 0);
                p.writeInt(activityTarget != null ? 1 : 0);
            });
            return;
        }
        nativeStart(handle, surface, surfaceControl, clipboardTarget, activityTarget);
    }

    public void stop() {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_STOP, false, p -> p.writeLong(remoteSessionId));
            return;
        }
        nativeStop(handle);
    }

    public void detachSurface() {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_DETACH_SURFACE, false, p -> p.writeLong(remoteSessionId));
            return;
        }
        if (handle != 0) nativeDetachSurface(handle);
    }

    public void setActivityTarget(Object activityTarget) {
        if (remoteSessionId != 0 && hostBinder != null) {
            WayshimHostClient.getTargets(remoteSessionId).activityTarget = activityTarget;
            transactVoid(WayshimHostBridge.TX_HAS_ACTIVITY_TARGET, false, p -> {
                p.writeLong(remoteSessionId);
                p.writeInt(activityTarget != null ? 1 : 0);
            });
            return;
        }
        if (handle != 0) nativeSetActivityTarget(handle, activityTarget);
    }

    public void setStateTarget(Runnable stateTarget) {
        if (remoteSessionId != 0 && hostBinder != null) {
            WayshimHostClient.getTargets(remoteSessionId).stateTarget = stateTarget;
            return;
        }
        if (handle != 0) nativeSetStateTarget(handle, stateTarget);
    }

    public void disconnectClient() {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_DISCONNECT_CLIENT, false, p -> p.writeLong(remoteSessionId));
            return;
        }
        if (handle != 0) nativeDisconnectClient(handle);
    }

    public int getClientPid() {
        if (remoteSessionId != 0 && hostBinder != null) {
            return transactInt(WayshimHostBridge.TX_GET_CLIENT_PID, p -> p.writeLong(remoteSessionId), 0);
        }
        return handle != 0 ? nativeGetClientPid(handle) : 0;
    }

    /** Mark this instance focused: its camera client receives real frames, others blank. */
    public void setFocused(boolean focused) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SET_FOCUSED, false, p -> {
                p.writeLong(remoteSessionId);
                p.writeInt(focused ? 1 : 0);
            });
            return;
        }
        nativeSetFocused(handle, focused);
    }

    public void setCustomResolution(int width, int height) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SET_CUSTOM_RES, false, p -> {
                p.writeLong(remoteSessionId);
                p.writeInt(width);
                p.writeInt(height);
            });
            return;
        }
        nativeSetCustomResolution(handle, width, height);
    }

    public void setDisplayScale(int scale120) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SET_DISPLAY_SCALE, false, p -> {
                p.writeLong(remoteSessionId);
                p.writeInt(scale120);
            });
            return;
        }
        nativeSetDisplayScale(handle, scale120);
    }

    public void setScreenSize(int width, int height) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SET_SCREEN_SIZE, false, p -> {
                p.writeLong(remoteSessionId);
                p.writeInt(width);
                p.writeInt(height);
            });
            return;
        }
        nativeSetScreenSize(handle, width, height);
    }

    public void sendTouch(int action, float x, float y, int pointerId) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SEND_TOUCH, true, p -> {
                p.writeLong(remoteSessionId);
                p.writeInt(action);
                p.writeFloat(x);
                p.writeFloat(y);
                p.writeInt(pointerId);
            });
            return;
        }
        nativeSendTouch(handle, action, x, y, pointerId);
    }

    public void sendTouchFrame() {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SEND_TOUCH_FRAME, true, p -> p.writeLong(remoteSessionId));
            return;
        }
        nativeSendTouchFrame(handle);
    }

    public void sendKey(int action, int keycode) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SEND_KEY, true, p -> {
                p.writeLong(remoteSessionId);
                p.writeInt(action);
                p.writeInt(keycode);
            });
            return;
        }
        nativeSendKey(handle, action, keycode);
    }

    public void sendMouseMotion(float x, float y, float dx, float dy) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SEND_MOUSE_MOTION, true, p -> {
                p.writeLong(remoteSessionId);
                p.writeFloat(x);
                p.writeFloat(y);
                p.writeFloat(dx);
                p.writeFloat(dy);
            });
            return;
        }
        nativeSendMouseMotion(handle, x, y, dx, dy);
    }

    public void sendMouseButton(int button, boolean pressed) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SEND_MOUSE_BUTTON, true, p -> {
                p.writeLong(remoteSessionId);
                p.writeInt(button);
                p.writeInt(pressed ? 1 : 0);
            });
            return;
        }
        nativeSendMouseButton(handle, button, pressed);
    }

    public void sendMouseScroll(int axis, float value) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SEND_MOUSE_SCROLL, true, p -> {
                p.writeLong(remoteSessionId);
                p.writeInt(axis);
                p.writeFloat(value);
            });
            return;
        }
        nativeSendMouseScroll(handle, axis, value);
    }

    public void sendTabletSample(int toolId, int toolType, int capabilities, int deviceId,
                                 float x, float y, float pressure, float tiltX, float tiltY,
                                 float distance, int flags, int buttons, long timeMsec) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SEND_TABLET_SAMPLE, true, p -> {
                p.writeLong(remoteSessionId);
                p.writeInt(toolId);
                p.writeInt(toolType);
                p.writeInt(capabilities);
                p.writeInt(deviceId);
                p.writeFloat(x);
                p.writeFloat(y);
                p.writeFloat(pressure);
                p.writeFloat(tiltX);
                p.writeFloat(tiltY);
                p.writeFloat(distance);
                p.writeInt(flags);
                p.writeInt(buttons);
                p.writeLong(timeMsec);
            });
            return;
        }
        nativeSendTabletSample(handle, toolId, toolType, capabilities, deviceId,
                x, y, pressure, tiltX, tiltY, distance, flags, buttons, timeMsec);
    }

    public void setRefreshRate(float hz) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SET_REFRESH_RATE, false, p -> {
                p.writeLong(remoteSessionId);
                p.writeFloat(hz);
            });
            return;
        }
        nativeSetRefreshRate(handle, hz);
    }

    public void sendClipboard(byte[] data) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SEND_CLIPBOARD, false, p -> {
                p.writeLong(remoteSessionId);
                p.writeByteArray(data);
            });
            return;
        }
        nativeSendClipboard(handle, data);
    }

    public void sendTextInput(byte[] data) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SEND_TEXT_INPUT, false, p -> {
                p.writeLong(remoteSessionId);
                p.writeByteArray(data);
            });
            return;
        }
        nativeSendTextInput(handle, data);
    }

    public void setMicEnabled(boolean enabled) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SET_MIC_ENABLED, false, p -> {
                p.writeLong(remoteSessionId);
                p.writeInt(enabled ? 1 : 0);
            });
            return;
        }
        nativeSetMicEnabled(handle, enabled);
    }

    public void setAudioLatency(int speakerMs, int micMs) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SET_AUDIO_LATENCY, false, p -> {
                p.writeLong(remoteSessionId);
                p.writeInt(speakerMs);
                p.writeInt(micMs);
            });
            return;
        }
        nativeSetAudioLatency(handle, speakerMs, micMs);
    }

    public void setAudioKeepalive(boolean enabled) {
        if (remoteSessionId != 0 && hostBinder != null) {
            transactVoid(WayshimHostBridge.TX_SET_AUDIO_KEEPALIVE, false, p -> {
                p.writeLong(remoteSessionId);
                p.writeInt(enabled ? 1 : 0);
            });
            return;
        }
        nativeSetAudioKeepalive(handle, enabled);
    }

    // ---- Binder helpers ----

    private interface ParcelWriter {
        void write(Parcel p);
    }

    private static long remoteCreate(IBinder binder) {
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

    private void transactVoid(int code, boolean oneway, ParcelWriter writer) {
        IBinder binder = hostBinder;
        if (binder == null) return;
        Parcel data = Parcel.obtain();
        Parcel reply = oneway ? null : Parcel.obtain();
        try {
            data.writeInterfaceToken(WayshimHostBridge.HOST_DESCRIPTOR);
            writer.write(data);
            binder.transact(code, data, reply, oneway ? IBinder.FLAG_ONEWAY : 0);
            if (reply != null) {
                reply.readException();
            }
        } catch (RemoteException e) {
            Log.w(TAG, "Remote call failed code=" + code, e);
        } finally {
            data.recycle();
            if (reply != null) reply.recycle();
        }
    }

    private int transactInt(int code, ParcelWriter writer, int fallback) {
        IBinder binder = hostBinder;
        if (binder == null) return fallback;
        Parcel data = Parcel.obtain();
        Parcel reply = Parcel.obtain();
        try {
            data.writeInterfaceToken(WayshimHostBridge.HOST_DESCRIPTOR);
            writer.write(data);
            binder.transact(code, data, reply, 0);
            reply.readException();
            return reply.readInt();
        } catch (RemoteException e) {
            Log.w(TAG, "Remote int call failed code=" + code, e);
            return fallback;
        } finally {
            data.recycle();
            reply.recycle();
        }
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
