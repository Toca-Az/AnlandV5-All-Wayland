package com.wayshim.consumer;

import org.junit.Test;

import java.util.Arrays;

import static org.junit.Assert.assertArrayEquals;
import static org.junit.Assert.assertNull;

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
        assertNull(assembler.accept(1L, WayshimHostBridge.MAX_CLIPBOARD_BYTES + 1, 0, new byte[]{1}));
        assertNull(assembler.accept(2L, 10, -1, new byte[]{1}));
        assertNull(assembler.accept(3L, 10, 8, new byte[]{1, 2, 3}));
        assertNull(assembler.accept(4L, 10, 0, null));
    }

    @Test
    public void chunkAssembler_clearDropsPendingTransfers() {
        WayshimHostBridge.ChunkAssembler assembler = new WayshimHostBridge.ChunkAssembler();
        assertNull(assembler.accept(7L, 10, 0, new byte[]{1, 2, 3, 4}));
        assembler.clear();
        assertNull(assembler.accept(7L, 10, 4, new byte[]{5, 6, 7, 8, 9, 10}));
    }
}
