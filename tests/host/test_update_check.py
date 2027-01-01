# SPDX-License-Identifier: GPL-3.0-or-later
"""Verify UpdateCheck feed ETag caching ignores absent/empty and legacy bare null ETags."""

from pathlib import Path
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

STUBS = {
    "android.R": """
        public static final class id {
            public static final int message = 1;
        }
    """,
    "android.app.Dialog": """
        @SuppressWarnings("unchecked")
        public <T> T findViewById(int id) { return (T) new android.widget.TextView(null); }
    """,
    "android.app.Activity": """
        public boolean isFinishing() { return false; }
        public boolean isDestroyed() { return false; }
        public android.content.res.Resources getResources() { return new android.content.res.Resources(); }
        public int getColor(int id) { return 0; }
    """,
    "android.content.Context": """
        public static final int MODE_PRIVATE = 0;
        public java.io.File getFilesDir() { return null; }
        public Context getApplicationContext() { return this; }
        public String getString(int id) { return ""; }
        public String getString(int id, Object... args) { return ""; }
        public String getPackageName() { return "dev.idroid.panel"; }
        public android.content.pm.PackageManager getPackageManager() { return new android.content.pm.PackageManager(); }
        public SharedPreferences getSharedPreferences(String name, int mode) { return null; }
        public void startActivity(Intent intent) {}
    """,
    "android.content.Intent": """
        public static final String ACTION_VIEW = "android.intent.action.VIEW";
        public static final int FLAG_ACTIVITY_NEW_TASK = 1;
        public Intent(String action, android.net.Uri uri) {}
        public Intent addFlags(int flags) { return this; }
    """,
    "android.content.res.Resources": """
        public android.util.DisplayMetrics getDisplayMetrics() { return new android.util.DisplayMetrics(); }
    """,
    "android.util.DisplayMetrics": """
        public float density = 1f;
    """,
    "android.content.pm.PackageInfo": """
        public String versionName = "0.12.0";
    """,
    "android.content.pm.PackageManager": """
        public static class NameNotFoundException extends Exception {}
        public PackageInfo getPackageInfo(String pkg, int flags) throws NameNotFoundException {
            return new PackageInfo();
        }
    """,
    "android.net.Uri": """
        public static Uri parse(String s) { return new Uri(); }
    """,
    "android.os.Handler": """
        public Handler(Looper l) {}
        public boolean post(Runnable r) { r.run(); return true; }
    """,
    "android.os.Looper": """
        public static Looper getMainLooper() { return new Looper(); }
    """,
    "android.widget.TextView": """
        public TextView(android.content.Context c) {}
        public void setText(CharSequence s) {}
        public void setTextSize(float s) {}
        public void setTextColor(int c) {}
        public void setLineSpacing(float add, float mult) {}
        public void setTextIsSelectable(boolean b) {}
        public void setPadding(int l, int t, int r, int b) {}
    """,
    "android.widget.Toast": """
        public static final int LENGTH_LONG = 1;
        public static Toast makeText(android.content.Context c, CharSequence s, int d) { return new Toast(); }
        public void show() {}
    """,
    "android.util.Log": """
        public static int w(String tag, String msg) { return 0; }
        public static int i(String tag, String msg) { return 0; }
    """,
    "org.json.JSONArray": """
        public int length() { return 0; }
        public JSONObject getJSONObject(int i) { return null; }
    """,
    "org.json.JSONObject": """
        public JSONObject(String s) {}
        public String getString(String k) { return ""; }
        public String optString(String k) { return ""; }
        public String optString(String k, String def) { return def; }
        public JSONArray optJSONArray(String k) { return null; }
    """,
}

SHARED_PREFS = """
package android.content;
public interface SharedPreferences {
    interface Editor {
        Editor putString(String k, String v);
        Editor putLong(String k, long v);
        Editor putBoolean(String k, boolean v);
        void apply();
    }
    String getString(String k, String def);
    long getLong(String k, long def);
    boolean getBoolean(String k, boolean def);
    Editor edit();
}
"""

