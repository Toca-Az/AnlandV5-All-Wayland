package com.wayshim.consumer;

import org.junit.Test;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

import static org.junit.Assert.assertArrayEquals;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertTrue;

public class TouchLedgerTest {
    private static final class BatchCall {
        final int[] actions;
        final float[] xs;
        final float[] ys;
        final int[] ids;
        final boolean withFrame;

        BatchCall(int[] actions, float[] xs, float[] ys, int[] ids, int count, boolean withFrame) {
            this.actions = Arrays.copyOf(actions, count);
            this.xs = Arrays.copyOf(xs, count);
            this.ys = Arrays.copyOf(ys, count);
            this.ids = Arrays.copyOf(ids, count);
            this.withFrame = withFrame;
        }
    }

    private static final class RecordingSender implements TouchLedger.Sender {
        final List<BatchCall> batches = new ArrayList<>();
        int singleTouchCalls = 0;
        int singleFrameCalls = 0;

        @Override
        public void touch(int action, int id, float x, float y) {
            singleTouchCalls++;
        }

        @Override
        public void frame() {
            singleFrameCalls++;
        }

        @Override
        public void touchBatch(int[] actions, float[] xs, float[] ys, int[] ids,
                               int count, boolean withFrame) {
            batches.add(new BatchCall(actions, xs, ys, ids, count, withFrame));
        }
    }

    @Test
    public void multiFingerMove_flushesInSingleBatchWithFrame() {
        RecordingSender sender = new RecordingSender();
        TouchLedger ledger = new TouchLedger(sender);

        ledger.send(0, 1, 10f, 20f);
        ledger.send(0, 2, 30f, 40f);
        ledger.frame();

        ledger.send(2, 1, 15f, 25f);
        ledger.send(2, 2, 35f, 45f);
        ledger.frame();

        assertEquals(0, sender.singleTouchCalls);
        assertEquals(0, sender.singleFrameCalls);
        assertEquals(2, sender.batches.size());

        BatchCall moveBatch = sender.batches.get(1);
        assertTrue(moveBatch.withFrame);
        assertArrayEquals(new int[]{2, 2}, moveBatch.actions);
        assertArrayEquals(new int[]{1, 2}, moveBatch.ids);
        assertArrayEquals(new float[]{15f, 35f}, moveBatch.xs, 0.001f);
        assertArrayEquals(new float[]{25f, 45f}, moveBatch.ys, 0.001f);
    }

    @Test
    public void duplicateDown_flushesSyntheticUpFrameBeforeNewDown() {
        RecordingSender sender = new RecordingSender();
        TouchLedger ledger = new TouchLedger(sender);

        ledger.send(0, 7, 100f, 200f);
        ledger.frame();
        sender.batches.clear();

        ledger.send(0, 7, 300f, 400f);
        ledger.frame();

        assertEquals(2, sender.batches.size());

        BatchCall upBatch = sender.batches.get(0);
        assertTrue(upBatch.withFrame);
        assertArrayEquals(new int[]{1}, upBatch.actions);
        assertArrayEquals(new int[]{7}, upBatch.ids);
        assertArrayEquals(new float[]{100f}, upBatch.xs, 0.001f);
        assertArrayEquals(new float[]{200f}, upBatch.ys, 0.001f);

        BatchCall downBatch = sender.batches.get(1);
        assertTrue(downBatch.withFrame);
        assertArrayEquals(new int[]{0}, downBatch.actions);
        assertArrayEquals(new int[]{7}, downBatch.ids);
        assertArrayEquals(new float[]{300f}, downBatch.xs, 0.001f);
        assertArrayEquals(new float[]{400f}, downBatch.ys, 0.001f);
    }

    @Test
    public void releaseAll_batchesAllHeldContactsInOneFrame() {
        RecordingSender sender = new RecordingSender();
        TouchLedger ledger = new TouchLedger(sender);

        ledger.send(0, 3, 10f, 11f);
        ledger.send(0, 4, 20f, 21f);
        ledger.send(0, 5, 30f, 31f);
        ledger.frame();
        sender.batches.clear();

        ledger.releaseAll();
        assertEquals(1, sender.batches.size());
        BatchCall release = sender.batches.get(0);
        assertTrue(release.withFrame);
        assertArrayEquals(new int[]{1, 1, 1}, release.actions);
        assertArrayEquals(new int[]{3, 4, 5}, release.ids);
        assertArrayEquals(new float[]{10f, 20f, 30f}, release.xs, 0.001f);
        assertArrayEquals(new float[]{11f, 21f, 31f}, release.ys, 0.001f);
    }

    @Test
    public void lateMoveOrUpWithoutDown_emitsNothing() {
        RecordingSender sender = new RecordingSender();
        TouchLedger ledger = new TouchLedger(sender);

        ledger.send(2, 9, 50f, 60f);
        ledger.send(1, 9, 50f, 60f);
        ledger.frame();

        assertEquals(0, sender.batches.size());
        assertEquals(0, sender.singleTouchCalls);
        assertEquals(0, sender.singleFrameCalls);
    }
}
