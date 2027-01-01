// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

public final class HostPrivilegeTest {
    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    private static void drainLargeOutputDoesNotDeadlock() throws Exception {
        // Emit >256 KiB (well above the 64 KiB Linux pipe buffer) using shell builtin echo.
        Process p = new ProcessBuilder("sh", "-c",
                "c='0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef';"
                        + " c=\"$c$c$c$c$c$c$c$c\";"
                        + " i=0; while [ $i -lt 520 ]; do echo \"$c\"; i=$((i+1)); done")
                .redirectErrorStream(true)
                .start();
        AtomicInteger exitCode = new AtomicInteger(-1);
        AtomicReference<String> captured = new AtomicReference<>("");
        AtomicReference<Throwable> failure = new AtomicReference<>();
        Thread t = new Thread(() -> {
            try {
                exitCode.set(HostPrivilege.drainAndWait(p, captured::set));
            } catch (Throwable err) {
                failure.set(err);
            }
        });
        t.start();
        t.join(TimeUnit.SECONDS.toMillis(10));
        if (t.isAlive()) {
            p.destroyForcibly();
            throw new AssertionError("drainAndWait deadlocked on 256 KiB child output");
        }
        check(failure.get() == null, "unexpected exception: " + failure.get());
        check(exitCode.get() == 0, "expected exit 0, got " + exitCode.get());
        check(captured.get().length() == HostPrivilege.MAX_OUTPUT_LOG_BYTES,
                "expected bounded capture length " + HostPrivilege.MAX_OUTPUT_LOG_BYTES
                        + ", got " + captured.get().length());
    }

    private static void drainCapturesFailureOutput() throws Exception {
        Process p = new ProcessBuilder("sh", "-c", "echo boom-line >&2; exit 42")
                .redirectErrorStream(true)
                .start();
        List<String> logs = new ArrayList<>();
        int exitCode = HostPrivilege.drainAndWait(p, logs::add);
        check(exitCode == 42, "expected exit 42, got " + exitCode);
        check(logs.size() == 1 && logs.get(0).contains("boom-line"),
                "expected stderr capture containing boom-line, got " + logs);
        HostPrivilege.closeProcessStreams(p);
    }

    private static void drainDoesNotWaitOnInheritedGrandchildStdout() throws Exception {
        Process p = new ProcessBuilder("sh", "-c", "sleep 3 & echo started; exit 0")
                .redirectErrorStream(true)
                .start();
        long startNs = System.nanoTime();
        List<String> logs = new ArrayList<>();
        int exitCode = HostPrivilege.drainAndWait(p, logs::add);
        long elapsedMs = TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - startNs);
        check(exitCode == 0, "expected exit 0, got " + exitCode);
        check(elapsedMs < 1500, "drainAndWait waited on inherited grandchild stdout: " + elapsedMs + " ms");
        check(logs.size() == 1 && logs.get(0).contains("started"),
                "expected output containing started, got " + logs);
    }

    public static void main(String[] args) throws Exception {
        check(HostPrivilege.Mode.fromKey("off") == HostPrivilege.Mode.OFF, "mode off");
        check(HostPrivilege.Mode.fromKey("shizuku") == HostPrivilege.Mode.SHIZUKU, "mode shizuku");
        check(HostPrivilege.Mode.fromKey("root") == HostPrivilege.Mode.ROOT, "mode root");
        check(HostPrivilege.Mode.fromKey("auto") == HostPrivilege.Mode.AUTO, "mode auto");
        check(HostPrivilege.Mode.fromKey(null) == HostPrivilege.Mode.OFF, "mode default is opt-in off");

        check(!HostPrivilege.verifyRootHandshakeToken(""), "empty handshake token rejected");
        check(!HostPrivilege.verifyRootHandshakeToken("forged-token"), "forged handshake token rejected");

        drainLargeOutputDoesNotDeadlock();
        drainCapturesFailureOutput();
        drainDoesNotWaitOnInheritedGrandchildStdout();
        System.out.println("HostPrivilegeTest: ok");
    }
}
