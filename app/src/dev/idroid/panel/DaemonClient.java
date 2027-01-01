// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.net.LocalSocket;
import android.net.LocalSocketAddress;

import org.w3c.dom.Document;
import org.w3c.dom.Element;
import org.w3c.dom.Node;
import org.w3c.dom.NodeList;
import org.xml.sax.InputSource;

import java.io.BufferedInputStream;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.EOFException;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.StringReader;
import java.nio.charset.StandardCharsets;
import java.nio.file.FileVisitResult;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.SimpleFileVisitor;
import java.nio.file.attribute.BasicFileAttributes;
import java.util.ArrayList;
import java.util.Collections;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.atomic.AtomicInteger;

import javax.xml.parsers.DocumentBuilder;
import javax.xml.parsers.DocumentBuilderFactory;

/**
 * Host-side RPC client for the unified guest {@code idroid-daemon} (ported from vphone-cli's
 * {@code vphoned}) over its Unix domain socket {@code /private/var/idroid/daemon.sock}, plus
 * offline helpers for inspecting {@code /private/var/db/idroid/bootstrap.plist} and cleaning up
 * legacy {@code /var/jb} bootstrap trees when the guest is not running.
 */
final class DaemonClient {
    /** Host-side Unix domain socket outside the mounted guest root (mapped by ikernel from /private/var/idroid/daemon.sock). */
    static final String DAEMON_SOCKET_NAME = "idroid-daemon.sock";
    static final String BOOTSTRAP_RECORD_REL = "private/var/db/idroid/bootstrap.plist";
    private static final String LEGACY_VPHONED_RECORD_REL = "private/var/db/vphoned/bootstrap.plist";

    static final String LAYOUT_ROOTHIDE = "roothide";
    static final String LAYOUT_ROOTLESS = "rootless";
    static final String ROOTHIDE_ROOT = "/private/var/containers/Bundle/Application/.jbroot-000114514191980C";
    static final String ROOTLESS_ROOT = "/var/jb";
    static final String ALREADY_INSTALLED_CODE = "bootstrap_already_installed";

    /** SharedPreferences key prefix for per-device tweak injection opt-in (shared with legacy key). */
    static final String TWEAKS_ENABLED = "tweaks_enabled_";

    static final int DEFAULT_TIMEOUT_MS = 15_000;
    static final int PROBE_TIMEOUT_MS = 1_500;
    static final int INSTALL_TIMEOUT_MS = 300_000;
    static final int PACKAGES_TIMEOUT_MS = 180_000;
    static final int UNINSTALL_TIMEOUT_MS = 120_000;

    private static final long PACKAGES_WAIT_DEADLINE_MS = 1_800_000L;
    private static final long PACKAGES_POLL_INTERVAL_MS = 2_000L;
    private static final int MAX_HEADER_BYTES = 64 * 1024;
    private static final int MAX_BODY_BYTES = 4 * 1024 * 1024;

    private static final AtomicInteger NEXT_ID = new AtomicInteger(1);

    /** Pluggable byte transport for one HTTP/1.1 request/response exchange. */
    interface Transport {
        byte[] exchange(byte[] request, int timeoutMs) throws IOException;
    }

    /** Optional hook for long-running bootstrap package polling. */
    interface StatusObserver {
        void onStatus(BootstrapStatus status);
    }

    /** Error returned by {@code idroid-daemon} (HTTP 4xx/5xx or JSON {@code error} object). */
    static final class RpcException extends IOException {
        private static final long serialVersionUID = 1L;
        final int httpStatus;
        final String code;
        final String remoteMessage;

        RpcException(int httpStatus, String code, String remoteMessage) {
            super(remoteMessage != null && !remoteMessage.isEmpty()
                    ? remoteMessage
                    : (code != null && !code.isEmpty() ? code : "RPC error HTTP " + httpStatus));
            this.httpStatus = httpStatus;
            this.code = code == null ? "" : code;
            this.remoteMessage = remoteMessage == null ? "" : remoteMessage;
        }

        boolean isAlreadyInstalled() {
            return ALREADY_INSTALLED_CODE.equals(code)
                    || remoteMessage.startsWith("Irisin bootstrap already completed");
        }
    }

    /** Snapshot of the installed bootstrap from {@code bootstrap.inspect} or local {@code bootstrap.plist}. */
    static final class BootstrapInfo {
        final boolean installed;
        final String layout;
        final String jbroot;
        final String tag;
        final List<String> roots;

        BootstrapInfo(boolean installed, String layout, String jbroot, String tag, List<String> roots) {
            this.installed = installed;
            this.layout = emptyToNull(layout);
            this.jbroot = emptyToNull(jbroot);
            this.tag = emptyToNull(tag);
            this.roots = roots == null
                    ? Collections.<String>emptyList()
                    : Collections.unmodifiableList(new ArrayList<>(roots));
        }

        boolean isCompleted() {
            return jbroot != null && !jbroot.isEmpty();
        }

        boolean isRootHide() {
            return LAYOUT_ROOTHIDE.equals(layout);
        }

        boolean isRootless() {
            return LAYOUT_ROOTLESS.equals(layout);
        }
    }

    /** Live progress reported by {@code bootstrap.status}. */
    static final class BootstrapStatus {
        final String phase;
        final String layout;
        final long downloadedBytes;
        final long totalBytes;
        final String version;
        final String jbroot;
        final String tag;
        final String message;
        final String detail;
        final int progressPermille;
        /** Non-null only when the status belongs to {@code bootstrap.packages}. */
        final List<String> packages;

        BootstrapStatus(String phase, String layout, long downloadedBytes, long totalBytes,
                        String version, String jbroot, String tag, String message,
                        List<String> packages) {
            this(phase, layout, downloadedBytes, totalBytes, version, jbroot, tag, message,
                    null, -1, packages);
        }

        BootstrapStatus(String phase, String layout, long downloadedBytes, long totalBytes,
                        String version, String jbroot, String tag, String message,
                        String detail, int progressPermille, List<String> packages) {
            this.phase = phase == null ? "idle" : phase;
            this.layout = emptyToNull(layout);
            this.downloadedBytes = downloadedBytes;
            this.totalBytes = totalBytes;
            this.version = emptyToNull(version);
            this.jbroot = emptyToNull(jbroot);
            this.tag = emptyToNull(tag);
            this.message = emptyToNull(message);
            this.detail = emptyToNull(detail);
            this.progressPermille = progressPermille;
            this.packages = packages == null
                    ? null
                    : Collections.unmodifiableList(new ArrayList<>(packages));
        }
    }

    /** Combined result of {@code bootstrap.install} and optional {@code bootstrap.packages}. */
    static final class InstallResult {
        final String layout;
        final String jbroot;
        final String version;
        final String tag;
        final String serviceStartWarning;
        final boolean packagesAttempted;
        final List<String> installedPackages;
        final String packagesSkipped;
        final String packagesError;

