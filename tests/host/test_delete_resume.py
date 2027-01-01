# SPDX-License-Identifier: GPL-3.0-or-later
"""Start the app on what a system's deletion left when the app ended in it: the files must go."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
PANEL = ROOT / "app/src/dev/idroid/panel"


def block(source, signature):
    start = source.index(signature)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


STUBS = {
    "android/content/Context.java": """package android.content;
        public class Context {
            public static java.io.File files;
            public java.io.File getFilesDir() { return files; }
            public Context getApplicationContext() { return this; }
            public String getPackageName() { return "dev.idroid.panel"; }
            public String getString(int id, Object... a) { return id == 1 ? "freed" : "failed"; }
        }""",
    "android/app/Application.java": """package android.app;
        public class Application extends android.content.Context {
            public static String process = "dev.idroid.panel";
            public static String getProcessName() { return process; }
            public void onCreate() {}
        }""",
    "android/os/Build.java": "package android.os; public class Build { public static class VERSION { public static final int SDK_INT = 35; } }",
    "android/os/Looper.java": "package android.os; public class Looper { public static Looper getMainLooper() { return null; } }",
    "android/os/Handler.java": """package android.os;
        public class Handler {
            public static final java.util.concurrent.BlockingQueue<Runnable> posted = new java.util.concurrent.LinkedBlockingQueue<>();
            public Handler(Looper l) {}
            public boolean post(Runnable r) { return posted.add(r); }
        }""",
    "android/widget/Toast.java": """package android.widget;
        public class Toast {
            public static final int LENGTH_LONG = 1;
            public static final java.util.List<String> said = new java.util.ArrayList<>();
            private String text;
            public static Toast makeText(android.content.Context c, String s, int length) { Toast t = new Toast(); t.text = s; return t; }
            public void show() { said.add(text); }
        }""",
    "dev/idroid/panel/Stubs.java": """package dev.idroid.panel;
        class R { static class string { static final int settings_delete_system_done = 1, settings_delete_system_failed = 2; } }
        class HostPrivilege { static void init(android.content.Context c) {} }
        class Setup {
            static long freeStorage(android.content.Context c) { return 0; }
            static String bytes(long n) { return "" + n; }
        }""",
}

DRIVER = """package dev.idroid.panel;
import android.app.Application;
import android.os.Handler;
import java.io.File;
import java.nio.file.Files;
import java.util.concurrent.TimeUnit;

class DeleteResume {
    static void check(boolean ok, String what) { if (!ok) throw new AssertionError(what); }

    public static void main(String[] args) throws Exception {
        IdroidApp app = new IdroidApp();
        IdroidApp.files = new File(args[0]);
        app.onCreate();
        check(!SystemDeletion.running, "nothing was left, yet something is deleted");

        File trash = Kernel.trash(app), left = new File(trash, "iPhone14,7-root-1/System");
        check(left.mkdirs(), "no tree");
        Files.write(new File(left, "file").toPath(), new byte[1]);
        Application.process = "dev.idroid.panel:watch";
        app.onCreate();
        check(!SystemDeletion.running, ":watch deletes beside the main process");

        Application.process = "dev.idroid.panel";
        app.onCreate();
        check(SystemDeletion.running, "the app started and left the deleted system's files");
        SystemDeletion.resume(app);  // Settings opened meanwhile: one deletion, one message
        Runnable done = Handler.posted.poll(5, TimeUnit.SECONDS);
        check(done != null && !trash.exists(), "the deleted system's files are still there");
        done.run();
        check(!SystemDeletion.running, "the deletion does not end");
        check(Handler.posted.poll(200, TimeUnit.MILLISECONDS) == null, "deleted twice");
        check(android.widget.Toast.said.equals(java.util.Collections.singletonList("freed")), "said " + android.widget.Toast.said);
    }
}
"""


class DeleteResumeTest(unittest.TestCase):
    def test_app_start_frees_what_a_deletion_left(self):
        java, javac = shutil.which("java"), shutil.which("javac")
        if not java or not javac:
            self.skipTest("needs a JDK")
        deletion, kernel, install, app = (
            (PANEL / name).read_text(encoding="utf-8")
            for name in ("SystemDeletion.java", "Kernel.java", "FirmwareInstall.java", "IdroidApp.java"))
        sources = {
            "Kernel": [block(kernel, "static File trash("), block(kernel, "static boolean finishDeleting(")],
            "FirmwareInstall": [block(install, "static boolean deleteTree(")],
            "IdroidApp extends android.app.Application": [block(app, "public void onCreate(")],
        }
        with tempfile.TemporaryDirectory() as work:
            src, files = Path(work) / "src", Path(work) / "files"
            files.mkdir()
            texts = dict(STUBS)
            texts["dev/idroid/panel/SystemDeletion.java"] = deletion
            for name, parts in sources.items():
                texts[f"dev/idroid/panel/{name.split()[0]}.java"] = (
                    "package dev.idroid.panel; import android.content.Context; import android.os.Build; import java.io.File;\n"
                    f"class {name} {{\n" + "\n".join(parts) + "\n}\n")
            texts["dev/idroid/panel/DeleteResume.java"] = DRIVER
            for name, text in texts.items():
                path = src / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text, encoding="utf-8")
            subprocess.run([javac, "-encoding", "UTF-8", "-d", f"{work}/classes", *map(str, src.rglob("*.java"))], check=True)
            subprocess.run([java, "-cp", f"{work}/classes", "dev.idroid.panel.DeleteResume", str(files)],
                           check=True, timeout=60)


if __name__ == "__main__":
    unittest.main()
