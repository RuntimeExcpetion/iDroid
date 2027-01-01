// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;
import android.os.FileObserver;
import android.os.Handler;
import android.os.Looper;

import java.io.BufferedReader;
import java.io.Closeable;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;

/** Wake only the visible watch panel, including PiP. No Android alarm or wake lock. */
final class WatchTimerWake {
    private static final String DOMAIN = "com.apple.mobiletimerd.plist";
    private static final int GENERIC_DESKTOP = 1, SYSTEM_WAKE_UP = 0x83;
    private static final long CHECK_TIMEOUT_MS = 2000;
    private static final long REAP_TIMEOUT_MS = 500;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private final FileObserver observer;
    private final PanelView panel;
    private final PanelLink link;
    private long last = System.currentTimeMillis();
    private boolean stopped;

    @SuppressWarnings("deprecation")
    WatchTimerWake(Context c, PanelView panel, PanelLink link) {
        this.panel = panel;
        this.link = link;
        File dir = new File(Device.WATCH.home(c), "root/private/var/mobile/Library/Preferences");
        File file = new File(dir, DOMAIN);
        File tool = new File(c.getApplicationInfo().nativeLibraryDir, "libfwprep.so");
        Runnable read = () -> {
            if (!stopped) worker.execute(() -> check(tool, file));
        };
        observer = new FileObserver(dir.getPath(), FileObserver.MOVED_TO | FileObserver.CLOSE_WRITE) {
            @Override public void onEvent(int event, String name) {
                if (!DOMAIN.equals(name)) return;
                main.removeCallbacks(read);
                main.postDelayed(read, 100);
            }
        };
        observer.startWatching();
    }

    void stop() {
        stopped = true;
        observer.stopWatching();
        main.removeCallbacksAndMessages(null);
        worker.shutdownNow();
    }

    static String[] command(File tool) {
        return Pin.wrap(tool.getPath(), "watch-timer");  // S20: off the M5 cores (#1961)
    }

    static String[] command(File tool, boolean pin) {
        return Pin.wrap(pin, tool.getPath(), "watch-timer");
    }

    private void check(File tool, File file) {
        Long fired = readFired(command(tool), file, CHECK_TIMEOUT_MS);
        if (fired != null) main.post(() -> wake(fired));
    }

    static Long readFired(String[] cmd, File file, long timeoutMs) {
        if (!file.isFile() || file.length() > 1024 * 1024) return null;
        Process process = null;
        try {
            process = new ProcessBuilder(cmd)
                    .redirectInput(file)
                    .redirectError(new File("/dev/null"))
                    .start();
            if (!process.waitFor(timeoutMs, TimeUnit.MILLISECONDS) || process.exitValue() != 0) return null;
            try (BufferedReader reader = new BufferedReader(
                    new InputStreamReader(process.getInputStream(), java.nio.charset.StandardCharsets.UTF_8))) {
                String value = reader.readLine();
                if (value == null) return null;
                return Long.parseLong(value);
            }
        } catch (IOException | NumberFormatException ignored) {
            // A preferences replacement can race the read.
            return null;
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
            return null;
        } finally {
            if (process != null) {
                closeQuietly(process.getInputStream());
                closeQuietly(process.getOutputStream());
                closeQuietly(process.getErrorStream());
                if (process.isAlive()) {
                    process.destroyForcibly();
                    try {
                        process.waitFor(REAP_TIMEOUT_MS, TimeUnit.MILLISECONDS);
                    } catch (InterruptedException e) {
                        Thread.currentThread().interrupt();
                    }
                } else {
                    process.destroy();
                }
            }
        }
    }

    private static void closeQuietly(Closeable c) {
        if (c == null) return;
        try {
            c.close();
        } catch (IOException ignored) {
        }
    }

    private void wake(long fired) {
        long age = System.currentTimeMillis() - fired;
        if (stopped || fired <= last || age < 0 || age > 30000) return;
        last = fired;
        if (!panel.isPanelOn()) {
            link.keyPair(GENERIC_DESKTOP, SYSTEM_WAKE_UP, true, SYSTEM_WAKE_UP, false);
            android.util.Log.i("iDroid", "Watch timer or alarm fired, requested display wake");
        }
    }
}