        InstallResult(String layout, String jbroot, String version, String tag,
                      String serviceStartWarning, boolean packagesAttempted,
                      List<String> installedPackages, String packagesSkipped, String packagesError) {
            this.layout = emptyToNull(layout);
            this.jbroot = emptyToNull(jbroot);
            this.version = emptyToNull(version);
            this.tag = emptyToNull(tag);
            this.serviceStartWarning = emptyToNull(serviceStartWarning);
            this.packagesAttempted = packagesAttempted;
            this.installedPackages = installedPackages == null
                    ? Collections.<String>emptyList()
                    : Collections.unmodifiableList(new ArrayList<>(installedPackages));
            this.packagesSkipped = emptyToNull(packagesSkipped);
            this.packagesError = emptyToNull(packagesError);
        }
    }

    /** Result of {@code bootstrap.uninstall}. */
    static final class UninstallResult {
        final List<String> roots;
        final boolean deleted;
        final boolean rebootScheduled;

        UninstallResult(List<String> roots, boolean deleted, boolean rebootScheduled) {
            this.roots = roots == null
                    ? Collections.<String>emptyList()
                    : Collections.unmodifiableList(new ArrayList<>(roots));
            this.deleted = deleted;
            this.rebootScheduled = rebootScheduled;
        }
    }

    /** Result of {@code bootstrap.packages} (either direct reply or status poll). */
    static final class PackagesResult {
        final List<String> packages;
        final String skipped;
        final String error;

        PackagesResult(List<String> packages, String skipped, String error) {
            this.packages = packages == null
                    ? Collections.<String>emptyList()
                    : Collections.unmodifiableList(new ArrayList<>(packages));
            this.skipped = emptyToNull(skipped);
            this.error = emptyToNull(error);
        }
    }

    private final Transport transport;
    private final long packagesPollIntervalMs;
    private final long packagesWaitDeadlineMs;

    DaemonClient(File socketPath) {
        this(new LocalSocketTransport(socketPath));
    }

    DaemonClient(Transport transport) {
        this(transport, PACKAGES_POLL_INTERVAL_MS, PACKAGES_WAIT_DEADLINE_MS);
    }

    DaemonClient(Transport transport, long packagesPollIntervalMs, long packagesWaitDeadlineMs) {
        if (transport == null) throw new IllegalArgumentException("transport is null");
        this.transport = transport;
        this.packagesPollIntervalMs = Math.max(1L, packagesPollIntervalMs);
        this.packagesWaitDeadlineMs = Math.max(1L, packagesWaitDeadlineMs);
    }

    static File socketFile(File root) {
        if (root == null) throw new IllegalArgumentException("root is null");
        File parent = root.getParentFile();
        return parent != null
                ? new File(parent, DAEMON_SOCKET_NAME)
                : new File(root, "private/var/idroid/daemon.sock");
    }

    static DaemonClient forRoot(File root) {
        return new DaemonClient(socketFile(root));
    }

    /** Checks whether {@code idroid-daemon} is accepting RPC requests for {@code root}. */
    static boolean isReachable(File root) {
        if (root == null) return false;
        File sock = socketFile(root);
        if (!sock.exists()) return false;
        try {
            forRoot(root).bootstrapStatus(PROBE_TIMEOUT_MS);
            return true;
        } catch (IOException e) {
            return false;
        }
    }

    // ---- RPC operations ----

    /** Queries the running daemon via {@code bootstrap.inspect}. */
    BootstrapInfo installedBootstrap() throws IOException {
        return installedBootstrap(DEFAULT_TIMEOUT_MS);
    }

    BootstrapInfo installedBootstrap(int timeoutMs) throws IOException {
        Map<String, Object> result = call("bootstrap.inspect", Collections.<String, Object>emptyMap(), timeoutMs);
        boolean installed = asBoolean(result.get("installed"), false);
        String layout = asString(result.get("layout"));
        String jbroot = asString(result.get("jbroot"));
        List<String> roots = asStringList(result.get("roots"));
        return new BootstrapInfo(installed, layout, jbroot, null, roots);
    }

    /** Queries live install/package progress via {@code bootstrap.status}. */
    BootstrapStatus bootstrapStatus() throws IOException {
        return bootstrapStatus(DEFAULT_TIMEOUT_MS);
    }

    BootstrapStatus bootstrapStatus(int timeoutMs) throws IOException {
        Map<String, Object> result = call("bootstrap.status", Collections.<String, Object>emptyMap(), timeoutMs);
        String phase = asString(result.get("phase"));
        String layout = asString(result.get("layout"));
        long downloaded = asLong(result.get("downloaded_bytes"), 0L);
        long total = asLong(result.get("total_bytes"), 0L);
        String version = asString(result.get("version"));
        String jbroot = asString(result.get("jbroot"));
        String tag = asString(result.get("tag"));
        String message = asString(result.get("message"));
        if (message == null || message.isEmpty()) message = asString(result.get("error"));
        String detail = asString(result.get("detail"));
        // Read as a number before truncating: 1000.5 and -0.5 both truncate into the valid
        // range and would read as progress the daemon did not report.
        Object rawPermille = result.get("progress_permille");
        int progressPermille = -1;
        if (rawPermille instanceof Number) {
            double permille = ((Number) rawPermille).doubleValue();
            if (permille >= 0d && permille <= 1000d && permille == Math.rint(permille)) {
                progressPermille = (int) permille;
            }
        }
        List<String> packages = result.containsKey("packages") && result.get("packages") instanceof List
                ? asStringList(result.get("packages"))
                : null;
        return new BootstrapStatus(phase, layout, downloaded, total, version, jbroot, tag,
                message, detail, progressPermille, packages);
    }

    /**
     * Installs Irisin via {@code bootstrap.install}, and when {@code installOwnGoalBootstrap} is
     * {@code true}, follows up with {@code bootstrap.packages} (falling back to polling
     * {@code bootstrap.status} if the long-running package call times out or drops its reply,
     * matching vphone-cli's {@code VPhoneMenuBootstrap}).
     */
    InstallResult installBootstrap(String layout, boolean installOwnGoalBootstrap, String localDebPath)
            throws IOException {
        return installBootstrap(layout, installOwnGoalBootstrap, localDebPath, null);
    }

