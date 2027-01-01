# SPDX-License-Identifier: GPL-3.0-or-later
"""Take the Wi-Fi away under the real FirmwareDownload: it must not go on over mobile data by itself."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

STUBS = {
    "android.content.Context": """
        public android.net.ConnectivityManager cm = new android.net.ConnectivityManager();
        public Context getApplicationContext() { return this; }
        public <T> T getSystemService(Class<T> type) { return type.cast(cm); }
    """,
    "android.net.Network": "",
    "android.net.NetworkCapabilities": """
        public static final int NET_CAPABILITY_NOT_METERED = 11;
        public static final int TRANSPORT_CELLULAR = 0, TRANSPORT_VPN = 4;
        public final boolean metered;
        final int[] transports;
        public NetworkCapabilities(boolean metered, int... transports) {
            this.metered = metered;
            this.transports = transports;
        }
        public boolean hasTransport(int t) { for (int o : transports) if (o == t) return true; return false; }
        public boolean hasCapability(int c) { return c == NET_CAPABILITY_NOT_METERED && !metered; }
    """,
    "android.net.ConnectivityManager": """
        public volatile NetworkCapabilities caps;  // null: no network
        public Network getActiveNetwork() { return caps == null ? null : new Network(); }
        public volatile boolean broken;
        public NetworkCapabilities getNetworkCapabilities(Network n) {
            if (broken) throw new SecurityException();
            return caps;
        }
    """,
    "android.util.Log": """
        public static int i(String t, String m) { return 0; }
        public static int w(String t, String m) { return 0; }
        public static int w(String t, String m, Throwable e) { return 0; }
        public static int e(String t, String m, Throwable e) { return 0; }
    """,
    "dev.idroid.panel.Kernel": """
        static java.io.File home;
        static java.io.File home(android.content.Context c) { return home; }
    """,
    "dev.idroid.panel.Setup": "static long freeStorage(android.content.Context c) { return 1L << 40; }",
    "dev.idroid.panel.FirmwareConnectionChooser": "static int count = 2; static int get(android.content.Context c) { return count; }",
    "dev.idroid.panel.Device": """
        static final int SIZE = 48 << 20;
        static final Device ONE = new Device();
        String ipswUrl;
        final long ipswSize = SIZE;
        final String[] members = {"firmware.aea"};
        final long[] sizes = {SIZE};
        static Device current(android.content.Context c) { return ONE; }
        long downloadTotal() { return SIZE; }
        boolean ota() { return true; }
    """,
}

DRIVER = r"""// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;
import android.net.NetworkCapabilities;
import com.sun.net.httpserver.HttpServer;
import java.io.*;
import java.net.InetSocketAddress;
import java.nio.file.Files;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicLong;

public final class Driver {
    static final NetworkCapabilities WIFI = new NetworkCapabilities(false, 1), MOBILE = new NetworkCapabilities(true, 0),
            VPN_WIFI = new NetworkCapabilities(true, 4, 1), VPN_MOBILE = new NetworkCapabilities(true, 4, 0);
    static final AtomicLong sent = new AtomicLong();
    static volatile Runnable inFlight;  // run once, as a range is asked for and not yet answered
    static volatile int network;  // a connection made on one does not outlive it

    static void check(boolean ok, String what) {
        FirmwareDownload.Status s = FirmwareDownload.status;
        if (!ok) throw new AssertionError(what + " (phase " + s.phase + ", " + s.done + " bytes, " + s.error + ")");
    }

    /** By name: this also compiles against, and then fails on, an app without the field. */
    static boolean metered() throws Exception {
        return FirmwareDownload.Status.class.getDeclaredField("metered").getBoolean(FirmwareDownload.status);
    }

    interface Condition { boolean met(); }

    static void await(Condition c, int seconds, String what) throws Exception {
        for (long end = System.nanoTime() + seconds * 1_000_000_000L; !c.met(); Thread.sleep(10))
            check(System.nanoTime() < end, what);
    }

    /** The user is told that the network is metered, and taps: anyNetwork. An app that does not ask here has no such argument. */
    static FirmwareDownload download(Context c, boolean anyNetwork) throws Exception {
        try {
            return FirmwareDownload.class.getDeclaredConstructor(Context.class, boolean.class).newInstance(c, anyNetwork);
        } catch (NoSuchMethodException e) {
            return FirmwareDownload.class.getDeclaredConstructor(Context.class).newInstance(c);
        }
    }

    static Thread start(Context c, boolean anyNetwork) throws Exception {
        Kernel.home = Files.createTempDirectory(new File(System.getProperty("work")).toPath(), "home").toFile();
        FirmwareDownload d = download(c, anyNetwork);
        Thread t = new Thread(d::run);
        t.setDaemon(true);
        t.start();
        return t;
    }

    public static void main(String[] args) {
        try {
            test();
            System.out.println("done");
            System.exit(0);
        } catch (Throwable e) {
            e.printStackTrace();
            System.exit(1);  // the server's threads would go on
        }
    }

