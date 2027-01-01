// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.ByteArrayInputStream;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.net.SocketTimeoutException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.Paths;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.Deque;
import java.util.List;
import java.util.Map;

public final class DaemonClientTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static void testLegacyAdoption() throws IOException {
        Path base = Files.createTempDirectory("legacy-bootstrap-");
        File root = base.toFile();
        try {
            Path jb = Files.createDirectories(base.resolve("private/var/jb"));
            Files.createSymbolicLink(base.resolve("var"), java.nio.file.Paths.get("private/var"));
            Path apps = Files.createDirectories(base.resolve("private/var/containers/Bundle/Application"));
            Files.createDirectories(base.resolve("private/var/db"));
            Path marker = Files.createFile(jb.resolve(".idroid-packages"));
            check(!DaemonClient.adoptLegacyBootstrap(root), "incomplete installation");
            Files.createDirectories(jb.resolve("usr/lib"));
            for (String file : new String[]{"Library/dpkg/status", "Applications/irisin.app/Info.plist",
                    "Library/LaunchDaemons/wiki.qaq.irisind.plist", "usr/libexec/irisind",
                    "usr/libexec/irisin-install"}) {
                Path member = jb.resolve(file);
                Files.createDirectories(member.getParent());
                Files.write(member, new byte[]{1});
            }
            Path executable = jb.resolve("Applications/irisin.app/irisin");
            check(!DaemonClient.adoptLegacyBootstrap(root), "missing app executable");
            Files.createSymbolicLink(executable, jb.resolve("usr/libexec/irisind"));
            check(!DaemonClient.adoptLegacyBootstrap(root), "linked app executable");
            Files.delete(executable);
            Files.createFile(executable);
            check(!DaemonClient.adoptLegacyBootstrap(root), "empty app executable");
            Files.write(executable, new byte[]{1});
            Files.delete(marker);
            Files.createSymbolicLink(marker, jb.resolve("Library/dpkg/status"));
            check(!DaemonClient.adoptLegacyBootstrap(root), "linked marker");
            Files.delete(marker);
            Files.createFile(marker);
            Path other = Files.createDirectory(apps.resolve(".jbroot-test"));
            check(!DaemonClient.adoptLegacyBootstrap(root), "ambiguous installation");
            Files.delete(other);
            Path previous = base.resolve("private/var/db/vphoned/bootstrap.json");
            Files.createDirectories(previous.getParent());
            Files.createFile(previous);
            check(!DaemonClient.adoptLegacyBootstrap(root), "preserve daemon migration");
            Files.delete(previous);
            Path record = base.resolve(DaemonClient.BOOTSTRAP_RECORD_REL);
            Files.createDirectory(record.getParent());
            Files.write(record, "<plist><dict><key>installed</key><false/></dict></plist>".getBytes(StandardCharsets.UTF_8));
            check(!DaemonClient.adoptLegacyBootstrap(root), "preserve uninstall tombstone");
            Files.delete(record);
            Files.delete(record.getParent());
            check(DaemonClient.adoptLegacyBootstrap(root), "adopt a complete installation");
            DaemonClient.BootstrapInfo info = DaemonClient.readLocalBootstrap(root);
            check(info != null && info.isCompleted() && "rootless".equals(info.layout)
                    && "/var/jb".equals(info.jbroot), "boot can read the adopted layout");
            check(!DaemonClient.adoptLegacyBootstrap(root), "idempotent adoption");
            check(!DaemonClient.deleteLegacyBootstrap(root), "adopted installation is protected");
            check(Files.size(jb.resolve("Library/dpkg/status")) == 1, "keeps package database");
        } finally {
            try (java.util.stream.Stream<Path> paths = Files.walk(base)) {
                for (Path path : (Iterable<Path>) paths.sorted(java.util.Comparator.reverseOrder())::iterator)
                    Files.deleteIfExists(path);
            }
        }
    }

    private static byte[] httpJson(int status, String json) {
        byte[] body = json.getBytes(StandardCharsets.UTF_8);
        String head = "HTTP/1.1 " + status + (status == 200 ? " OK" : " Bad Request") + "\r\n"
                + "Content-Type: application/json; charset=utf-8\r\n"
                + "Content-Length: " + body.length + "\r\n"
                + "Connection: close\r\n"
                + "\r\n";
        byte[] headBytes = head.getBytes(StandardCharsets.ISO_8859_1);
        byte[] out = new byte[headBytes.length + body.length];
        System.arraycopy(headBytes, 0, out, 0, headBytes.length);
        System.arraycopy(body, 0, out, headBytes.length, body.length);
        return out;
    }

    private static final class MockTransport implements DaemonClient.Transport {
        final List<String> requests = new ArrayList<>();
        final Deque<Object> replies = new ArrayDeque<>();

        void enqueueJson(int status, String json) {
            replies.addLast(httpJson(status, json));
        }

        void enqueueRaw(byte[] raw) {
            replies.addLast(raw);
        }

        void enqueueError(IOException error) {
            replies.addLast(error);
        }

        @Override
        public byte[] exchange(byte[] request, int timeoutMs) throws IOException {
            requests.add(new String(request, StandardCharsets.UTF_8));
            Object next = replies.pollFirst();
            if (next == null) throw new AssertionError("No queued reply for request #" + requests.size());
            if (next instanceof IOException) throw (IOException) next;
            return (byte[]) next;
        }
    }

    private static void testHttpFramingAndRequestBuild() throws Exception {
        byte[] req = DaemonClient.buildRpcRequest("bootstrap.install",
                Collections.<String, Object>singletonMap("layout", "roothide"), "42");
        String text = new String(req, StandardCharsets.UTF_8);
        int sep = text.indexOf("\r\n\r\n");
        check(sep > 0, "request must have CRLFCRLF separator");
        String headers = text.substring(0, sep);
        String body = text.substring(sep + 4);
        check(headers.startsWith("POST /v1/rpc HTTP/1.1\r\n"), "request line: " + headers);
        check(headers.contains("Host: vphoned\r\n"), "Host header missing");
        check(headers.contains("Content-Type: application/json\r\n"), "Content-Type missing");
        check(headers.endsWith("\r\nConnection: close"), "Connection close missing");
        check(!headers.contains("Origin:"), "must not send Origin header");
        int expectedLen = body.getBytes(StandardCharsets.UTF_8).length;
        check(headers.contains("Content-Length: " + expectedLen + "\r\n"), "exact Content-Length");

        @SuppressWarnings("unchecked")
        Map<String, Object> decoded = (Map<String, Object>) DaemonClient.Json.parse(body);
        check("bootstrap.install".equals(decoded.get("method")), "method in JSON");
        check("42".equals(decoded.get("id")), "id in JSON");
        @SuppressWarnings("unchecked")
        Map<String, Object> params = (Map<String, Object>) decoded.get("params");
        check("roothide".equals(params.get("layout")), "layout param in JSON");

        // Guard against vphoned closeAfterPeer(): readHttpMessage must stop immediately at Content-Length.
        final byte[] wire = httpJson(200, "{\"type\":\"response\",\"id\":\"1\",\"result\":{\"phase\":\"idle\"}}");
        InputStream failPastEnd = new InputStream() {
            int pos = 0;

            @Override
            public int read() {
                if (pos >= wire.length) {
                    throw new AssertionError("read past Content-Length would block on closeAfterPeer()");
                }
                return wire[pos++] & 0xff;
            }

            @Override
            public int read(byte[] b, int off, int len) {
                if (pos >= wire.length) {
                    throw new AssertionError("read(byte[]) past Content-Length would block on closeAfterPeer()");
                }
                int n = Math.min(len, wire.length - pos);
                System.arraycopy(wire, pos, b, off, n);
                pos += n;
                return n;
            }
        };
        byte[] read = DaemonClient.readHttpMessage(failPastEnd);
        check(Arrays.equals(wire, read), "readHttpMessage exact bytes");

        // Chunked transfer-encoding support.
        String chunkedRaw = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                + "a\r\n{\"result\":\r\n"
                + "e\r\n{\"ok\":true}}}\r\n\r\n"
                + "0\r\n\r\n";
        // Fix exact chunk lengths: "{\"result\":" is 10 (0xa), "{\"ok\":true}}" is 12 (0xc).
        chunkedRaw = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                + "a\r\n{\"result\":\r\n"
                + "c\r\n{\"ok\":true}}\r\n"
                + "0\r\n\r\n";
        byte[] chunkedRead = DaemonClient.readHttpMessage(
                new ByteArrayInputStream(chunkedRaw.getBytes(StandardCharsets.ISO_8859_1)));
        DaemonClient.HttpResponse chunkedResp = DaemonClient.parseHttpResponse(chunkedRead);
        check(chunkedResp.status == 200, "chunked status");
        check("{\"result\":{\"ok\":true}}".equals(new String(chunkedResp.body, StandardCharsets.UTF_8)),
                "chunked body decoded");
    }

    private static void testInspectAndStatus() throws Exception {
        MockTransport mock = new MockTransport();
        mock.enqueueJson(200,
                "{\"type\":\"response\",\"id\":\"1\",\"result\":{\"installed\":true,"
                        + "\"layout\":\"roothide\","
                        + "\"jbroot\":\"/private/var/containers/Bundle/Application/.jbroot-000114514191980C\","
                        + "\"roots\":[\"/private/var/containers/Bundle/Application/.jbroot-000114514191980C\"]}}");
        mock.enqueueJson(200,
                "{\"type\":\"response\",\"id\":\"2\",\"result\":{\"phase\":\"downloading\","
                        + "\"layout\":\"roothide\",\"tag\":\"v1.4.0\","
                        + "\"downloaded_bytes\":5242880,\"total_bytes\":10485760}}");
        mock.enqueueJson(200,
                "{\"type\":\"response\",\"id\":\"3\",\"result\":{\"phase\":\"failed\","
                        + "\"error\":\"network error\",\"packages\":[\"owngoal-bootstrap-vphone\"]}}");

        DaemonClient client = new DaemonClient(mock, 1L, 200L);
        DaemonClient.BootstrapInfo info = client.installedBootstrap();
        check(info.installed && info.isCompleted() && info.isRootHide(), "installed roothide");
        check(DaemonClient.ROOTHIDE_ROOT.equals(info.jbroot), "jbroot path");
        check(info.roots.size() == 1 && DaemonClient.ROOTHIDE_ROOT.equals(info.roots.get(0)), "roots list");
        check(mock.requests.get(0).contains("\"method\":\"bootstrap.inspect\""), "calls bootstrap.inspect");

        DaemonClient.BootstrapStatus dl = client.bootstrapStatus();
        check("downloading".equals(dl.phase), "downloading phase");
        check(dl.downloadedBytes == 5242880L && dl.totalBytes == 10485760L, "download byte counts");
        check(dl.packages == null, "non-package status has null packages");

        DaemonClient.BootstrapStatus failed = client.bootstrapStatus();
        check("failed".equals(failed.phase), "failed phase");
        check("network error".equals(failed.message), "error fallback to message");
        check(failed.packages != null && failed.packages.equals(Collections.singletonList("owngoal-bootstrap-vphone")),
                "packages array parsed");
    }

    private static void testInstallAndUninstallFlows() throws Exception {
        // 1. RootHide + OwnGoal Bootstrap direct success.
        MockTransport mock = new MockTransport();
        mock.enqueueJson(200,
                "{\"type\":\"response\",\"id\":\"1\",\"result\":{\"layout\":\"roothide\","
                        + "\"jbroot\":\"" + DaemonClient.ROOTHIDE_ROOT + "\","
                        + "\"version\":\"1.2.3\",\"tag\":\"v1.2.3\"}}");
        mock.enqueueJson(200,
                "{\"type\":\"response\",\"id\":\"2\",\"result\":{\"packages\":[\"owngoal-bootstrap-vphone\"],"
                        + "\"jbroot\":\"" + DaemonClient.ROOTHIDE_ROOT + "\"}}");
        DaemonClient client = new DaemonClient(mock, 1L, 500L);
        DaemonClient.InstallResult res = client.installBootstrap("roothide", true, null);
        check("roothide".equals(res.layout) && "1.2.3".equals(res.version), "install version/layout");
        check(res.packagesAttempted && res.packagesError == null && res.packagesSkipped == null, "packages ok");
        check(res.installedPackages.equals(Collections.singletonList("owngoal-bootstrap-vphone")), "installed packages");
        check(mock.requests.get(0).contains("\"method\":\"bootstrap.install\""), "step 1 install");
        check(mock.requests.get(1).contains("\"method\":\"bootstrap.packages\""), "step 2 packages");

        // 2. Local deb + rootless + OwnGoal off.
        mock = new MockTransport();
        mock.enqueueJson(200,
                "{\"type\":\"response\",\"id\":\"1\",\"result\":{\"layout\":\"rootless\","
                        + "\"jbroot\":\"/var/jb\",\"version\":\"1.0.0\",\"tag\":\"local\"}}");
        client = new DaemonClient(mock, 1L, 500L);
        res = client.installBootstrap("rootless", false, "/var/root/irisin.deb");
        check("rootless".equals(res.layout) && !res.packagesAttempted, "rootless without packages");
        check(mock.requests.get(0).contains("\"package_path\":\"/var/root/irisin.deb\""), "package_path sent");
        check(mock.requests.size() == 1, "only bootstrap.install called");

        // 3. Long-running bootstrap.packages times out -> polls bootstrap.status ignoring stale non-package status.
        mock = new MockTransport();
        mock.enqueueJson(200,
                "{\"type\":\"response\",\"id\":\"1\",\"result\":{\"layout\":\"roothide\","
                        + "\"jbroot\":\"" + DaemonClient.ROOTHIDE_ROOT + "\",\"version\":\"1.2.3\"}}");
        mock.enqueueError(new SocketTimeoutException("read timed out"));
        // Stale Irisin completed status (no packages key) must be ignored!
        mock.enqueueJson(200,
                "{\"type\":\"response\",\"id\":\"3\",\"result\":{\"phase\":\"completed\",\"layout\":\"roothide\"}}");
        mock.enqueueJson(200,
                "{\"type\":\"response\",\"id\":\"4\",\"result\":{\"phase\":\"packages\","
                        + "\"packages\":[\"owngoal-bootstrap-vphone\"]}}");
        mock.enqueueJson(200,
                "{\"type\":\"response\",\"id\":\"5\",\"result\":{\"phase\":\"completed\","
                        + "\"packages\":[\"owngoal-bootstrap-vphone\"]}}");
        final List<String> observedPhases = new ArrayList<>();
        client = new DaemonClient(mock, 1L, 2_000L);
        res = client.installBootstrap("roothide", true, null, s -> observedPhases.add(s.phase));
        check(res.packagesError == null, "timeout fallback recovered");
        check(res.installedPackages.equals(Collections.singletonList("owngoal-bootstrap-vphone")), "polled packages");
        check(observedPhases.equals(Arrays.asList("completed", "packages", "completed")),
                "ignored stale completed and waited for packages completed");

        // 4. Irisin succeeds, bootstrap.packages skipped on tvOS.
        mock = new MockTransport();
        mock.enqueueJson(200,
                "{\"type\":\"response\",\"id\":\"1\",\"result\":{\"layout\":\"roothide\","
                        + "\"jbroot\":\"" + DaemonClient.ROOTHIDE_ROOT + "\",\"version\":\"1.2.3\"}}");
        mock.enqueueJson(200,
                "{\"type\":\"response\",\"id\":\"2\",\"result\":{\"packages\":[],"
                        + "\"skipped\":\"Irisin's Apple TV package has no irisin-cli\"}}");
        client = new DaemonClient(mock, 1L, 500L);
        res = client.installBootstrap("roothide", true, null);
        check(res.packagesAttempted && res.packagesError == null
                && "Irisin's Apple TV package has no irisin-cli".equals(res.packagesSkipped), "tvOS skipped");

        // 5. Irisin succeeds, bootstrap.packages returns RPC error -> partial success preserved.
        mock = new MockTransport();
        mock.enqueueJson(200,
                "{\"type\":\"response\",\"id\":\"1\",\"result\":{\"layout\":\"roothide\","
                        + "\"jbroot\":\"" + DaemonClient.ROOTHIDE_ROOT + "\",\"version\":\"1.2.3\"}}");
        mock.enqueueJson(400,
                "{\"type\":\"response\",\"id\":\"2\",\"error\":{\"code\":\"operation_failed\","
                        + "\"message\":\"irisin-cli install exited with status 1\"}}");
        client = new DaemonClient(mock, 1L, 500L);
        res = client.installBootstrap("roothide", true, null);
        check(DaemonClient.ROOTHIDE_ROOT.equals(res.jbroot), "jbroot preserved when packages fail");
        check("irisin-cli install exited with status 1".equals(res.packagesError), "packagesError preserved");

        // 6. Already installed error detection.
        mock = new MockTransport();
        mock.enqueueJson(400,
                "{\"type\":\"response\",\"id\":\"1\",\"error\":{\"code\":\"bootstrap_already_installed\","
                        + "\"message\":\"Irisin bootstrap already completed in /var/jb (rootless)\"}}");
        client = new DaemonClient(mock, 1L, 500L);
        boolean caughtAlready = false;
        try {
            client.installBootstrap("roothide", false, null);
        } catch (DaemonClient.RpcException e) {
            caughtAlready = e.isAlreadyInstalled() && e.httpStatus == 400;
        }
        check(caughtAlready, "bootstrap_already_installed detected");

        // 5. Uninstall with force=true and reboot flag.
        mock = new MockTransport();
        mock.enqueueJson(200,
                "{\"type\":\"response\",\"id\":\"1\",\"result\":{\"roots\":[\""
                        + DaemonClient.ROOTHIDE_ROOT + "\"],\"deleted\":true,\"reboot_scheduled\":true}}");
        client = new DaemonClient(mock, 1L, 500L);
        DaemonClient.UninstallResult unres = client.uninstallBootstrap(
                Collections.singletonList(DaemonClient.ROOTHIDE_ROOT), true);
        check(unres.deleted && unres.rebootScheduled && unres.roots.size() == 1, "uninstall result");
        check(mock.requests.get(0).contains("\"method\":\"bootstrap.uninstall\""), "bootstrap.uninstall method");
        check(mock.requests.get(0).contains("\"force\":true"), "force:true sent");
        check(mock.requests.get(0).contains("\"reboot\":true"), "reboot:true sent");

        // 6. A changed master.passwd is taken up.
        mock = new MockTransport();
        mock.enqueueJson(200, "{\"type\":\"response\",\"id\":\"1\",\"result\":{\"current\":true}}");
        client = new DaemonClient(mock, 1L, 500L);
        client.refreshAccounts();
        check(mock.requests.get(0).contains("\"method\":\"bootstrap.accounts\""), "bootstrap.accounts method");
    }

    private static void testLocalPlistAndLegacyCleanup() throws Exception {
        testLegacyAdoption();
        Path tmp = Files.createTempDirectory("daemon-client-test-");
        try {
            File root = tmp.toFile();
            check(DaemonClient.readLocalBootstrap(root) == null, "empty root has no bootstrap");
            check(!DaemonClient.hasLegacyBootstrap(root), "empty root has no legacy bootstrap");

            // Create legacy /var/jb plus a symlink pointing outside root (must NOT follow!).
            File outside = new File(tmp.toFile().getParentFile(), "outside-sentinel-" + System.nanoTime());
            Files.write(outside.toPath(), "keep".getBytes(StandardCharsets.UTF_8));
            try {
                File jb = new File(root, "private/var/jb");
                check(jb.mkdirs(), "mkdir jb");
                Files.write(new File(jb, ".idroid-packages").toPath(), new byte[0]);
                Files.createSymbolicLink(new File(jb, "escape-link").toPath(), outside.toPath());
                File binDir = new File(root, "bin");
                check(binDir.mkdirs(), "mkdir bin");
                Files.createSymbolicLink(new File(binDir, "sh").toPath(), Paths.get("/var/jb/bin/sh"));

                check(DaemonClient.hasLegacyBootstrap(root), "detects legacy .idroid-packages");
                check(DaemonClient.deleteLegacyBootstrap(root), "deletes legacy bootstrap");
                check(!Files.exists(jb.toPath(), LinkOption.NOFOLLOW_LINKS), "jb tree gone");
                check(!Files.exists(new File(binDir, "sh").toPath(), LinkOption.NOFOLLOW_LINKS),
                        "legacy /bin/sh symlink cleaned");
                check(outside.isFile(), "symlink target outside root was NOT deleted");
                check(!DaemonClient.hasLegacyBootstrap(root), "legacy gone after delete");
            } finally {
                outside.delete();
            }

            // Write valid RootHide bootstrap.plist (with Apple DTD header to ensure no network access).
            File record = new File(root, DaemonClient.BOOTSTRAP_RECORD_REL);
            check(record.getParentFile().mkdirs(), "mkdir idroid db");
            String roothidePlist = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                    + "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                    + "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                    + "<plist version=\"1.0\">\n<dict>\n"
                    + "\t<key>jbroot</key>\n"
                    + "\t<string>" + DaemonClient.ROOTHIDE_ROOT + "</string>\n"
                    + "\t<key>layout</key>\n"
                    + "\t<string>roothide</string>\n"
                    + "\t<key>tag</key>\n"
                    + "\t<string>v1.5.0</string>\n"
                    + "</dict>\n</plist>\n";
            Files.write(record.toPath(), roothidePlist.getBytes(StandardCharsets.UTF_8));

            DaemonClient.BootstrapInfo local = DaemonClient.readLocalBootstrap(root);
            check(local != null && local.installed && local.isRootHide(), "parsed roothide plist");
            check(DaemonClient.ROOTHIDE_ROOT.equals(local.jbroot), "parsed jbroot");
            check("v1.5.0".equals(local.tag), "parsed tag");

            // Even if /var/jb/.installed_dopamine exists alongside a valid bootstrap.plist,
            // hasLegacyBootstrap must be false and deleteLegacyBootstrap must refuse!
            File jb = new File(root, "private/var/jb");
            check(jb.mkdirs(), "mkdir jb beside record");
            Files.write(new File(jb, ".installed_dopamine").toPath(), new byte[0]);
            check(!DaemonClient.hasLegacyBootstrap(root), "not legacy when bootstrap.plist exists");
            check(!DaemonClient.deleteLegacyBootstrap(root), "refuses delete when bootstrap.plist exists");
            check(jb.isDirectory(), "jb preserved when bootstrap.plist exists");

            // Tombstone plist (installed=false) must report not installed even if vphoned fallback exists.
            File vphonedRecord = new File(root, "private/var/db/vphoned/bootstrap.plist");
            check(vphonedRecord.getParentFile().mkdirs(), "mkdir vphoned db");
            Files.write(vphonedRecord.toPath(), roothidePlist.getBytes(StandardCharsets.UTF_8));
            String tombstone = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                    + "<plist version=\"1.0\"><dict><key>installed</key><false/></dict></plist>\n";
            Files.write(record.toPath(), tombstone.getBytes(StandardCharsets.UTF_8));
            check(DaemonClient.readLocalBootstrap(root) == null, "tombstone returns null");
            check(DaemonClient.hasLegacyBootstrap(root), "legacy detected after tombstone");

            // Fallback to vphoned record only when idroid record does not exist.
            check(record.delete(), "delete idroid record");
            DaemonClient.BootstrapInfo fallback = DaemonClient.readLocalBootstrap(root);
            check(fallback != null && fallback.isRootHide(), "vphoned fallback works when idroid record absent");
        } finally {
            deleteRecursive(tmp);
        }
    }

    private static void deleteRecursive(Path dir) throws IOException {
        if (!Files.exists(dir, LinkOption.NOFOLLOW_LINKS)) return;
        if (Files.isDirectory(dir, LinkOption.NOFOLLOW_LINKS)) {
            File[] kids = dir.toFile().listFiles();
            if (kids != null) {
                for (File f : kids) deleteRecursive(f.toPath());
            }
        }
        Files.deleteIfExists(dir);
    }

    private interface ThrowingRunnable {
        void run() throws Exception;
    }

    private static void checkRejected(ThrowingRunnable action, String msg) throws Exception {
        try {
            action.run();
        } catch (IOException expected) {
            return;
        }
        throw new AssertionError("Expected IOException: " + msg);
    }

    private static byte[] rawBytes(String text) {
        return text.getBytes(StandardCharsets.ISO_8859_1);
    }

    private static void testHttpFramingRejectsMalformedResponses() throws Exception {
        // Valid chunked response with chunk extension and trailer line.
        String withExtAndTrailer = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
                + "2;ext=1\r\n{}\r\n"
                + "0\r\nX-Trailer: ok\r\n\r\n";
        byte[] extRead = DaemonClient.readHttpMessage(new ByteArrayInputStream(rawBytes(withExtAndTrailer)));
        DaemonClient.HttpResponse extResp = DaemonClient.parseHttpResponse(extRead);
        check("{}".equals(new String(extResp.body, StandardCharsets.UTF_8)), "chunk ext and trailer decoded");

        // Identical duplicate Content-Length is permitted (RFC 9112 §6.3); conflicting is rejected.
        String sameCl = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 2\r\n\r\n{}";
        byte[] sameClRead = DaemonClient.readHttpMessage(new ByteArrayInputStream(rawBytes(sameCl)));
        check("{}".equals(new String(DaemonClient.parseHttpResponse(sameClRead).body, StandardCharsets.UTF_8)),
                "identical duplicate Content-Length accepted");
        String diffCl = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nContent-Length: 5\r\n\r\n{\"a\"}";
        checkRejected(() -> DaemonClient.readHttpMessage(new ByteArrayInputStream(rawBytes(diffCl))),
                "readHttpMessage conflicting duplicate Content-Length");
        checkRejected(() -> DaemonClient.parseHttpResponse(rawBytes(diffCl)),
                "parseHttpResponse conflicting duplicate Content-Length");

        // Duplicate or unsupported Transfer-Encoding combinations containing chunked are rejected.
        String dupChunked = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n";
        String chunkedThenGzip = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nTransfer-Encoding: gzip\r\n\r\n0\r\n\r\n";
        String gzipThenChunked = "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n";
        String paramChunked = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked;ext=1\r\n\r\n0\r\n\r\n";
        for (String badTe : new String[]{dupChunked, chunkedThenGzip, gzipThenChunked, paramChunked}) {
            checkRejected(() -> DaemonClient.readHttpMessage(new ByteArrayInputStream(rawBytes(badTe))),
                    "readHttpMessage unsupported Transfer-Encoding");
            checkRejected(() -> DaemonClient.parseHttpResponse(rawBytes(badTe)),
                    "parseHttpResponse unsupported Transfer-Encoding");
        }
        String notChunked = "HTTP/1.1 200 OK\r\nTransfer-Encoding: notchunked\r\n\r\n{}";
        check("{}".equals(new String(DaemonClient.parseHttpResponse(rawBytes(notChunked)).body, StandardCharsets.UTF_8)),
                "notchunked not misclassified as chunked");

        // Signed Content-Length and signed chunk sizes are rejected (RFC 9112 §6.3, §7.1.1).
        String plusCl = "HTTP/1.1 200 OK\r\nContent-Length: +2\r\n\r\n{}";
        checkRejected(() -> DaemonClient.readHttpMessage(new ByteArrayInputStream(rawBytes(plusCl))),
                "readHttpMessage signed Content-Length");
        String minusZeroCl = "HTTP/1.1 200 OK\r\nContent-Length: -0\r\n\r\n";
        checkRejected(() -> DaemonClient.readHttpMessage(new ByteArrayInputStream(rawBytes(minusZeroCl))),
                "readHttpMessage negative zero Content-Length");
        String plusChunk = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n+2\r\n{}\r\n0\r\n\r\n";
        checkRejected(() -> DaemonClient.readHttpMessage(new ByteArrayInputStream(rawBytes(plusChunk))),
                "readHttpMessage signed chunk size +2");
        checkRejected(() -> DaemonClient.parseHttpResponse(rawBytes(plusChunk)),
                "parseHttpResponse signed chunk size +2");
        String minusZeroChunk = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n-0\r\n\r\n";
        checkRejected(() -> DaemonClient.readHttpMessage(new ByteArrayInputStream(rawBytes(minusZeroChunk))),
                "readHttpMessage signed chunk size -0");
        checkRejected(() -> DaemonClient.parseHttpResponse(rawBytes(minusZeroChunk)),
                "parseHttpResponse signed chunk size -0");

        // Bare LF chunk line endings (size line and trailer lines) must be rejected on both paths.
        String bareLf = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\n{}\n0\n\n";
        checkRejected(() -> DaemonClient.readHttpMessage(new ByteArrayInputStream(rawBytes(bareLf))),
                "readHttpMessage bare LF chunk line ending");
        String bareLfTrailer = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\nX-A: 1\nX-B: 2\r\n\r\n";
        checkRejected(() -> DaemonClient.readHttpMessage(new ByteArrayInputStream(rawBytes(bareLfTrailer))),
                "readHttpMessage bare LF in chunk trailer");
        checkRejected(() -> DaemonClient.parseHttpResponse(rawBytes(bareLfTrailer)),
                "parseHttpResponse bare LF in chunk trailer");
        String bareCrTrailer = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\nX-A: 1\rX-B: 2\r\n\r\n";
        checkRejected(() -> DaemonClient.readHttpMessage(new ByteArrayInputStream(rawBytes(bareCrTrailer))),
                "readHttpMessage bare CR in chunk trailer");
        checkRejected(() -> DaemonClient.parseHttpResponse(rawBytes(bareCrTrailer)),
                "parseHttpResponse bare CR in chunk trailer");
        String bareCrExt = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2;ext=a\rb\r\n{}\r\n0\r\n\r\n";
        checkRejected(() -> DaemonClient.readHttpMessage(new ByteArrayInputStream(rawBytes(bareCrExt))),
                "readHttpMessage bare CR in chunk size extension");
        checkRejected(() -> DaemonClient.parseHttpResponse(rawBytes(bareCrExt)),
                "parseHttpResponse bare CR in chunk size extension");
        String bareCrSizeThenCrLf = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r \r\n{}\r\n0\r\n\r\n";
        checkRejected(() -> DaemonClient.readHttpMessage(new ByteArrayInputStream(rawBytes(bareCrSizeThenCrLf))),
                "readHttpMessage bare CR in chunk size line");
        checkRejected(() -> DaemonClient.parseHttpResponse(rawBytes(bareCrSizeThenCrLf)),
                "parseHttpResponse bare CR in chunk size line");
        String bareLfSizeThenCrLf = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\n{}\r\n0\r\n\r\n";
        checkRejected(() -> DaemonClient.parseHttpResponse(rawBytes(bareLfSizeThenCrLf)),
                "parseHttpResponse bare LF in chunk size line");

        // Corrupt chunk terminator and truncated chunked body must be rejected by parseHttpResponse.
        String badAfterChunk = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}XX0\r\n\r\n";
        checkRejected(() -> DaemonClient.parseHttpResponse(rawBytes(badAfterChunk)),
                "parseHttpResponse missing CRLF after chunk");
        String missingZeroChunk = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n";
        checkRejected(() -> DaemonClient.parseHttpResponse(rawBytes(missingZeroChunk)),
                "parseHttpResponse missing terminating zero chunk");
        String missingTrailerEnd = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n2\r\n{}\r\n0\r\n";
        checkRejected(() -> DaemonClient.parseHttpResponse(rawBytes(missingTrailerEnd)),
                "parseHttpResponse missing blank line after zero chunk");
    }

    public static void main(String[] args) throws Exception {
        testHttpFramingAndRequestBuild();
        testHttpFramingRejectsMalformedResponses();
        testInspectAndStatus();
        testInstallAndUninstallFlows();
        testLocalPlistAndLegacyCleanup();
        System.out.println("DaemonClient OK");
    }
}