    InstallResult installBootstrap(String layout, boolean installOwnGoalBootstrap,
                                   String localDebPath, StatusObserver observer) throws IOException {
        if (!LAYOUT_ROOTHIDE.equals(layout) && !LAYOUT_ROOTLESS.equals(layout)) {
            throw new IllegalArgumentException("layout must be roothide or rootless");
        }
        Map<String, Object> params = new LinkedHashMap<>();
        params.put("layout", layout);
        if (localDebPath != null && !localDebPath.isEmpty()) {
            params.put("package_path", localDebPath);
        }
        Map<String, Object> installReply = call("bootstrap.install", params, INSTALL_TIMEOUT_MS);
        String installedLayout = asString(installReply.get("layout"));
        if (installedLayout == null) installedLayout = layout;
        String jbroot = asString(installReply.get("jbroot"));
        String version = asString(installReply.get("version"));
        String tag = asString(installReply.get("tag"));
        String serviceStartWarning = asString(installReply.get("service_start_warning"));

        if (!installOwnGoalBootstrap) {
            return new InstallResult(installedLayout, jbroot, version, tag, serviceStartWarning,
                    false, Collections.<String>emptyList(), null, null);
        }

        PackagesResult pkg = installBootstrapPackages(observer);
        return new InstallResult(installedLayout, jbroot, version, tag, serviceStartWarning,
                true, pkg.packages, pkg.skipped, pkg.error);
    }

    /** Runs {@code bootstrap.packages} and polls {@code bootstrap.status} if the reply is lost. */
    PackagesResult installBootstrapPackages(StatusObserver observer) {
        try {
            Map<String, Object> reply = call("bootstrap.packages",
                    Collections.<String, Object>emptyMap(), PACKAGES_TIMEOUT_MS);
            String skipped = asString(reply.get("skipped"));
            if (skipped != null && !skipped.isEmpty()) {
                return new PackagesResult(Collections.<String>emptyList(), skipped, null);
            }
            return new PackagesResult(asStringList(reply.get("packages")), null, null);
        } catch (RpcException e) {
            return new PackagesResult(Collections.<String>emptyList(), null, e.getMessage());
        } catch (IOException e) {
            // The guest may still be installing packages past the socket timeout; follow via status.
            return awaitBootstrapPackages(observer);
        }
    }

    private PackagesResult awaitBootstrapPackages(StatusObserver observer) {
        long deadline = System.nanoTime() + packagesWaitDeadlineMs * 1_000_000L;
        while (System.nanoTime() < deadline) {
            if (Thread.currentThread().isInterrupted()) {
                return new PackagesResult(Collections.<String>emptyList(), null, "Interrupted");
            }
            try {
                BootstrapStatus status = bootstrapStatus(DEFAULT_TIMEOUT_MS);
                if (observer != null) observer.onStatus(status);
                if (status.packages != null) {
                    if ("completed".equals(status.phase)) {
                        return new PackagesResult(status.packages, null, null);
                    }
                    if ("failed".equals(status.phase)) {
                        String reason = status.message != null ? status.message : "Package installation failed";
                        return new PackagesResult(Collections.<String>emptyList(), null, reason);
                    }
                }
            } catch (IOException ignored) {
                // Transient poll failure while guest is busy.
            }
            try {
                Thread.sleep(packagesPollIntervalMs);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                return new PackagesResult(Collections.<String>emptyList(), null, "Interrupted");
            }
        }
        return new PackagesResult(Collections.<String>emptyList(), null, "The packages did not finish in time.");
    }

    /**
     * Has the running guest take up a changed master.passwd (see {@link BootstrapAccounts}), via
     * {@code bootstrap.accounts}. What it did not take up it does when it next starts.
     */
    void refreshAccounts() throws IOException {
        call("bootstrap.accounts", Collections.<String, Object>emptyMap(), DEFAULT_TIMEOUT_MS);
    }

    /** Uninstalls the bootstrap via {@code bootstrap.uninstall}. */
    UninstallResult uninstallBootstrap(List<String> expectedRoots, boolean reboot) throws IOException {
        if (expectedRoots == null || expectedRoots.isEmpty()) {
            throw new IllegalArgumentException("expectedRoots must not be empty");
        }
        Map<String, Object> params = new LinkedHashMap<>();
        params.put("roots", new ArrayList<>(expectedRoots));
        params.put("reboot", Boolean.valueOf(reboot));
        params.put("force", Boolean.TRUE);
        Map<String, Object> result = call("bootstrap.uninstall", params, UNINSTALL_TIMEOUT_MS);
        List<String> roots = asStringList(result.get("roots"));
        boolean deleted = asBoolean(result.get("deleted"), true);
        boolean rebootScheduled = asBoolean(result.get("reboot_scheduled"), reboot);
        return new UninstallResult(roots, deleted, rebootScheduled);
    }

    /** Sends a single JSON RPC call to {@code POST /v1/rpc} and returns its {@code result} object. */
    Map<String, Object> call(String method, Map<String, Object> params, int timeoutMs) throws IOException {
        String id = String.valueOf(NEXT_ID.getAndIncrement());
        byte[] requestBytes = buildRpcRequest(method, params, id);
        byte[] responseBytes = transport.exchange(requestBytes, timeoutMs);
        HttpResponse response = parseHttpResponse(responseBytes);
        Object decoded;
        try {
            decoded = Json.parse(new String(response.body, StandardCharsets.UTF_8));
        } catch (IOException e) {
            if (response.status >= 400) {
                throw new RpcException(response.status, "http_error",
                        "HTTP " + response.status + ": " + new String(response.body, StandardCharsets.UTF_8).trim());
            }
            throw new IOException("Invalid JSON reply from idroid-daemon: " + e.getMessage(), e);
        }
        Map<String, Object> envelope = asMap(decoded);
        if (envelope == null) {
            throw new IOException("Expected JSON object reply from idroid-daemon");
        }
        Map<String, Object> errorObj = asMap(envelope.get("error"));
        if (errorObj != null || response.status >= 400) {
            String code = errorObj != null ? asString(errorObj.get("code")) : "http_error";
            String message = errorObj != null ? asString(errorObj.get("message")) : null;
            throw new RpcException(response.status, code, message);
        }
        Map<String, Object> result = asMap(envelope.get("result"));
        if (result == null) {
            // Every reply here is {"result": {...}}. Without one the call did not answer, and the
            // callers' defaults (deleted, reboot_scheduled, installed) would report work that
            // never happened.
            throw new IOException("Reply from idroid-daemon has no result object");
        }
        return result;
    }

    // ---- Offline bootstrap record & legacy detection ----

    /**
     * Reads the completed bootstrap record directly from {@code root/private/var/db/idroid/bootstrap.plist}
     * (falling back to {@code private/var/db/vphoned/bootstrap.plist} only when the primary file is absent),
     * so Settings and Kernel can inspect the installed bootstrap while the guest is off.
     * Returns {@code null} when no valid completed record exists or when a tombstone ({@code installed=false})
     * is present.
     */
    private static final class LocalBootstrapCache {
        final String path;
        final long mtime;
        final long size;
        final BootstrapInfo info;

        LocalBootstrapCache(String path, long mtime, long size, BootstrapInfo info) {
            this.path = path;
            this.mtime = mtime;
            this.size = size;
            this.info = info;
        }
    }