EXTRA_PANEL = {
    "AppLanguage": """
        static java.util.Locale locale(android.content.Context c) { return java.util.Locale.US; }
    """,
    "Dialogs": """
        interface OnClick { void onClick(Object d, int w); }
        interface OnCancel { void onCancel(Object d); }
        static class Builder {
            Builder setTitle(CharSequence s) { return this; }
            Builder setMessage(CharSequence s) { return this; }
            Builder setView(Object v) { return this; }
            Builder setPositiveButton(int id, OnClick cb) { return this; }
            Builder setNegativeButton(int id, OnClick cb) { return this; }
            Builder setNeutralButton(int id, OnClick cb) { return this; }
            Builder setOnCancelListener(OnCancel cb) { return this; }
            android.app.Dialog show() { return new android.app.Dialog(); }
        }
        static Builder builder(android.app.Activity a) { return new Builder(); }
        static Builder sheet(android.app.Activity a) { return new Builder(); }
    """,
    "Kernel": """
        static java.io.File HOME;
        static java.io.File home(android.content.Context c) { return HOME; }
    """,
    "R": """
        static final class string {
            static final int update_rate_limited = 1, update_title_beta = 2, update_title = 3;
            static final int update_no_notes = 4, update_download = 5, update_later = 6;
            static final int update_page = 7, update_skip = 8;
        }
        static final class color {
            static final int dialog_message = 9;
        }
    """,
}

HARNESS = """
package dev.idroid.panel;

import android.content.Context;
import java.io.BufferedReader;
import java.io.File;
import java.io.IOException;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.net.URL;
import java.net.URLConnection;
import java.net.URLStreamHandler;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.Locale;
import java.util.concurrent.atomic.AtomicInteger;
import java.util.concurrent.atomic.AtomicReference;

public class UpdateCheckEtagTest {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static void deleteRec(File f) {
        File[] children = f.listFiles();
        if (children != null) {
            for (File c : children) deleteRec(c);
        }
        f.delete();
    }

    public static void main(String[] args) throws Exception {
        Path tmp = Files.createTempDirectory("update-check-etag");
        ServerSocket ss = new ServerSocket(0, 10, InetAddress.getByName("127.0.0.1"));
        try {
            Kernel.HOME = tmp.toFile();
            Context ctx = new Context();

            Method keep = UpdateCheck.class.getDeclaredMethod(
                    "keep", Context.class, String.class, UpdateFeed.Entry.class, String.class);
            Method kept = UpdateCheck.class.getDeclaredMethod("kept", Context.class, String.class);
            Method feed = UpdateCheck.class.getDeclaredMethod(
                    "feed", Context.class, String.class, String.class);
            keep.setAccessible(true);
            kept.setAccessible(true);
            feed.setAccessible(true);

            UpdateFeed.Entry entry = new UpdateFeed.Entry(
                    "https://github.com/tiann/iDroid/releases/tag/beta",
                    "iDroid beta 0.12.0-1-gabc",
                    "<p>notes</p>");

            // 1. Missing ETag persists empty line and reads back as null.
            keep.invoke(null, ctx, "beta", entry, null);
            Object cachedNull = kept.invoke(null, ctx, "beta");
            check(cachedNull != null, "cached entry missing after keep(null)");
            Field etagField = cachedNull.getClass().getDeclaredField("etag");
            etagField.setAccessible(true);
            check(etagField.get(cachedNull) == null,
                    "expected null ETag after keep(null), got: " + etagField.get(cachedNull));

            // 2. Legacy cache file with bare "null" on line 0 reads back as null.
            Path betaFile = tmp.resolve("update-feed/beta.txt");
            Files.write(betaFile,
                    ("null\\n" + entry.title + "\\n" + entry.link + "\\n" + entry.html)
                            .getBytes(StandardCharsets.UTF_8));
            Object cachedLegacy = kept.invoke(null, ctx, "beta");
            check(cachedLegacy != null && etagField.get(cachedLegacy) == null,
                    "expected legacy bare null ETag to normalize to null, got: "
                            + (cachedLegacy == null ? "<entry null>" : etagField.get(cachedLegacy)));

            // 3. Valid weak ETag survives round-trip unchanged.
            String weak = "W/\\"ae1ffe26b55244c65b42f6b3acb2490e\\"";
            keep.invoke(null, ctx, "beta", entry, weak);
            Object cachedWeak = kept.invoke(null, ctx, "beta");
            check(weak.equals(etagField.get(cachedWeak)),
                    "expected weak ETag preserved, got: " + etagField.get(cachedWeak));

            // 4. Loopback HTTP checks on If-None-Match header and 304 handling.
            int port = ss.getLocalPort();
            AtomicReference<String> seenHeader = new AtomicReference<>("<none>");
            AtomicInteger status = new AtomicInteger(200);
            Thread server = new Thread(() -> {
                for (int i = 0; i < 3; i++) {
                    try (Socket s = ss.accept()) {
                        BufferedReader br = new BufferedReader(
                                new InputStreamReader(s.getInputStream(), StandardCharsets.US_ASCII));
                        String found = null;
                        String line;
                        while ((line = br.readLine()) != null && !line.isEmpty()) {
                            if (line.toLowerCase(Locale.ROOT).startsWith("if-none-match:")) {
                                found = line.substring(line.indexOf(':') + 1).trim();
                            }
                        }
                        seenHeader.set(found);
                        OutputStream out = s.getOutputStream();
                        if (status.get() == 304) {
                            out.write("HTTP/1.1 304 Not Modified\\r\\nContent-Length: 0\\r\\nConnection: close\\r\\n\\r\\n"
                                    .getBytes(StandardCharsets.US_ASCII));
                        } else {
                            byte[] body = "<?xml version=\\"1.0\\" encoding=\\"UTF-8\\"?><feed xmlns=\\"http://www.w3.org/2005/Atom\\"></feed>"
                                    .getBytes(StandardCharsets.UTF_8);
                            String hdr = "HTTP/1.1 200 OK\\r\\nContent-Type: application/atom+xml\\r\\nContent-Length: "
                                    + body.length + "\\r\\nConnection: close\\r\\n\\r\\n";
                            out.write(hdr.getBytes(StandardCharsets.US_ASCII));
                            out.write(body);
                        }
                        out.flush();
                    } catch (IOException ignored) {
                        return;
                    }
                }
            });
            server.setDaemon(true);
            server.start();

            URL.setURLStreamHandlerFactory(proto -> {
                if (!"https".equals(proto)) return null;
                return new URLStreamHandler() {
                    @Override protected URLConnection openConnection(URL u) throws IOException {
                        return new URL("http://127.0.0.1:" + port + u.getFile()).openConnection();
                    }
                };
            });

            status.set(200);
            Object ansEmpty = feed.invoke(null, ctx, "", "0.12.0");
            check(ansEmpty != null, "expected 200 feed answer for empty ETag");
            check(seenHeader.get() == null,
                    "expected no If-None-Match header for empty ETag, got: " + seenHeader.get());

            status.set(304);
            try {
                feed.invoke(null, ctx, "", "0.12.0");
                throw new AssertionError("304 with empty ETag must not return null cache hit");
            } catch (InvocationTargetException e) {
                check(e.getCause() instanceof IOException && "HTTP 304".equals(e.getCause().getMessage()),
                        "unexpected exception for 304 with empty ETag: " + e.getCause());
            }

            status.set(304);
            Object ansWeak = feed.invoke(null, ctx, weak, "0.12.0");
            check(ansWeak == null, "expected 304 cache hit for valid weak ETag");
            check(weak.equals(seenHeader.get()),
                    "expected weak ETag in If-None-Match, got: " + seenHeader.get());

            server.join(5000);
            System.out.println("UpdateCheckEtagTest: ok");
        } finally {
            ss.close();
            deleteRec(tmp.toFile());
        }
    }
}
"""


