package com.wayshim.consumer;

import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.Map;

/** Contacts actually forwarded to the desktop, including their last coordinates. */
final class TouchLedger {
    interface Sender {
        void touch(int action, int id, float x, float y);
        void frame();

        default void touchBatch(int[] actions, float[] xs, float[] ys, int[] ids,
                                int count, boolean withFrame) {
            for (int i = 0; i < count; i++) {
                touch(actions[i], ids[i], xs[i], ys[i]);
            }
            if (withFrame) {
                frame();
            }
        }
    }

    private final Sender sender;
    private final Map<Integer, float[]> held = new LinkedHashMap<>();
    private int[] batchActions = new int[16];
    private float[] batchXs = new float[16];
    private float[] batchYs = new float[16];
    private int[] batchIds = new int[16];
    private int batchCount = 0;

    TouchLedger(Sender sender) {
        this.sender = sender;
    }

    private void enqueue(int action, int id, float x, float y) {
        if (batchCount == batchActions.length) {
            int newCap = batchActions.length * 2;
            batchActions = Arrays.copyOf(batchActions, newCap);
            batchXs = Arrays.copyOf(batchXs, newCap);
            batchYs = Arrays.copyOf(batchYs, newCap);
            batchIds = Arrays.copyOf(batchIds, newCap);
        }
        int i = batchCount++;
        batchActions[i] = action;
        batchXs[i] = x;
        batchYs[i] = y;
        batchIds[i] = id;
    }

    void send(int action, int id, float x, float y) {
        float[] previous = held.get(id);
        if (action == 0) {
            if (previous != null) {
                enqueue(1, id, previous[0], previous[1]);
                frame();
            }
            held.put(id, new float[] {x, y});
        } else {
            // A late Android MOVE/UP after a grab or focus change has no DOWN
            // in this stream and must not recreate or release another contact.
            if (previous == null)
                return;
            if (action == 1)
                held.remove(id);
            else {
                previous[0] = x;
                previous[1] = y;
            }
        }
        enqueue(action, id, x, y);
    }

    void frame() {
        if (batchCount == 0) {
            return;
        }
        int count = batchCount;
        batchCount = 0;
        sender.touchBatch(batchActions, batchXs, batchYs, batchIds, count, true);
    }

    void releaseAll() {
        for (Map.Entry<Integer, float[]> entry : held.entrySet()) {
            float[] position = entry.getValue();
            enqueue(1, entry.getKey(), position[0], position[1]);
        }
        held.clear();
        frame();
    }
}