    private static volatile LocalBootstrapCache localBootstrapCache;

    static BootstrapInfo readLocalBootstrap(File root) {
        if (root == null) return null;
        File record = new File(root, BOOTSTRAP_RECORD_REL);
        if (!record.isFile()) {
            record = new File(root, LEGACY_VPHONED_RECORD_REL);
            if (!record.isFile()) return null;
        }
        String path = record.getPath();
        long mtime = record.lastModified();
        long size = record.length();
        LocalBootstrapCache cached = localBootstrapCache;
        if (cached != null && cached.path.equals(path) && cached.mtime == mtime && cached.size == size) {
            return cached.info;
        }
        try {
            byte[] bytes = Files.readAllBytes(record.toPath());
            BootstrapInfo info = parseBootstrapPlist(bytes);
            localBootstrapCache = new LocalBootstrapCache(path, mtime, size, info);
            return info;
        } catch (IOException e) {
            return null;
        }
    }

    static BootstrapInfo parseBootstrapPlist(byte[] xmlBytes) {
        if (xmlBytes == null || xmlBytes.length == 0) return null;
        Map<String, Object> dict = parseXmlPlistDict(xmlBytes);
        if (dict == null) return null;
        Object installedVal = dict.get("installed");
        if (Boolean.FALSE.equals(installedVal)) return null;
        String layout = asString(dict.get("layout"));
        String jbroot = asString(dict.get("jbroot"));
        String tag = asString(dict.get("tag"));
        if (!LAYOUT_ROOTHIDE.equals(layout) && !LAYOUT_ROOTLESS.equals(layout)) return null;
        if (jbroot == null || jbroot.isEmpty()) return null;
        return new BootstrapInfo(true, layout, jbroot, tag, Collections.singletonList(jbroot));
    }

    // PackageBootstrap wrote .idroid-packages last. Adopt only that completed
    // Irisin layout. A leftover directory, an older Sileo marker, another root,
    // a daemon record (including an uninstall tombstone), or a link is not enough.
    static boolean adoptLegacyBootstrap(File root) throws IOException {
        Path base = root.toPath();
        Path record = base.resolve(BOOTSTRAP_RECORD_REL);
        if (!Files.notExists(record, LinkOption.NOFOLLOW_LINKS)
                || !Files.notExists(base.resolve(LEGACY_VPHONED_RECORD_REL), LinkOption.NOFOLLOW_LINKS)
                || !Files.notExists(base.resolve("private/var/db/vphoned/bootstrap.json"), LinkOption.NOFOLLOW_LINKS)
                || !Files.notExists(base.resolve("usr/libexec/.vphoned-boostrap-completed"), LinkOption.NOFOLLOW_LINKS))
            return false;
        Path jb = base.resolve("private/var/jb");
        if (!Files.isDirectory(base, LinkOption.NOFOLLOW_LINKS)
                || !Files.isDirectory(base.resolve("private"), LinkOption.NOFOLLOW_LINKS)
                || !Files.isDirectory(base.resolve("private/var"), LinkOption.NOFOLLOW_LINKS)
                || !Files.isDirectory(jb, LinkOption.NOFOLLOW_LINKS)
                || !Files.isRegularFile(jb.resolve(".idroid-packages"), LinkOption.NOFOLLOW_LINKS))
            return false;
        Path var = base.resolve("var");
        if (!Files.isSymbolicLink(var) || !"private/var".equals(Files.readSymbolicLink(var).toString()))
            return false;
        for (String dir : new String[]{"usr", "usr/lib", "usr/libexec", "Library", "Library/dpkg",
                "Library/LaunchDaemons", "Applications", "Applications/irisin.app"}) {
            if (!Files.isDirectory(jb.resolve(dir), LinkOption.NOFOLLOW_LINKS)) return false;
        }
        for (String file : new String[]{"Library/dpkg/status", "Applications/irisin.app/Info.plist",
                "Applications/irisin.app/irisin", "Library/LaunchDaemons/wiki.qaq.irisind.plist",
                "usr/libexec/irisind", "usr/libexec/irisin-install"}) {
            Path member = jb.resolve(file);
            if (!Files.isRegularFile(member, LinkOption.NOFOLLOW_LINKS) || Files.size(member) == 0) return false;
        }
        Path apps = base.resolve("private/var/containers/Bundle/Application");
        if (!Files.isDirectory(apps, LinkOption.NOFOLLOW_LINKS)) return false;
        try (java.nio.file.DirectoryStream<Path> others = Files.newDirectoryStream(apps, ".jbroot-*")) {
            if (others.iterator().hasNext()) return false;
        }
        if (!Files.isDirectory(base.resolve("private/var/db"), LinkOption.NOFOLLOW_LINKS)) return false;
        Path dir = record.getParent();
        if (Files.notExists(dir, LinkOption.NOFOLLOW_LINKS)) Files.createDirectory(dir);
        if (!Files.isDirectory(dir, LinkOption.NOFOLLOW_LINKS)) return false;

        // Both the Android boot path and idroid-daemon consume the same record.
        // Publish the full plist before either starts. No package is reinstalled.
        String xml = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                + "<plist version=\"1.0\"><dict>\n"
                + "<key>layout</key><string>rootless</string>\n"
                + "<key>jbroot</key><string>/var/jb</string>\n"
                + "</dict></plist>\n";
        Path temp = Files.createTempFile(dir, "rootless-", ".part");
        try {
            Files.write(temp, xml.getBytes(StandardCharsets.UTF_8));
            Files.move(temp, record);
            return true;
        } finally {
            Files.deleteIfExists(temp);
        }
    }

    /**
     * Detects a legacy iDroid {@code /var/jb} bootstrap (installed by the old {@code PackageBootstrap}
     * flow without a {@code private/var/db/idroid/bootstrap.plist} record).
     */
    static boolean hasLegacyBootstrap(File root) {
        if (root == null) return false;
        if (readLocalBootstrap(root) != null) return false;
        return new File(root, "private/var/jb/.idroid-packages").exists()
                || new File(root, "private/var/jb/.installed_dopamine").exists();
    }

    /**
     * Safely deletes a legacy {@code private/var/jb} bootstrap tree without following symlinks.
     * Refuses to run when a daemon-managed {@code bootstrap.plist} record is present.
     */
    static boolean deleteLegacyBootstrap(File root) {
        if (root == null) return false;
        if (readLocalBootstrap(root) != null) return false;
        Path jb = new File(root, "private/var/jb").toPath();
        try {
            deleteTreeNoFollow(jb);
            // Also clean up the legacy /bin/sh -> /var/jb/bin/sh symlink if present.
            Path binSh = new File(root, "bin/sh").toPath();
            if (Files.isSymbolicLink(binSh)) {
                Path target = Files.readSymbolicLink(binSh);
                if ("/var/jb/bin/sh".equals(target.toString())) {
                    Files.deleteIfExists(binSh);
                }
            }
            return !Files.exists(jb, LinkOption.NOFOLLOW_LINKS);
        } catch (IOException e) {
            return false;
        }
    }

