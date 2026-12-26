package com.wayshim.consumer;

import android.os.IBinder;
import android.os.Parcel;
import android.view.Surface;
import android.view.SurfaceControl;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.Iterator;
import java.util.List;
import java.util.Map;

/**
 * Shared Binder transaction codes, Parcel helpers, and chunked payload
 * assembly between {@link WayshimHostClient} and {@link WayshimRootHost}.
 */
final class WayshimHostBridge {
    static final String HOST_DESCRIPTOR = "com.wayshim.consumer.IWayshimHost";
    static final String CLIENT_DESCRIPTOR = "com.wayshim.consumer.IWayshimClient";

    /** Inline Binder limit threshold; payloads above this use chunked transactions. */
    static final int CLIP_CHUNK_THRESHOLD = 256 * 1024;
    static final int MAX_CLIPBOARD_BYTES = 4 * 1024 * 1024;

    // Host -> Client (App) callbacks
    static final int CB_STATE_RUN = IBinder.FIRST_CALL_TRANSACTION + 1;
    static final int CB_ON_FALLBACK = IBinder.FIRST_CALL_TRANSACTION + 2;
    static final int CB_ON_DISPLAY_ERROR = IBinder.FIRST_CALL_TRANSACTION + 3;
    static final int CB_SET_CONSUMER_VAR = IBinder.FIRST_CALL_TRANSACTION + 4;
    static final int CB_CLIP_LISTENING = IBinder.FIRST_CALL_TRANSACTION + 5;
    static final int CB_CLIP_UTF8 = IBinder.FIRST_CALL_TRANSACTION + 6;
    static final int CB_CLIP_UTF8_CHUNK = IBinder.FIRST_CALL_TRANSACTION + 7;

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
    static final int TX_SEND_CLIPBOARD_CHUNK = IBinder.FIRST_CALL_TRANSACTION + 28;
    static final int TX_SEND_TOUCH_BATCH = IBinder.FIRST_CALL_TRANSACTION + 29;
    static final int MAX_TOUCH_BATCH = 64;

    interface TouchBatchChunkConsumer {
        void accept(int offset, int count, boolean withFrame);
    }

    static void forEachTouchBatchChunk(int count, boolean withFrame,
                                       TouchBatchChunkConsumer consumer) {
        if (consumer == null || count <= 0) {
            return;
        }
        for (int offset = 0; offset < count; offset += MAX_TOUCH_BATCH) {
            int len = Math.min(MAX_TOUCH_BATCH, count - offset);
            boolean last = (offset + len) >= count;
            consumer.accept(offset, len, withFrame && last);
        }
    }

    private WayshimHostBridge() {}

    static final class ChunkAssembler {
        static final int MAX_PENDING_TRANSFERS = 4;
        private static final long TRANSFER_TTL_NS = 10_000_000_000L;

        private static final class Range {
            final int start;
            final int end;

            Range(int start, int end) {
                this.start = start;
                this.end = end;
            }
        }

        private static final class Partial {
            final byte[] data;
            final long createdAtNs;
            final List<Range> ranges = new ArrayList<>();
            int received;

            Partial(int totalLen, long nowNs) {
                this.data = new byte[totalLen];
                this.createdAtNs = nowNs;
            }

            boolean overlaps(int start, int end) {
                for (Range r : ranges) {
                    if (start < r.end && end > r.start) {
                        return true;
                    }
                }
                return false;
            }
        }

        private final Map<Long, Partial> pending = new HashMap<>();

        private void evictExpiredLocked(long nowNs) {
            Iterator<Map.Entry<Long, Partial>> it = pending.entrySet().iterator();
            while (it.hasNext()) {
                Partial p = it.next().getValue();
                if (nowNs - p.createdAtNs > TRANSFER_TTL_NS) {
                    it.remove();
                }
            }
        }

        private void evictOldestIfFullLocked() {
            while (pending.size() >= MAX_PENDING_TRANSFERS) {
                Long oldestKey = null;
                long oldestTime = Long.MAX_VALUE;
                for (Map.Entry<Long, Partial> e : pending.entrySet()) {
                    if (e.getValue().createdAtNs < oldestTime) {
                        oldestTime = e.getValue().createdAtNs;
                        oldestKey = e.getKey();
                    }
                }
                if (oldestKey == null) {
                    break;
                }
                pending.remove(oldestKey);
            }
        }

        synchronized byte[] accept(long transferId, int totalLen, int offset, byte[] chunk) {
            if (chunk == null || totalLen < 0 || totalLen > MAX_CLIPBOARD_BYTES
                    || offset < 0 || chunk.length > totalLen
                    || offset > totalLen - chunk.length
                    || (totalLen > 0 && chunk.length == 0)) {
                pending.remove(transferId);
                return null;
            }
            if (totalLen == 0) {
                pending.remove(transferId);
                return new byte[0];
            }
            long nowNs = System.nanoTime();
            evictExpiredLocked(nowNs);
            Partial p = pending.get(transferId);
            if (p == null || p.data.length != totalLen) {
                if (p == null) {
                    evictOldestIfFullLocked();
                }
                p = new Partial(totalLen, nowNs);
                pending.put(transferId, p);
            }
            int end = offset + chunk.length;
            if (p.overlaps(offset, end)) {
                pending.remove(transferId);
                return null;
            }
            System.arraycopy(chunk, 0, p.data, offset, chunk.length);
            p.ranges.add(new Range(offset, end));
            p.received += chunk.length;
            if (p.received == totalLen) {
                pending.remove(transferId);
                return p.data;
            }
            return null;
        }

        synchronized int pendingCount() {
            return pending.size();
        }

        synchronized void clear() {
            pending.clear();
        }
    }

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
