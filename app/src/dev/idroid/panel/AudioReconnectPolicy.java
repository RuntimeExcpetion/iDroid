// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/**
 * Reconnect backoff and log-rate-limiting policy for {@link AudioLink}.
 *
 * <p>Keeps fast retries through a normal guest boot window, then backs off to a slower cadence and
 * suppresses repeated stack traces so a stopped guest cannot flood Android's logcat ring buffer.
 * Clean disconnects do not advance the failure log counter, so the first real error after a clean
 * EOF is still logged with full detail.
 */
final class AudioReconnectPolicy {
    /** Fast retry count (~30 s at 500 ms max) covering slow cold boots before idle backoff. */
    static final int FAST_ATTEMPTS = 60;
    static final long FAST_MAX_DELAY_MS = 500L;
    static final long IDLE_DELAY_MS = 2500L;
    static final int LOG_EVERY_FAILURES = 20;

    enum LogLevel {
        NONE,
        SUMMARY,
        FULL
    }

    private int retryAttempt;
    private int failureCount;

    /** Called only after header validation and AudioTrack initialization succeed. */
    void onSessionReady() {
        retryAttempt = 0;
        failureCount = 0;
    }

    /** Records a reconnect exception and returns how verbosely it should be logged. */
    LogLevel recordFailure() {
        int current = failureCount++;
        if (current == 0) return LogLevel.FULL;
        return current % LOG_EVERY_FAILURES == 0 ? LogLevel.SUMMARY : LogLevel.NONE;
    }

    /** Number of consecutive failures recorded since the last healthy session. */
    int failureCount() {
        return failureCount;
    }

    /** Delay in milliseconds before the next reconnect attempt. */
    long nextDelayMs() {
        int current = retryAttempt++;
        return delayForAttempt(current);
    }

    static long delayForAttempt(int attempt) {
        if (attempt < FAST_ATTEMPTS) return BootWait.retryDelayMs(attempt, FAST_MAX_DELAY_MS);
        return IDLE_DELAY_MS;
    }
}