    private static void deleteTreeNoFollow(Path tree) throws IOException {
        if (!Files.exists(tree, LinkOption.NOFOLLOW_LINKS)) return;
        if (Files.isSymbolicLink(tree) || !Files.isDirectory(tree, LinkOption.NOFOLLOW_LINKS)) {
            Files.deleteIfExists(tree);
            return;
        }
        Files.walkFileTree(tree, new SimpleFileVisitor<Path>() {
            @Override
            public FileVisitResult visitFile(Path file, BasicFileAttributes attrs) throws IOException {
                Files.deleteIfExists(file);
                return FileVisitResult.CONTINUE;
            }

            @Override
            public FileVisitResult postVisitDirectory(Path dir, IOException exc) throws IOException {
                if (exc != null) throw exc;
                Files.deleteIfExists(dir);
                return FileVisitResult.CONTINUE;
            }
        });
    }

    // ---- HTTP/1.1 framing ----

    static byte[] buildRpcRequest(String method, Map<String, Object> params, String id) {
        Map<String, Object> bodyObj = new LinkedHashMap<>();
        bodyObj.put("method", method);
        bodyObj.put("params", params == null ? Collections.<String, Object>emptyMap() : params);
        if (id != null) bodyObj.put("id", id);
        byte[] body = Json.stringify(bodyObj).getBytes(StandardCharsets.UTF_8);
        String header = "POST /v1/rpc HTTP/1.1\r\n"
                + "Host: vphoned\r\n"
                + "Content-Type: application/json\r\n"
                + "Content-Length: " + body.length + "\r\n"
                + "Connection: close\r\n"
                + "\r\n";
        byte[] headerBytes = header.getBytes(StandardCharsets.ISO_8859_1);
        byte[] out = new byte[headerBytes.length + body.length];
        System.arraycopy(headerBytes, 0, out, 0, headerBytes.length);
        System.arraycopy(body, 0, out, headerBytes.length, body.length);
        return out;
    }

    static final class HttpResponse {
        final int status;
        final Map<String, String> headers;
        final byte[] body;

        HttpResponse(int status, Map<String, String> headers, byte[] body) {
            this.status = status;
            this.headers = headers;
            this.body = body;
        }
    }

    /**
     * Reads one complete HTTP/1.1 response from {@code in} without waiting for EOF after
     * {@code Content-Length} or chunked terminator bytes arrive. Essential because
     * {@code vphoned} / {@code idroid-daemon} uses {@code closeAfterPeer()} and waits up to 30s
     * for the client to close first.
     */
    static byte[] readHttpMessage(InputStream in) throws IOException {
        ByteArrayOutputStream raw = new ByteArrayOutputStream();
        int state = 0;
        int headerLen = -1;
        while (raw.size() < MAX_HEADER_BYTES) {
            int b = in.read();
            if (b < 0) throw new EOFException("Unexpected EOF while reading HTTP response headers");
            raw.write(b);
            if (state == 0 && b == '\r') state = 1;
            else if (state == 1 && b == '\n') state = 2;
            else if (state == 2 && b == '\r') state = 3;
            else if (state == 3 && b == '\n') {
                headerLen = raw.size();
                break;
            } else {
                state = (b == '\r') ? 1 : 0;
            }
        }
        if (headerLen < 0) {
            throw new IOException("HTTP response headers exceeded " + MAX_HEADER_BYTES + " bytes");
        }
        String headerText = new String(raw.toByteArray(), StandardCharsets.ISO_8859_1);
        Map<String, String> headers = parseHeaders(headerText);
        String transferEncoding = headers.get("transfer-encoding");
        String contentLengthHeader = headers.get("content-length");

        if (isChunkedTransferEncoding(transferEncoding)) {
            readChunkedBodyRaw(in, raw);
        } else if (contentLengthHeader != null) {
            int contentLength = parseContentLength(contentLengthHeader);
            byte[] buf = new byte[Math.min(contentLength, 8192)];
            int remaining = contentLength;
            while (remaining > 0) {
                int n = in.read(buf, 0, Math.min(buf.length, remaining));
                if (n < 0) throw new EOFException("Truncated HTTP response body");
                raw.write(buf, 0, n);
                remaining -= n;
            }
        } else {
            byte[] buf = new byte[4096];
            int total = 0;
            for (int n; (n = in.read(buf)) >= 0; ) {
                total += n;
                if (total > MAX_BODY_BYTES) throw new IOException("HTTP response body exceeded limit");
                raw.write(buf, 0, n);
            }
        }
        return raw.toByteArray();
    }

    private static void readChunkedBodyRaw(InputStream in, ByteArrayOutputStream raw) throws IOException {
        int totalBody = 0, trailers = 0;
        while (true) {
            String sizeLine = readCrLfLine(in, raw);
            int chunkSize = parseChunkSize(sizeLine);
            if (chunkSize > MAX_BODY_BYTES - totalBody) {
                throw new IOException("Invalid or oversized HTTP chunk: " + chunkSize);
            }
            if (chunkSize == 0) {
                // Consume optional trailers until the blank terminating line, bounded like the
                // body: a peer that never sends one must not grow the response without limit.
                while (true) {
                    String trailer = readCrLfLine(in, raw);
                    if (trailer.isEmpty()) return;
                    // The line as it sits in raw, terminator included: counting only the
                    // characters would let a peer send short fields forever.
                    trailers += trailer.length() + 2;
                    if (trailers > MAX_BODY_BYTES) {
                        throw new IOException("HTTP trailers exceeded limit");
                    }
                }
            }
            byte[] buf = new byte[Math.min(chunkSize, 8192)];
            int remaining = chunkSize;
            while (remaining > 0) {
                int n = in.read(buf, 0, Math.min(buf.length, remaining));
                if (n < 0) throw new EOFException("Truncated HTTP chunk");
                raw.write(buf, 0, n);
                remaining -= n;
            }
            totalBody += chunkSize;
            String afterChunk = readCrLfLine(in, raw);
            if (!afterChunk.isEmpty()) {
                throw new IOException("Missing CRLF after HTTP chunk");
            }
        }
    }

