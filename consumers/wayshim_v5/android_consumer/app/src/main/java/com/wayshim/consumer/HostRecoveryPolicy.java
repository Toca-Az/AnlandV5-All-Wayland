package com.wayshim.consumer;

/**
 * Pure exponential-backoff and LocalTransport fallback policy for repeated
 * {@link WayshimRootHost} deaths within a rolling crash window.
 */
final class HostRecoveryPolicy {
    static final long CRASH_WINDOW_MS = 60_000L;
    static final long INITIAL_BACKOFF_MS = 1_000L;
    static final long MAX_BACKOFF_MS = 16_000L;
    static final int MAX_CONSECUTIVE_ROOT_DEATHS = 3;

    private int consecutiveDeaths = 0;
    private long lastDeathElapsedMs = 0L;
    private boolean fallbackToLocal = false;

    synchronized long recordHostDeath(long nowElapsedMs) {
        if (lastDeathElapsedMs == 0L || (nowElapsedMs - lastDeathElapsedMs) > CRASH_WINDOW_MS) {
            consecutiveDeaths = 0;
            fallbackToLocal = false;
        }
        consecutiveDeaths++;
        lastDeathElapsedMs = nowElapsedMs;
        if (consecutiveDeaths >= MAX_CONSECUTIVE_ROOT_DEATHS) {
            fallbackToLocal = true;
        }
        int shift = Math.min(consecutiveDeaths - 1, 4);
        return Math.min(MAX_BACKOFF_MS, INITIAL_BACKOFF_MS << shift);
    }

    synchronized boolean shouldFallbackToLocal() {
        return fallbackToLocal;
    }

    synchronized int consecutiveDeaths() {
        return consecutiveDeaths;
    }

    synchronized void reset() {
        consecutiveDeaths = 0;
        lastDeathElapsedMs = 0L;
        fallbackToLocal = false;
    }
}
