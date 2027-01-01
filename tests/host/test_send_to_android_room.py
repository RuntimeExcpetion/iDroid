# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the real SendToAndroid with less room in Android's storage than a file of iOS's needs."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
PANEL = ROOT / "app/src/dev/idroid/panel"
REAL = ["SendToAndroid", "SendToAndroidState", "IpaSpace", "IpaPayload"]

STUBS = {
    "android/app/Notification.java": """package android.app;
        public class Notification {
            public String title, text; public PendingIntent open;
            public static class Builder {
                private final Notification n = new Notification();
                public Builder(android.content.Context c, String channel) {}
                public Builder setSmallIcon(int i) { return this; }
                public Builder setContentTitle(CharSequence s) { n.title = s.toString(); return this; }
                public Builder setContentText(CharSequence s) { n.text = s.toString(); return this; }
                public Builder setContentIntent(PendingIntent p) { n.open = p; return this; }
                public Builder setAutoCancel(boolean b) { return this; }
                public Notification build() { return n; }
            }
        }""",
    "android/app/NotificationChannel.java": """package android.app;
        public class NotificationChannel { public NotificationChannel(String id, CharSequence name, int i) {} }""",
    "android/app/NotificationManager.java": """package android.app;
        public class NotificationManager {
            public static final int IMPORTANCE_DEFAULT = 3;
            public static final java.util.Map<String, Notification> shown = new java.util.HashMap<>();
            public static int posts;
            public void createNotificationChannel(NotificationChannel c) {}
            public void notify(int id, Notification n) { notify(null, id, n); }
            public void notify(String tag, int id, Notification n) { posts++; shown.put(tag + ":" + id, n); }
            /** The notification of a title for a file name. */
            public static Notification find(String title, String text) {
                for (Notification n : shown.values()) if (n.title.equals(title) && n.text.equals(text)) return n;
                return null;
            }
        }""",
    "android/app/PendingIntent.java": """package android.app;
        public class PendingIntent {
            public static final int FLAG_IMMUTABLE = 1, FLAG_UPDATE_CURRENT = 2;
            private static final java.util.Map<String, PendingIntent> made = new java.util.HashMap<>();
            public android.content.Intent intent;
            /** As FLAG_UPDATE_CURRENT: the same request code and identifier are the same one, with the last intent. */
            public static PendingIntent getActivity(android.content.Context c, int r, android.content.Intent i, int f) {
                PendingIntent p = made.computeIfAbsent(r + " " + i.identifier, k -> new PendingIntent()); p.intent = i; return p;
            }
        }""",
    "android/content/ContentValues.java": """package android.content;
        public class ContentValues { public void put(String k, String v) {} public void put(String k, Integer v) {} }""",
    "android/content/ContentResolver.java": """package android.content;
        import android.net.Uri;
        import java.io.*;
        /** Android's Download folder, with `free` bytes left on the storage under it. */
        public class ContentResolver {
            public static long free, written; public static int begun, published;
            private long item;
            public Uri insert(Uri u, ContentValues v) { begun++; item = 0; return new Uri(); }
            public OutputStream openOutputStream(Uri u) {
                return new OutputStream() {
                    @Override public void write(int b) throws IOException { write(new byte[1], 0, 1); }
                    @Override public void write(byte[] b, int off, int n) throws IOException {
                        if (n > free) throw new IOException("write failed: ENOSPC (No space left on device)");
                        free -= n; item += n; written += n;
                    }
                };
            }
            public int update(Uri u, ContentValues v, String s, String[] a) { published++; return 1; }
            public int delete(Uri u, String s, String[] a) { free += item; item = 0; return 1; }
        }""",
    "android/content/Context.java": """package android.content;
        public class Context {
            public static final int MODE_PRIVATE = 0;
            private final ContentResolver resolver = new ContentResolver();
            private final SharedPreferences prefs = new SharedPreferences();
            public Context getApplicationContext() { return this; }
            public ContentResolver getContentResolver() { return resolver; }
            public SharedPreferences getSharedPreferences(String n, int m) { return prefs; }
            public String getString(int id) { return "string " + id; }
            public <T> T getSystemService(Class<T> c) { return c.cast(new android.app.NotificationManager()); }
        }""",
    "android/content/Intent.java": """package android.content;
        public class Intent {
            public static final String ACTION_VIEW = "view";
            public static final int FLAG_GRANT_READ_URI_PERMISSION = 1, FLAG_ACTIVITY_NEW_TASK = 2;
            public android.net.Uri uri; public String identifier;
            public Intent(String a) {}
            public Intent setDataAndType(android.net.Uri u, String t) { uri = u; return this; }
            public Intent setIdentifier(String s) { identifier = s; return this; }
            public Intent addFlags(int f) { return this; }
            public static Intent createChooser(Intent i, CharSequence t) { Intent c = new Intent("chooser"); c.uri = i.uri; return c; }
        }""",
    "android/content/SharedPreferences.java": """package android.content;
        import java.util.*;
        public class SharedPreferences {
            private final Map<String, Object> all = new HashMap<>();
            public long getLong(String k, long d) { return all.containsKey(k) ? (Long) all.get(k) : d; }
            @SuppressWarnings("unchecked")
            public Set<String> getStringSet(String k, Set<String> d) { return all.containsKey(k) ? (Set<String>) all.get(k) : d; }
            public Editor edit() { return new Editor(); }
            public class Editor {
                public Editor putLong(String k, long v) { all.put(k, v); return this; }
                public Editor putStringSet(String k, Set<String> v) { all.put(k, new HashSet<>(v)); return this; }
                public void apply() {}
            }
        }""",
    "android/net/Uri.java": "package android.net; public class Uri {}",
    "android/os/Build.java": "package android.os; public class Build { public static class VERSION { public static int SDK_INT = 35; } }",
    "android/os/Environment.java": """package android.os;
        public class Environment {
            public static java.io.File getExternalStorageDirectory() {
                return new java.io.File("/storage/emulated/0") {
                    private static final long serialVersionUID = 1L;
                    @Override public long getUsableSpace() { return android.content.ContentResolver.free; }
                };
            }
        }""",
    "android/os/StatFs.java": """package android.os;
        public class StatFs {
            public static boolean unreadable;
            public StatFs(String path) { if (unreadable) throw new IllegalArgumentException("Invalid path: " + path); }
            public long getAvailableBytes() { return android.content.ContentResolver.free; }
        }""",
    "android/os/FileObserver.java": """package android.os;
        public abstract class FileObserver {
            public static final int CLOSE_WRITE = 8, MOVED_TO = 128, MODIFY = 2, CREATE = 256, MOVED_FROM = 64,
                    DELETE = 512, DELETE_SELF = 1024, MOVE_SELF = 2048;
            public static FileObserver last;
            public FileObserver(String path, int mask) { last = this; }
            public void startWatching() {}
            public void stopWatching() {}
            public abstract void onEvent(int event, String path);
        }""",
    "android/os/Handler.java": """package android.os;
        public class Handler {
            public Handler(Looper l) {}
            public boolean post(Runnable r) { return true; }
            public boolean postDelayed(Runnable r, long ms) { return true; }
        }""",
    "android/os/HandlerThread.java": """package android.os;
        public class HandlerThread extends Thread { public HandlerThread(String n) {} public Looper getLooper() { return null; } }""",
    "android/os/Looper.java": "package android.os; public class Looper {}",
    "android/provider/MediaStore.java": """package android.provider;
        public class MediaStore {
            public static class MediaColumns {
                public static final String DISPLAY_NAME = "n", MIME_TYPE = "m", RELATIVE_PATH = "r", IS_PENDING = "p";
            }
            public static class Downloads { public static final android.net.Uri EXTERNAL_CONTENT_URI = new android.net.Uri(); }
        }""",
    "android/util/Log.java": """package android.util;
        public class Log {
            public static int i(String t, String m) { return 0; }
            public static int w(String t, String m) { return 0; }
            public static int w(String t, String m, Throwable e) { return 0; }
        }""",
    "android/webkit/MimeTypeMap.java": """package android.webkit;
        public class MimeTypeMap {
            public static MimeTypeMap getSingleton() { return new MimeTypeMap(); }
            public String getMimeTypeFromExtension(String e) { return null; }
        }""",
    "dev/idroid/panel/Stubs.java": """package dev.idroid.panel;
        import android.content.Context;
        import java.io.File;
        class R {
            static class string { static final int firmware_no_space = 1, send_to_android_channel = 2, send_to_android_received = 3; }
            static class drawable { static final int ic_launcher_monochrome = 1; }
        }
        enum Device { PHONE; static Device current(Context c) { return PHONE; } boolean ios() { return true; } }
        class IosFiles {
            static File storage;
            static File localStorage(Context c, Device d) { return storage; }
            static String rootsState(Context c, Device d, File s) { return ""; }
            static String rootsState(Context c) { return ""; }
            static void rootsChanged(Context c) {}
            static boolean writing(File f) { return false; }
            static boolean placeholder(File f) { return false; }
        }""",
    "dev/idroid/panel/Driver.java": """package dev.idroid.panel;
        import android.app.*;
        import android.content.*;
        import android.os.FileObserver;
        import java.io.*;
        import java.nio.file.*;
        public class Driver {
            static final int MB = 1 << 20;
            static void check(boolean ok, String what) { if (!ok) { System.out.println("FAIL " + what); System.exit(1); } }
            static String counts() { return ContentResolver.begun + " copies begun, " + ContentResolver.written / MB + " MB written"; }
            static File file(String folder, String name, int size) throws IOException {
                File f = new File(IosFiles.storage, folder + "/" + name);
                f.getParentFile().mkdirs();
                Files.write(f.toPath(), new byte[size]);
                if (folder.equals("Send to Android")) FileObserver.last.onEvent(FileObserver.CLOSE_WRITE, name);
                return f;
            }
            /** Not a byte left, which is not the same as a storage that cannot be read. */
            static void full(SendToAndroid it, java.lang.reflect.Method look) throws Exception {
                file("Send to Android", "film.mp4", MB);
                ContentResolver.free = 0;
                for (int i = 0; i < 5; i++) look.invoke(it);
                check(ContentResolver.begun == 0, "a full storage: " + counts());
                check(NotificationManager.find("string 1", "film.mp4") != null, "nobody was told that the storage is full");
                ContentResolver.free = 100 * MB;
                look.invoke(it);
                check(ContentResolver.published == 1 && NotificationManager.find("string 3", "film.mp4") != null, "with room again: " + counts());
                file("Send to Android", "next.mp4", MB);
                ContentResolver.free = 0;
                android.os.StatFs.unreadable = true;
                for (int i = 0; i < 3; i++) look.invoke(it);
                check(ContentResolver.begun > 1, "a storage that cannot be read was taken for a full one");
                System.out.println("done");
                System.exit(0);
            }
            /** Two files of one name, in the two folders. */
            static void names(SendToAndroid it, java.lang.reflect.Method look) throws Exception {
                file("Send to Android", "report.pdf", 40 * MB);
                file("Downloads", "report.pdf", 1000);
                ContentResolver.free = 30 * MB;
                for (int i = 0; i < 3; i++) look.invoke(it);
                Notification small = NotificationManager.find("string 3", "report.pdf");
                check(small != null, "the small file was not sent");
                check(NotificationManager.find("string 1", "report.pdf") != null, "the other file's notice took the place of the warning");
                android.net.Uri opens = small.open.intent.uri;
                ContentResolver.free = 100 * MB;
                for (int i = 0; i < 3; i++) look.invoke(it);
                check(ContentResolver.published == 2, "with room again: " + counts());
                check(NotificationManager.find("string 1", "report.pdf") == null, "it still says that there is no room");
                check(NotificationManager.shown.size() == 2 && small.open.intent.uri == opens, "one file's notice opens the other");
                check("Aa.pdf".hashCode() == "BB.pdf".hashCode(), "the names do not collide");
                file("Send to Android", "Aa.pdf", 1000);
                file("Send to Android", "BB.pdf", 1000);
                for (int i = 0; i < 3; i++) look.invoke(it);
                Notification a = NotificationManager.find("string 3", "Aa.pdf"), b = NotificationManager.find("string 3", "BB.pdf");
                check(a != null && b != null && a.open.intent.uri != b.open.intent.uri, "one hash: one file's notice opens the other");
                System.out.println("done");
                System.exit(0);
            }
            public static void main(String[] a) throws Exception {
                boolean download = a[0].equals("download");
                IosFiles.storage = Files.createTempDirectory("storage").toFile();
                java.lang.reflect.Constructor<SendToAndroid> make = SendToAndroid.class.getDeclaredConstructor(Context.class);
                make.setAccessible(true);
                SendToAndroid it = make.newInstance(new Context());
                java.lang.reflect.Method look = SendToAndroid.class.getDeclaredMethod("lookOnce");
                look.setAccessible(true);
                look.invoke(it);  // the first look: the mark, the folder and its watch
                Thread.sleep(20);
                if (a[0].equals("full")) full(it, look);
                if (a[0].equals("names")) names(it, look);
                File big = new File(IosFiles.storage, (download ? "Downloads" : "Send to Android") + "/film.mp4");
                File small = new File(big.getParentFile(), "note.txt");
                big.getParentFile().mkdirs();
                Files.write(big.toPath(), new byte[40 * MB]);
                Files.write(small.toPath(), new byte[1000]);
                if (!download) for (File f : new File[] {big, small}) FileObserver.last.onEvent(FileObserver.CLOSE_WRITE, f.getName());

                ContentResolver.free = 30 * MB;
                for (int i = 0; i < 20; i++) look.invoke(it);
                check(ContentResolver.published == 1, "the small file was not sent");
                check(ContentResolver.written < MB, "a file there is no room for, in 20 looks: " + counts());
                check(big.length() == 40 * MB, "the file is gone from iOS");
                check(NotificationManager.find("string 1", "film.mp4") != null, "nobody was told that there is no room");
                check(NotificationManager.posts == 2, "told " + NotificationManager.posts + " times");

                File last = new File(big.getParentFile(), "last.txt");
                Files.write(last.toPath(), new byte[1000]);
                if (!download) FileObserver.last.onEvent(FileObserver.CLOSE_WRITE, last.getName());
                ContentResolver.free = 4 * MB;
                for (int i = 0; i < 3; i++) look.invoke(it);
                check(ContentResolver.published == 2, "a small file there is room for was held back");
                ContentResolver.free = 40 * MB + 1000;  // the file, but nothing beside it
                for (int i = 0; i < 3; i++) look.invoke(it);
                check(ContentResolver.begun == 2, "the last of the storage was used up: " + counts());

                ContentResolver.free = 100 * MB;
                for (int i = 0; i < 3; i++) look.invoke(it);
                check(ContentResolver.published == 3 && ContentResolver.begun == 3, "with room again: " + counts());
                Notification n = NotificationManager.find("string 3", "film.mp4");
                check(n != null && n.open != null, "its notice does not open it");
                check(NotificationManager.find("string 1", "film.mp4") == null, "it still says that there is no room");
                check(big.exists() == download, "the source: kept for a download, taken from Send to Android");
                System.out.println("done");
                System.exit(0);
            }
        }""",
}


@unittest.skipUnless(shutil.which("javac") and shutil.which("java"), "needs a JDK")
class SendToAndroidRoomTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        src, cls.out = Path(cls.tmp.name, "src"), Path(cls.tmp.name, "out")
        for name, text in STUBS.items():
            path = src / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text, encoding="utf-8")
        files = [str(PANEL / f"{name}.java") for name in REAL] + [str(p) for p in src.rglob("*.java")]
        built = subprocess.run(["javac", "-encoding", "UTF-8", "-nowarn", "-d", str(cls.out), *files],
                               capture_output=True, text=True)
        if built.returncode:
            raise AssertionError(built.stderr)

    def drive(self, which):
        run = subprocess.run(["java", f"-Djava.io.tmpdir={self.tmp.name}", "-cp", str(self.out),
                              "dev.idroid.panel.Driver", which], capture_output=True, text=True, timeout=60)
        self.assertEqual("done\n", run.stdout, run.stderr)

    def test_safari_download(self):
        self.drive("download")

    def test_send_folder(self):
        self.drive("folder")

    def test_full_storage(self):
        self.drive("full")

    def test_same_name_in_both_folders(self):
        self.drive("names")


if __name__ == "__main__":
    unittest.main()