class UpdateCheckEtagHostTest(unittest.TestCase):
    def test_empty_and_legacy_null_etags(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            sources = []
            for fq, body in STUBS.items():
                pkg, cls = fq.rsplit(".", 1)
                extends = " extends android.content.Context" if fq == "android.app.Activity" else ""
                p = root / Path(*pkg.split(".")) / f"{cls}.java"
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(f"package {pkg};\npublic class {cls}{extends} {{\n{body}\n}}\n")
                sources.append(str(p))

            sp = root / "android/content/SharedPreferences.java"
            sp.write_text(SHARED_PREFS)
            sources.append(str(sp))

            panel_dir = root / "dev/idroid/panel"
            panel_dir.mkdir(parents=True, exist_ok=True)
            for cls, body in EXTRA_PANEL.items():
                p = panel_dir / f"{cls}.java"
                p.write_text(f"package dev.idroid.panel;\nclass {cls} {{\n{body}\n}}\n")
                sources.append(str(p))

            harness = panel_dir / "UpdateCheckEtagTest.java"
            harness.write_text(HARNESS)
            sources.append(str(harness))
            for name in ("UpdateCheck.java", "UpdateFeed.java", "UpdateSite.java", "UpdateVersion.java"):
                sources.append(str(PANEL / name))

            out = root / "classes"
            out.mkdir()
            subprocess.run(
                ["javac", "--release", "8", "-Xlint:-options", "-d", str(out), *sources],
                check=True,
            )
            res = subprocess.run(
                ["java", "-cp", str(out), "dev.idroid.panel.UpdateCheckEtagTest"],
                check=True,
                capture_output=True,
                text=True,
            )
            self.assertIn("UpdateCheckEtagTest: ok", res.stdout)


if __name__ == "__main__":
    unittest.main()