    private static String readCrLfLine(InputStream in, ByteArrayOutputStream raw) throws IOException {
        ByteArrayOutputStream line = new ByteArrayOutputStream();
        while (line.size() < 4096) {
            int b = in.read();
            if (b < 0) throw new EOFException("Unexpected EOF in HTTP chunked stream");
            raw.write(b);
            if (b == '\r') {
                int next = in.read();
                if (next < 0) throw new EOFException("Unexpected EOF in HTTP chunked stream");
                raw.write(next);
                if (next != '\n') {
                    throw new IOException("Malformed HTTP chunk line ending (expected CRLF)");
                }
                return new String(line.toByteArray(), StandardCharsets.ISO_8859_1);
            }
            if (b == '\n') {
                throw new IOException("Malformed HTTP chunk line ending (expected CRLF)");
            }
            line.write(b);
        }
        throw new IOException("HTTP chunk line too long");
    }

    static HttpResponse parseHttpResponse(byte[] raw) throws IOException {
        if (raw == null || raw.length == 0) {
            throw new IOException("Empty HTTP response from idroid-daemon");
        }
        int sep = -1;
        for (int i = 0; i + 3 < raw.length; i++) {
            if (raw[i] == '\r' && raw[i + 1] == '\n' && raw[i + 2] == '\r' && raw[i + 3] == '\n') {
                sep = i;
                break;
            }
        }
        if (sep < 0) throw new IOException("Malformed HTTP response (missing header terminator)");
        String headerBlock = new String(raw, 0, sep, StandardCharsets.ISO_8859_1);
        int firstCrLf = headerBlock.indexOf("\r\n");
        String statusLine = firstCrLf >= 0 ? headerBlock.substring(0, firstCrLf) : headerBlock;
        String[] parts = statusLine.split(" ");
        if (parts.length < 2 || !parts[0].startsWith("HTTP/")) {
            throw new IOException("Malformed HTTP status line: " + statusLine);
        }
        int status;
        try {
            status = Integer.parseInt(parts[1]);
        } catch (NumberFormatException e) {
            throw new IOException("Invalid HTTP status code: " + statusLine, e);
        }
        Map<String, String> headers = parseHeaders(headerBlock + "\r\n\r\n");
        int bodyStart = sep + 4;
        int bodyLen = raw.length - bodyStart;
        byte[] body;
        String te = headers.get("transfer-encoding");
        if (isChunkedTransferEncoding(te)) {
            body = decodeChunkedBody(raw, bodyStart, bodyLen);
        } else {
            String cl = headers.get("content-length");
            if (cl != null) parseContentLength(cl);
            body = new byte[bodyLen];
            System.arraycopy(raw, bodyStart, body, 0, bodyLen);
        }
        return new HttpResponse(status, headers, body);
    }

    private static Map<String, String> parseHeaders(String headerBlock) throws IOException {
        Map<String, String> headers = new LinkedHashMap<>();
        String[] lines = headerBlock.split("\r\n");
        for (int i = 1; i < lines.length; i++) {
            String line = lines[i];
            if (line.isEmpty()) break;
            int colon = line.indexOf(':');
            if (colon <= 0) continue;
            String name = line.substring(0, colon).trim().toLowerCase(Locale.ROOT);
            String value = line.substring(colon + 1).trim();
            String prev = headers.get(name);
            if ("transfer-encoding".equals(name) && prev != null) {
                headers.put(name, prev + ", " + value);
            } else if ("content-length".equals(name) && prev != null) {
                int first = parseContentLength(prev);
                int second = parseContentLength(value);
                if (first != second) {
                    throw new IOException("Conflicting Content-Length headers: " + prev + ", " + value);
                }
            } else {
                headers.put(name, value);
            }
        }
        return headers;
    }

    private static boolean isChunkedTransferEncoding(String value) throws IOException {
        if (value == null) return false;
        int count = 0;
        boolean sawChunked = false;
        for (String part : value.split(",")) {
            String coding = part.trim().toLowerCase(Locale.ROOT);
            if (coding.isEmpty()) continue;
            int semi = coding.indexOf(';');
            String base = semi >= 0 ? coding.substring(0, semi).trim() : coding;
            if ("chunked".equals(base)) {
                if (semi >= 0) {
                    throw new IOException("Unsupported Transfer-Encoding: " + value);
                }
                sawChunked = true;
            }
            count++;
        }
        if (sawChunked && count != 1) {
            throw new IOException("Unsupported Transfer-Encoding: " + value);
        }
        return sawChunked;
    }

    private static int parseContentLength(String header) throws IOException {
        String trimmed = header.trim();
        if (trimmed.isEmpty()) {
            throw new IOException("Invalid Content-Length: " + header);
        }
        for (int i = 0; i < trimmed.length(); i++) {
            char ch = trimmed.charAt(i);
            if (ch < '0' || ch > '9') {
                throw new IOException("Invalid Content-Length: " + header);
            }
        }
        int contentLength;
        try {
            contentLength = Integer.parseInt(trimmed);
        } catch (NumberFormatException e) {
            throw new IOException("Unsupported Content-Length: " + header, e);
        }
        if (contentLength > MAX_BODY_BYTES) {
            throw new IOException("Unsupported Content-Length: " + contentLength);
        }
        return contentLength;
    }

    private static int parseChunkSize(String sizeLine) throws IOException {
        int semi = sizeLine.indexOf(';');
        String hex = (semi >= 0 ? sizeLine.substring(0, semi) : sizeLine).trim();
        if (hex.isEmpty()) {
            throw new IOException("Invalid chunk size: " + sizeLine);
        }
        int value = 0;
        for (int i = 0; i < hex.length(); i++) {
            int digit = Character.digit(hex.charAt(i), 16);
            if (digit < 0 || hex.charAt(i) > 127) {
                throw new IOException("Invalid chunk size: " + sizeLine);
            }
            if (value > (MAX_BODY_BYTES - digit) / 16) {
                throw new IOException("Invalid or oversized HTTP chunk: " + sizeLine);
            }
            value = value * 16 + digit;
        }
        return value;
    }

    private static byte[] decodeChunkedBody(byte[] raw, int offset, int length) throws IOException {
        ByteArrayOutputStream out = new ByteArrayOutputStream();
        int pos = offset;
        int end = offset + length;
        while (pos < end) {
            int crlf = findCrLf(raw, pos, end);
            if (crlf < 0) throw new IOException("Malformed chunked body");
            String sizeLine = new String(raw, pos, crlf - pos, StandardCharsets.ISO_8859_1);
            int chunkSize = parseChunkSize(sizeLine);
            pos = crlf + 2;
            if (chunkSize == 0) {
                while (true) {
                    int trailerEnd = findCrLf(raw, pos, end);
                    if (trailerEnd < 0) throw new IOException("Malformed chunked body terminator");
                    if (trailerEnd == pos) return out.toByteArray();
                    pos = trailerEnd + 2;
                }
            }
            if (chunkSize > end - pos) {
                throw new IOException("Truncated chunk payload");
            }
            out.write(raw, pos, chunkSize);
            pos += chunkSize;
            if (pos + 2 > end || raw[pos] != '\r' || raw[pos + 1] != '\n') {
                throw new IOException("Missing CRLF after HTTP chunk");
            }
            pos += 2;
        }
        throw new IOException("Truncated chunked body");
    }

