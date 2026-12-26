package com.wayshim.consumer;

import android.os.IBinder;
import android.os.Parcel;
import android.view.Surface;
import android.view.SurfaceControl;

/**
 * Shared Binder transaction codes and Parcel helpers between {@link WayshimHostClient}
 * (running inside the Android app) and {@link WayshimRootHost} (running via
 * {@code su} + {@code app_process}).
 */
final class WayshimHostBridge {
    static final String HOST_DESCRIPTOR = "com.wayshim.consumer.IWayshimHost";
    static final String CLIENT_DESCRIPTOR = "com.wayshim.consumer.IWayshimClient";

    // Host -> Client (App) callbacks
    static final int CB_STATE_RUN = IBinder.FIRST_CALL_TRANSACTION + 1;
    static final int CB_ON_FALLBACK = IBinder.FIRST_CALL_TRANSACTION + 2;
    static final int CB_ON_DISPLAY_ERROR = IBinder.FIRST_CALL_TRANSACTION + 3;
    static final int CB_SET_CONSUMER_VAR = IBinder.FIRST_CALL_TRANSACTION + 4;
    static final int CB_CLIP_LISTENING = IBinder.FIRST_CALL_TRANSACTION + 5;
    static final int CB_CLIP_UTF8 = IBinder.FIRST_CALL_TRANSACTION + 6;

    // Client (App) -> Host calls
    static final int TX_PING = IBinder.FIRST_CALL_TRANSACTION + 1;
    static final int TX_CREATE = IBinder.FIRST_CALL_TRANSACTION + 2;
    static final int TX_DESTROY = IBinder.FIRST_CALL_TRANSACTION + 3;
    static final int TX_CONFIGURE = IBinder.FIRST_CALL_TRANSACTION + 4;
    static final int TX_START = IBinder.FIRST_CALL_TRANSACTION + 5;
    static final int TX_STOP = IBinder.FIRST_CALL_TRANSACTION + 6;
    static final int TX_DETACH_SURFACE = IBinder.FIRST_CALL_TRANSACTION + 7;
    static final int TX_HAS_ACTIVITY_TARGET = IBinder.FIRST_CALL_TRANSACTION + 8;
    static final int TX_DISCONNECT_CLIENT = IBinder.FIRST_CALL_TRANSACTION + 9;
    static final int TX_GET_CLIENT_PID = IBinder.FIRST_CALL_TRANSACTION + 10;
    static final int TX_SET_FOCUSED = IBinder.FIRST_CALL_TRANSACTION + 11;
    static final int TX_SET_CUSTOM_RES = IBinder.FIRST_CALL_TRANSACTION + 12;
    static final int TX_SET_DISPLAY_SCALE = IBinder.FIRST_CALL_TRANSACTION + 13;
    static final int TX_SET_SCREEN_SIZE = IBinder.FIRST_CALL_TRANSACTION + 14;
    static final int TX_SEND_TOUCH = IBinder.FIRST_CALL_TRANSACTION + 15;
    static final int TX_SEND_TOUCH_FRAME = IBinder.FIRST_CALL_TRANSACTION + 16;
    static final int TX_SEND_KEY = IBinder.FIRST_CALL_TRANSACTION + 17;
    static final int TX_SEND_MOUSE_MOTION = IBinder.FIRST_CALL_TRANSACTION + 18;
    static final int TX_SEND_MOUSE_BUTTON = IBinder.FIRST_CALL_TRANSACTION + 19;
    static final int TX_SEND_MOUSE_SCROLL = IBinder.FIRST_CALL_TRANSACTION + 20;
    static final int TX_SEND_TABLET_SAMPLE = IBinder.FIRST_CALL_TRANSACTION + 21;
    static final int TX_SET_REFRESH_RATE = IBinder.FIRST_CALL_TRANSACTION + 22;
    static final int TX_SEND_CLIPBOARD = IBinder.FIRST_CALL_TRANSACTION + 23;
    static final int TX_SEND_TEXT_INPUT = IBinder.FIRST_CALL_TRANSACTION + 24;
    static final int TX_SET_MIC_ENABLED = IBinder.FIRST_CALL_TRANSACTION + 25;
    static final int TX_SET_AUDIO_LATENCY = IBinder.FIRST_CALL_TRANSACTION + 26;
    static final int TX_SET_AUDIO_KEEPALIVE = IBinder.FIRST_CALL_TRANSACTION + 27;

    private WayshimHostBridge() {}

    static void writeSurface(Parcel data, Surface surface) {
        if (surface != null) {
            data.writeInt(1);
            surface.writeToParcel(data, 0);
        } else {
            data.writeInt(0);
        }
    }

    static Surface readSurface(Parcel data) {
        if (data.readInt() == 0) {
            return null;
        }
        return Surface.CREATOR.createFromParcel(data);
    }

    static void writeSurfaceControl(Parcel data, SurfaceControl sc) {
        if (sc != null) {
            data.writeInt(1);
            sc.writeToParcel(data, 0);
        } else {
            data.writeInt(0);
        }
    }

    static SurfaceControl readSurfaceControl(Parcel data) {
        if (data.readInt() == 0) {
            return null;
        }
        return SurfaceControl.CREATOR.createFromParcel(data);
    }
}