    static void test() throws Exception {
        HttpServer server = HttpServer.create(new InetSocketAddress("127.0.0.1", 0), 0);
        server.setExecutor(Executors.newCachedThreadPool());
        server.createContext("/", x -> {
            String[] r = x.getRequestHeaders().getFirst("Range").substring(6).split("-");
            long at = Long.parseLong(r[0]), end = Long.parseLong(r[1]);
            int mine = network;
            Runnable change = end - at > 4 ? inFlight : null;
            if (change != null) {
                inFlight = null;
                change.run();
            }
            x.getResponseHeaders().set("Content-Range", "bytes " + at + "-" + end + "/" + Device.SIZE);
            x.sendResponseHeaders(206, end - at + 1);
            byte[] magic = "AEA1".getBytes("US-ASCII"), buf = new byte[1 << 16];
            try (OutputStream out = x.getResponseBody()) {
                while (at <= end && mine == network) {
                    int n = (int) Math.min(buf.length, end - at + 1);
                    for (int i = 0; i < 4; i++) buf[i] = at == 0 ? magic[i] : 0;
                    out.write(buf, 0, n);
                    at += n;
                    sent.addAndGet(n);
                    Thread.sleep(4);
                }
            } catch (InterruptedException e) {
                throw new IOException(e);
            } finally {
                x.close();
            }
        });
        server.start();
        Device.ONE.ipswUrl = "http://127.0.0.1:" + server.getAddress().getPort() + "/firmware.aea";
        FirmwareDownload.Status s = FirmwareDownload.status;

        Context c = new Context();
        Thread run;
        for (NetworkCapabilities[] net : new NetworkCapabilities[][] {{WIFI, MOBILE}, {VPN_WIFI, VPN_MOBILE}}) {
            c.cm.caps = net[0];
            long start = sent.get();
            Thread first = start(c, false);
            await(() -> sent.get() - start > 4 << 20, 20, "the download begins on Wi-Fi");
            c.cm.caps = null;  // the Wi-Fi goes, and with it its connections
            network++;
            Thread.sleep(200);
            c.cm.caps = net[1];
            long before = sent.get();
            await(() -> s.phase == FirmwareDownload.Phase.WAITING || !first.isAlive(), 20, "it waits");
            check(sent.get() == before, (sent.get() - before) + " bytes came over mobile data unasked");
            check(metered(), "it says what it waits for");
            // Wi-Fi is back, under a VPN its app did not call unmetered.
            c.cm.caps = VPN_WIFI;
            first.join(40_000);
            check(s.phase == FirmwareDownload.Phase.DONE, "it goes on by itself on Wi-Fi");
        }

        // Tapped on Wi-Fi, which is lost before the service starts the download.
        c.cm.caps = MOBILE;
        long tapped = sent.get();
        run = start(c, false);
        Thread late = run;
        await(() -> s.phase == FirmwareDownload.Phase.WAITING || !late.isAlive(), 20, "it waits from the start");
        check(sent.get() == tapped, (sent.get() - tapped) + " bytes came over mobile data after a tap on Wi-Fi");
        c.cm.caps = WIFI;
        run.join(40_000);
        check(s.phase == FirmwareDownload.Phase.DONE, "it goes on by itself on Wi-Fi");

        // The network changes while a connection is made.
        FirmwareConnectionChooser.count = 1;
        inFlight = () -> c.cm.caps = MOBILE;
        long asked = sent.get();
        run = start(c, false);
        Thread changed = run;
        await(() -> s.phase == FirmwareDownload.Phase.WAITING || !changed.isAlive(), 20, "it waits after the change");
        check(sent.get() - asked < 8 << 20, (sent.get() - asked) + " bytes came over a connection made during the change");
        c.cm.caps = WIFI;
        run.join(40_000);
        check(s.phase == FirmwareDownload.Phase.DONE, "it goes on by itself on Wi-Fi");
        FirmwareConnectionChooser.count = 2;

        // Started on mobile data, which the guide says: the user has agreed.
        c.cm.caps = MOBILE;
        run = start(c, true);
        run.join(40_000);
        check(s.phase == FirmwareDownload.Phase.DONE, "a download started on mobile data goes on there");

        // No network that Android names is a lost connection, no metered one.
        c.cm.caps = null;
        run = start(c, false);
        run.join(40_000);
        check(s.phase == FirmwareDownload.Phase.DONE, "an unnamed network does not stop it");
        c.cm.broken = true;
        run = start(c, false);
        run.join(40_000);
        check(s.phase == FirmwareDownload.Phase.DONE, "a phone that will not say does not stop it");
    }
}
"""


class FirmwareMeteredTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("javac") and shutil.which("java"), "requires JDK")
    def test_wifi_lost_during_the_download(self):
        with tempfile.TemporaryDirectory(prefix="idroid-metered-") as directory:
            root = Path(directory)
            files = [PANEL / f"{n}.java" for n in ("FirmwareDownload", "FirmwareRange", "FirmwareChunkLog")]
            for name, body in STUBS.items():
                package, simple = name.rsplit(".", 1)
                path = root / "src" / (name.replace(".", "/") + ".java")
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(f"package {package}; public class {simple} {{ {body} }}", encoding="utf-8")
                files.append(path)
            driver = root / "src/dev/idroid/panel/Driver.java"
            driver.write_text(DRIVER, encoding="utf-8")
            files.append(driver)
            (root / "classes").mkdir()
            subprocess.run(["javac", "-nowarn", "-encoding", "UTF-8", "-d", str(root / "classes")]
                           + [str(f) for f in files], check=True)
            done = subprocess.run(["java", f"-Dwork={root}", "-cp", str(root / "classes"), "dev.idroid.panel.Driver"],
                                  capture_output=True, text=True, timeout=180)
            self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
            self.assertIn("done", done.stdout)


if __name__ == "__main__":
    unittest.main()