    private static int findCrLf(byte[] raw, int from, int end) {
        for (int i = from; i < end; i++) {
            if (raw[i] == '\n') return -1;
            if (raw[i] == '\r') {
                return (i + 1 < end && raw[i + 1] == '\n') ? i : -1;
            }
        }
        return -1;
    }

    // ---- Android LocalSocket transport (kept isolated so host tests never load Android stubs) ----

    private static final class LocalSocketTransport implements Transport {
        private final File socketPath;

        LocalSocketTransport(File socketPath) {
            if (socketPath == null) throw new IllegalArgumentException("socketPath is null");
            this.socketPath = socketPath;
        }

        @Override
        public byte[] exchange(byte[] request, int timeoutMs) throws IOException {
            LocalSocket socket = new LocalSocket(LocalSocket.SOCKET_STREAM);
            try {
                socket.connect(new LocalSocketAddress(
                        socketPath.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
                if (timeoutMs > 0) {
                    socket.setSoTimeout(timeoutMs);
                }
                OutputStream out = socket.getOutputStream();
                out.write(request);
                out.flush();
                // Do NOT call shutdownOutput(): SwiftNIO closes channels on remote EOF
                // before flushing the HTTP response when allowRemoteHalfClosure is false.
                return readHttpMessage(new BufferedInputStream(socket.getInputStream(), 8192));
            } finally {
                try {
                    socket.close();
                } catch (IOException ignored) {
                }
            }
        }
    }

    // ---- XML property list parser ----

    private static Map<String, Object> parseXmlPlistDict(byte[] xmlBytes) {
        try {
            DocumentBuilderFactory factory = DocumentBuilderFactory.newInstance();
            factory.setExpandEntityReferences(false);
            factory.setValidating(false);
            try {
                factory.setFeature("http://xml.org/sax/features/external-general-entities", false);
                factory.setFeature("http://xml.org/sax/features/external-parameter-entities", false);
                factory.setFeature("http://apache.org/xml/features/nonvalidating/load-external-dtd", false);
            } catch (Exception ignored) {
                // Android's Expat parser ignores or rejects some Xerces feature URIs; EntityResolver below guards DTDs.
            }
            DocumentBuilder builder = factory.newDocumentBuilder();
            builder.setEntityResolver((publicId, systemId) -> new InputSource(new StringReader("")));
            Document doc = builder.parse(new ByteArrayInputStream(xmlBytes));
            Element root = doc.getDocumentElement();
            if (root == null) return null;
            Element dict = findFirstChildElement(root, "dict");
            if (dict == null) return null;
            return parsePlistDictElement(dict);
        } catch (Exception e) {
            return null;
        }
    }

    private static Element findFirstChildElement(Element parent, String tag) {
        NodeList children = parent.getChildNodes();
        for (int i = 0; i < children.getLength(); i++) {
            Node node = children.item(i);
            if (node instanceof Element && tag.equals(node.getNodeName())) {
                return (Element) node;
            }
        }
        return null;
    }

    private static Map<String, Object> parsePlistDictElement(Element dict) {
        Map<String, Object> map = new LinkedHashMap<>();
        NodeList children = dict.getChildNodes();
        String currentKey = null;
        for (int i = 0; i < children.getLength(); i++) {
            Node node = children.item(i);
            if (!(node instanceof Element)) continue;
            Element el = (Element) node;
            String tag = el.getNodeName();
            if ("key".equals(tag)) {
                currentKey = el.getTextContent();
            } else if (currentKey != null) {
                map.put(currentKey, parsePlistValueElement(el));
                currentKey = null;
            }
        }
        return map;
    }

    private static Object parsePlistValueElement(Element el) {
        String tag = el.getNodeName();
        if ("string".equals(tag)) return el.getTextContent();
        if ("true".equals(tag)) return Boolean.TRUE;
        if ("false".equals(tag)) return Boolean.FALSE;
        if ("integer".equals(tag)) {
            try {
                return Long.valueOf(el.getTextContent().trim());
            } catch (NumberFormatException e) {
                return el.getTextContent().trim();
            }
        }
        if ("dict".equals(tag)) return parsePlistDictElement(el);
        if ("array".equals(tag)) {
            List<Object> list = new ArrayList<>();
            NodeList children = el.getChildNodes();
            for (int i = 0; i < children.getLength(); i++) {
                Node child = children.item(i);
                if (child instanceof Element) list.add(parsePlistValueElement((Element) child));
            }
            return list;
        }
        return el.getTextContent();
    }

    // ---- Minimal RFC 8259 JSON encoder & parser (zero Android/third-party dependency) ----

    static final class Json {
        /** Deepest object or array nesting accepted: every reply the daemon sends is three levels. */
        private static final int MAX_DEPTH = 64;
        private final String src;
        private int pos;
        private int depth;

        private Json(String src) {
            this.src = src;
        }

        static String stringify(Object value) {
            StringBuilder sb = new StringBuilder();
            writeValue(sb, value);
            return sb.toString();
        }

        private static void writeValue(StringBuilder sb, Object value) {
            if (value == null) {
                sb.append("null");
            } else if (value instanceof String) {
                writeString(sb, (String) value);
            } else if (value instanceof Boolean || value instanceof Number) {
                sb.append(value.toString());
            } else if (value instanceof Map) {
                sb.append('{');
                boolean first = true;
                for (Map.Entry<?, ?> entry : ((Map<?, ?>) value).entrySet()) {
                    if (!first) sb.append(',');
                    first = false;
                    writeString(sb, String.valueOf(entry.getKey()));
                    sb.append(':');
                    writeValue(sb, entry.getValue());
                }
                sb.append('}');
            } else if (value instanceof List) {
                sb.append('[');
                boolean first = true;
                for (Object item : (List<?>) value) {
                    if (!first) sb.append(',');
                    first = false;
                    writeValue(sb, item);
                }
                sb.append(']');
            } else {
                writeString(sb, value.toString());
            }
        }

        private static void writeString(StringBuilder sb, String s) {
            sb.append('"');
            for (int i = 0; i < s.length(); i++) {
                char ch = s.charAt(i);
                switch (ch) {
                    case '"': sb.append("\\\""); break;
                    case '\\': sb.append("\\\\"); break;
                    case '\b': sb.append("\\b"); break;
                    case '\f': sb.append("\\f"); break;
                    case '\n': sb.append("\\n"); break;
                    case '\r': sb.append("\\r"); break;
                    case '\t': sb.append("\\t"); break;
                    default:
                        if (ch < 0x20) {
                            sb.append(String.format(Locale.ROOT, "\\u%04x", (int) ch));
                        } else {
                            sb.append(ch);
                        }
                }
            }
            sb.append('"');
        }

        static Object parse(String text) throws IOException {
            if (text == null) throw new IOException("Null JSON");
            Json parser = new Json(text);
            parser.skipWhitespace();
            Object value = parser.readValue();
            parser.skipWhitespace();
            if (parser.pos != parser.src.length()) {
                throw new IOException("Trailing characters in JSON at position " + parser.pos);
            }
            return value;
        }

        private Object readValue() throws IOException {
            skipWhitespace();
            if (pos >= src.length()) throw new IOException("Unexpected end of JSON");
            char ch = src.charAt(pos);
            switch (ch) {
                case '{':
                case '[':
                    if (++depth > MAX_DEPTH) {
                        throw new IOException("JSON nested more than " + MAX_DEPTH + " levels deep");
                    }
                    try {
                        return ch == '{' ? readObject() : readArray();
                    } finally {
                        --depth;
                    }
                case '"': return readString();
                case 't': return readLiteral("true", Boolean.TRUE);
                case 'f': return readLiteral("false", Boolean.FALSE);
                case 'n': return readLiteral("null", null);
                default:
                    if (ch == '-' || (ch >= '0' && ch <= '9')) return readNumber();
                    throw new IOException("Unexpected character '" + ch + "' at position " + pos);
            }
        }

        private Map<String, Object> readObject() throws IOException {
            pos++; // '{'
            Map<String, Object> map = new LinkedHashMap<>();
            skipWhitespace();
            if (pos < src.length() && src.charAt(pos) == '}') {
                pos++;
                return map;
            }
            while (true) {
                skipWhitespace();
                if (pos >= src.length() || src.charAt(pos) != '"') {
                    throw new IOException("Expected string key at position " + pos);
                }
                String key = readString();
                skipWhitespace();
                if (pos >= src.length() || src.charAt(pos) != ':') {
                    throw new IOException("Expected ':' at position " + pos);
                }
                pos++;
                Object value = readValue();
                map.put(key, value);
                skipWhitespace();
                if (pos >= src.length()) throw new IOException("Unterminated JSON object");
                char sep = src.charAt(pos++);
                if (sep == '}') return map;
                if (sep != ',') throw new IOException("Expected ',' or '}' at position " + (pos - 1));
            }
        }

        private List<Object> readArray() throws IOException {
            pos++; // '['
            List<Object> list = new ArrayList<>();
            skipWhitespace();
            if (pos < src.length() && src.charAt(pos) == ']') {
                pos++;
                return list;
            }
            while (true) {
                list.add(readValue());
                skipWhitespace();
                if (pos >= src.length()) throw new IOException("Unterminated JSON array");
                char sep = src.charAt(pos++);
                if (sep == ']') return list;
                if (sep != ',') throw new IOException("Expected ',' or ']' at position " + (pos - 1));
            }
        }

        private String readString() throws IOException {
            pos++; // '"'
            StringBuilder sb = new StringBuilder();
            while (pos < src.length()) {
                char ch = src.charAt(pos++);
                if (ch == '"') return sb.toString();
                if (ch == '\\') {
                    if (pos >= src.length()) throw new IOException("Unterminated escape");
                    char esc = src.charAt(pos++);
                    switch (esc) {
                        case '"': sb.append('"'); break;
                        case '\\': sb.append('\\'); break;
                        case '/': sb.append('/'); break;
                        case 'b': sb.append('\b'); break;
                        case 'f': sb.append('\f'); break;
                        case 'n': sb.append('\n'); break;
                        case 'r': sb.append('\r'); break;
                        case 't': sb.append('\t'); break;
                        case 'u':
                            if (pos + 4 > src.length()) throw new IOException("Truncated \\u escape");
                            int code = 0;
                            for (int i = 0; i < 4; i++) {
                                int digit = Character.digit(src.charAt(pos + i), 16);
                                if (digit < 0 || src.charAt(pos + i) > 127) {
                                    throw new IOException("Invalid \\u escape");
                                }
                                code = code * 16 + digit;
                            }
                            sb.append((char) code);
                            pos += 4;
                            break;
                        default:
                            throw new IOException("Invalid escape \\" + esc);
                    }
                } else {
                    sb.append(ch);
                }
            }
            throw new IOException("Unterminated JSON string");
        }

        private Object readLiteral(String literal, Object value) throws IOException {
            if (!src.startsWith(literal, pos)) {
                throw new IOException("Expected " + literal + " at position " + pos);
            }
            pos += literal.length();
            return value;
        }

        private Number readNumber() throws IOException {
            int start = pos;
            boolean isFloat = false;
            if (src.charAt(pos) == '-') pos++;
            while (pos < src.length() && src.charAt(pos) >= '0' && src.charAt(pos) <= '9') pos++;
            if (pos < src.length() && src.charAt(pos) == '.') {
                isFloat = true;
                pos++;
                while (pos < src.length() && src.charAt(pos) >= '0' && src.charAt(pos) <= '9') pos++;
            }
            if (pos < src.length() && (src.charAt(pos) == 'e' || src.charAt(pos) == 'E')) {
                isFloat = true;
                pos++;
                if (pos < src.length() && (src.charAt(pos) == '+' || src.charAt(pos) == '-')) pos++;
                while (pos < src.length() && src.charAt(pos) >= '0' && src.charAt(pos) <= '9') pos++;
            }
            String token = src.substring(start, pos);
            try {
                return isFloat ? (Number) Double.valueOf(token) : (Number) Long.valueOf(token);
            } catch (NumberFormatException e) {
                throw new IOException("Invalid JSON number: " + token, e);
            }
        }

        private void skipWhitespace() {
            while (pos < src.length()) {
                char ch = src.charAt(pos);
                if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') pos++;
                else break;
            }
        }
    }

    // ---- Typed extraction helpers ----

    private static String emptyToNull(String s) {
        return s == null || s.isEmpty() ? null : s;
    }

    private static String asString(Object value) {
        return value instanceof String ? (String) value : null;
    }

    private static boolean asBoolean(Object value, boolean fallback) {
        return value instanceof Boolean ? ((Boolean) value).booleanValue() : fallback;
    }

    private static long asLong(Object value, long fallback) {
        if (value instanceof Number) return ((Number) value).longValue();
        return fallback;
    }

    @SuppressWarnings("unchecked")
    private static Map<String, Object> asMap(Object value) {
        return value instanceof Map ? (Map<String, Object>) value : null;
    }

    private static List<String> asStringList(Object value) {
        if (!(value instanceof List)) return Collections.emptyList();
        List<?> raw = (List<?>) value;
        List<String> out = new ArrayList<>(raw.size());
        for (Object item : raw) {
            if (item instanceof String) out.add((String) item);
        }
        return out;
    }
}
