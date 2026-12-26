package com.wayshim.consumer;

import org.junit.Test;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

import static org.junit.Assert.assertArrayEquals;
import static org.junit.Assert.assertEquals;
import static org.junit.Assert.assertFalse;
import static org.junit.Assert.assertNotNull;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertSame;
import static org.junit.Assert.assertTrue;

public class WayshimHostBridgeTest {
    @Test
    public void chunkAssembler_reassemblesMultiChunkPayload() {
        WayshimHostBridge.ChunkAssembler assembler = new WayshimHostBridge.ChunkAssembler();
        byte[] expected = new byte[600 * 1024];
        for (int i = 0; i < expected.length; i++) {
            expected[i] = (byte) (i * 31);
        }

        int chunkSize = WayshimHostBridge.CLIP_CHUNK_THRESHOLD;
        byte[] assembled = null;
        for (int offset = 0; offset < expected.length; offset += chunkSize) {
            int len = Math.min(chunkSize, expected.length - offset);
            byte[] slice = Arrays.copyOfRange(expected, offset, offset + len);
            assembled = assembler.accept(42L, expected.length, offset, slice);
            if (offset + len < expected.length) {
                assertNull(assembled);
            }
        }
        assertArrayEquals(expected, assembled);
    }

    @Test
    public void chunkAssembler_rejectsOversizedOrOutOfBoundsChunks() {
        WayshimHostBridge.ChunkAssembler assembler = new WayshimHostBridge.ChunkAssembler();
        assertEquals(4 * 1024 * 1024, WayshimHostBridge.MAX_CLIPBOARD_BYTES);
        assertNull(assembler.accept(1L, WayshimHostBridge.MAX_CLIPBOARD_BYTES + 1, 0, new byte[]{1}));
        assertNull(assembler.accept(2L, 10, -1, new byte[]{1}));
        assertNull(assembler.accept(3L, 10, 8, new byte[]{1, 2, 3}));
        assertNull(assembler.accept(4L, 10, 0, null));
        assertNull(assembler.accept(5L, 10, Integer.MAX_VALUE, new byte[]{1, 2, 3, 4}));
        assertNull(assembler.accept(6L, 10, 0, new byte[0]));
    }

    @Test
    public void chunkAssembler_rejectsDuplicateOrOverlappingChunks() {
        WayshimHostBridge.ChunkAssembler assembler = new WayshimHostBridge.ChunkAssembler();
        assertNull(assembler.accept(10L, 10, 0, new byte[]{1, 2, 3, 4, 5}));
        assertNull(assembler.accept(10L, 10, 0, new byte[]{1, 2, 3, 4, 5}));
        assertEquals(0, assembler.pendingCount());

        assertNull(assembler.accept(11L, 10, 0, new byte[]{1, 2, 3, 4, 5, 6}));
        assertNull(assembler.accept(11L, 10, 5, new byte[]{7, 8, 9, 10}));
        assertEquals(0, assembler.pendingCount());
    }

    @Test
    public void chunkAssembler_capsPendingTransfers() {
        WayshimHostBridge.ChunkAssembler assembler = new WayshimHostBridge.ChunkAssembler();
        for (long id = 1; id <= WayshimHostBridge.ChunkAssembler.MAX_PENDING_TRANSFERS + 2; id++) {
            assertNull(assembler.accept(id, 10, 0, new byte[]{1, 2}));
        }
        assertEquals(WayshimHostBridge.ChunkAssembler.MAX_PENDING_TRANSFERS, assembler.pendingCount());
    }

    @Test
    public void chunkAssembler_clearDropsPendingTransfers() {
        WayshimHostBridge.ChunkAssembler assembler = new WayshimHostBridge.ChunkAssembler();
        assertNull(assembler.accept(7L, 10, 0, new byte[]{1, 2, 3, 4}));
        assembler.clear();
        assertNull(assembler.accept(7L, 10, 4, new byte[]{5, 6, 7, 8, 9, 10}));
    }

    @Test
    public void hostClient_generationIsolatesSessionIds() {
        WayshimHostClient.CallbackTargets gen1 = WayshimHostClient.getTargets(1L, 1L);
        WayshimHostClient.CallbackTargets gen2 = WayshimHostClient.getTargets(2L, 1L);
        assertNotNull(gen1);
        assertNotNull(gen2);
        WayshimHostClient.removeTargets(1L, 1L);
        assertNull(WayshimHostClient.findTargets(1L, 1L));
        assertSame(gen2, WayshimHostClient.findTargets(2L, 1L));
        WayshimHostClient.clearGenerationTargets(2L);
        assertNull(WayshimHostClient.findTargets(2L, 1L));
    }

    @Test
    public void touchBatchChunking_splitsAboveLimitAndSetsFrameOnlyOnLast() {
        int[] cases = {0, 1, 64, 65, 130};
        for (int total : cases) {
            List<int[]> chunks = new ArrayList<>();
            WayshimHostBridge.forEachTouchBatchChunk(total, true, (offset, len, withFrame) ->
                    chunks.add(new int[]{offset, len, withFrame ? 1 : 0}));
            if (total == 0) {
                assertEquals(0, chunks.size());
                continue;
            }
            int expectedChunks = (total + WayshimHostBridge.MAX_TOUCH_BATCH - 1)
                    / WayshimHostBridge.MAX_TOUCH_BATCH;
            assertEquals("total=" + total, expectedChunks, chunks.size());
            int seen = 0;
            for (int i = 0; i < chunks.size(); i++) {
                int[] c = chunks.get(i);
                assertEquals(seen, c[0]);
                assertTrue(c[1] > 0 && c[1] <= WayshimHostBridge.MAX_TOUCH_BATCH);
                boolean isLast = (i == chunks.size() - 1);
                assertEquals(isLast ? 1 : 0, c[2]);
                seen += c[1];
            }
            assertEquals(total, seen);
        }

        List<Integer> noFrameFlags = new ArrayList<>();
        WayshimHostBridge.forEachTouchBatchChunk(130, false, (offset, len, withFrame) ->
                noFrameFlags.add(withFrame ? 1 : 0));
        assertEquals(Arrays.asList(0, 0, 0), noFrameFlags);
    }

    @Test
    public void hostRecoveryPolicy_backoffFallbackAndWindowReset() {
        HostRecoveryPolicy policy = new HostRecoveryPolicy();
        assertFalse(policy.shouldFallbackToLocal());
        assertEquals(0, policy.consecutiveDeaths());

        assertEquals(1_000L, policy.recordHostDeath(1_000L));
        assertEquals(1, policy.consecutiveDeaths());
        assertFalse(policy.shouldFallbackToLocal());

        assertEquals(2_000L, policy.recordHostDeath(5_000L));
        assertEquals(2, policy.consecutiveDeaths());
        assertFalse(policy.shouldFallbackToLocal());

        assertEquals(4_000L, policy.recordHostDeath(10_000L));
        assertEquals(3, policy.consecutiveDeaths());
        assertTrue(policy.shouldFallbackToLocal());

        // Quiet period beyond crash window resets count and fallback flag.
        assertEquals(1_000L, policy.recordHostDeath(10_000L + HostRecoveryPolicy.CRASH_WINDOW_MS + 1L));
        assertEquals(1, policy.consecutiveDeaths());
        assertFalse(policy.shouldFallbackToLocal());

        policy.reset();
        assertEquals(0, policy.consecutiveDeaths());
        assertFalse(policy.shouldFallbackToLocal());
    }
}
