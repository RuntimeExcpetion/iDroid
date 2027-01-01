# SPDX-License-Identifier: GPL-3.0-or-later
"""Replay BluetoothPairing focus and Wireless iAP listener lifecycle without Android."""

from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
PANEL = ROOT / "app" / "src" / "dev" / "idroid" / "panel"

STUBS = {
    "android.Manifest": """
        public static final class permission {
            public static final String BLUETOOTH_ADVERTISE = "android.permission.BLUETOOTH_ADVERTISE";
            public static final String BLUETOOTH_PRIVILEGED = "android.permission.BLUETOOTH_PRIVILEGED";
            public static final String BLUETOOTH_CONNECT = "android.permission.BLUETOOTH_CONNECT";
            public static final String BLUETOOTH_SCAN = "android.permission.BLUETOOTH_SCAN";
        }
    """,
    "android.content.pm.PackageManager": """
        public static final int PERMISSION_GRANTED = 0;
        public static final int PERMISSION_DENIED = -1;
    """,
    "android.content.Context": """
        public static final int RECEIVER_EXPORTED = 2;
        public int advertisePermission = android.content.pm.PackageManager.PERMISSION_GRANTED;
        public int checkSelfPermission(String p) {
            if (android.Manifest.permission.BLUETOOTH_ADVERTISE.equals(p)) return advertisePermission;
            return android.content.pm.PackageManager.PERMISSION_GRANTED;
        }
        public android.content.Intent registerReceiver(BroadcastReceiver r, IntentFilter f,
                String perm, android.os.Handler h, int flags) { return null; }
        public void unregisterReceiver(BroadcastReceiver r) {}
    """,
    "android.content.BroadcastReceiver": """
        public void onReceive(Context c, Intent i) {}
    """,
    "android.content.Intent": """
        public final String action;
        public Intent(String action) { this.action = action; }
        public Intent putExtra(String k, int v) { return this; }
        public String getAction() { return action; }
        public <T> T getParcelableExtra(String k) { return null; }
        public int getIntExtra(String k, int d) { return d; }
        public boolean getBooleanExtra(String k, boolean d) { return d; }
    """,
    "android.content.IntentFilter": """
        public IntentFilter(String action) {}
        public void addAction(String action) {}
    """,
    "android.app.Activity": """
        public boolean windowFocus = true;
        public boolean finishing, destroyed, pip;
        public int permissionRequests, discoverableRequests;
        public boolean hasWindowFocus() { return windowFocus; }
        public boolean isFinishing() { return finishing; }
        public boolean isDestroyed() { return destroyed; }
        public boolean isInPictureInPictureMode() { return pip; }
        public void requestPermissions(String[] p, int code) { ++permissionRequests; }
        public void startActivityForResult(android.content.Intent i, int code) { ++discoverableRequests; }
    """,
    "android.os.Build": """
        public static final class VERSION { public static int SDK_INT = 36; }
    """,
    "android.util.Log": """
        public static int i(String tag, String msg) { return 0; }
        public static int w(String tag, String msg) { return 0; }
        public static int w(String tag, String msg, Throwable t) { return 0; }
    """,
    "android.os.SystemClock": """
        public static long now = 1000L;
        public static long elapsedRealtime() { return now; }
    """,
    "android.os.MessageQueue": """
        public interface OnFileDescriptorEventListener {
            int EVENT_INPUT = 1;
            int onFileDescriptorEvents(java.io.FileDescriptor fd, int events);
        }
        public void addOnFileDescriptorEventListener(java.io.FileDescriptor fd, int e,
                OnFileDescriptorEventListener l) {}
        public void removeOnFileDescriptorEventListener(java.io.FileDescriptor fd) {}
    """,
    "android.os.Looper": """
        private static final Looper MAIN = new Looper();
        private final MessageQueue queue = new MessageQueue();
        public static Looper getMainLooper() { return MAIN; }
        public MessageQueue getQueue() { return queue; }
    """,
    "android.os.Handler": """
        public static final java.util.List<Runnable> delayed = new java.util.ArrayList<>();
        public static final java.util.List<Long> delays = new java.util.ArrayList<>();
        private final Looper looper;
        public Handler(Looper l) { looper = l; }
        public Looper getLooper() { return looper; }
        public boolean post(Runnable r) { r.run(); return true; }
        public boolean postDelayed(Runnable r, long delay) {
            delayed.add(r);
            delays.add(delay);
            return true;
        }
        public void removeCallbacks(Runnable r) {
            for (int i = delayed.size() - 1; i >= 0; --i) {
                if (delayed.get(i) == r) {
                    delayed.remove(i);
                    delays.remove(i);
                }
            }
        }
        public static boolean runDelay(long targetDelay) {
            for (int i = delayed.size() - 1; i >= 0; --i) {
                if (delays.get(i) == targetDelay) {
                    Runnable r = delayed.remove(i);
                    delays.remove(i);
                    r.run();
                    return true;
                }
            }
            return false;
        }
        public static boolean hasDelay(long targetDelay) {
            return delays.contains(targetDelay);
        }
    """,
    "android.net.LocalSocket": """
        public final java.io.FileDescriptor fd = new java.io.FileDescriptor();
        public volatile boolean closed;
        public java.io.FileDescriptor getFileDescriptor() { return fd; }
        public void close() throws java.io.IOException { closed = true; }
    """,
    "android.net.MacAddress": """
        private final byte[] bytes;
        private MacAddress(byte[] bytes) { this.bytes = bytes; }
        public static MacAddress fromString(String s) {
            return new MacAddress(new byte[]{1, 2, 3, 4, 5, 6});
        }
        public byte[] toByteArray() { return bytes.clone(); }
    """,
    "android.system.ErrnoException": "",
    "android.system.OsConstants": """
        public static final int POLLIN = 1;
    """,
    "android.system.StructPollfd": """
        public java.io.FileDescriptor fd;
        public short events, revents;
    """,
    "android.system.Os": """
        public static int poll(StructPollfd[] fds, int timeout) throws ErrnoException { return 0; }
        public static int read(java.io.FileDescriptor fd, byte[] b, int o, int l)
                throws ErrnoException, java.io.IOException { return 0; }
        public static int write(java.io.FileDescriptor fd, byte[] b, int o, int l)
                throws ErrnoException, java.io.IOException { return l; }
    """,
    "android.bluetooth.BluetoothClass": """
        public int getDeviceClass() { return 0x240404; }
    """,
    "android.bluetooth.EncryptionStatus": """
        public int getAlgorithm() { return 1; }
        public int getKeySize() { return 16; }
    """,
    "android.bluetooth.BluetoothDevice": """
        public static final int TRANSPORT_AUTO = 0, TRANSPORT_BREDR = 1;
        public static final int BOND_NONE = 10, BOND_BONDING = 11, BOND_BONDED = 12;
        public static final int DEVICE_TYPE_CLASSIC = 1;
        public static final int ENCRYPTION_ALGORITHM_NONE = 0, ENCRYPTION_ALGORITHM_UNKNOWN = 0;
        public static final String ACTION_BOND_STATE_CHANGED = "bond";
        public static final String ACTION_ACL_CONNECTED = "acl_conn";
        public static final String ACTION_ACL_DISCONNECTED = "acl_disc";
        public static final String ACTION_ENCRYPTION_CHANGE = "enc";
        public static final String EXTRA_DEVICE = "dev";
        public static final String EXTRA_TRANSPORT = "tr";
        public static final String EXTRA_PREVIOUS_BOND_STATE = "prev";
        public static final String EXTRA_BOND_STATE = "state";
        public static final String EXTRA_ENCRYPTION_ENABLED = "enc_en";
        public static final String EXTRA_ENCRYPTION_STATUS = "enc_st";
        public static final String EXTRA_KEY_SIZE = "ks";
        public int bondState = BOND_BONDED;
        public String name = "BMW 39293";
        public String address = "01:02:03:04:05:06";
        public BluetoothClass cls = new BluetoothClass();
        public int getBondState() { return bondState; }
        public Object getBondStatus(int t) { return new Object(); }
        public EncryptionStatus getEncryptionStatus(int t) { return new EncryptionStatus(); }
        public BluetoothClass getBluetoothClass() { return cls; }
        public String getName() { return name; }
        public String getAddress() { return address; }
        public int getType() { return DEVICE_TYPE_CLASSIC; }
        public boolean createBond(int t) { return true; }
    """,
    "android.bluetooth.BluetoothSocket": """
        public static final int TYPE_RFCOMM = 1;
        public BluetoothDevice peer = new BluetoothDevice();
        public volatile boolean connected = true;
        public volatile boolean closed;
        public BluetoothDevice getRemoteDevice() { return peer; }
        public boolean isConnected() { return connected && !closed; }
        public int getConnectionType() { return TYPE_RFCOMM; }
        public java.io.InputStream getInputStream() { return new java.io.ByteArrayInputStream(new byte[0]); }
        public java.io.OutputStream getOutputStream() { return new java.io.ByteArrayOutputStream(); }
        public void close() { closed = true; connected = false; }
    """,
    "android.bluetooth.BluetoothServerSocket": """
        public static final java.util.concurrent.BlockingQueue<BluetoothServerSocket> ready =
                new java.util.concurrent.LinkedBlockingQueue<>();
        public final java.util.concurrent.BlockingQueue<BluetoothSocket> queue =
                new java.util.concurrent.LinkedBlockingQueue<>();
        public volatile boolean closed;
        private boolean announced;
        public BluetoothSocket accept() throws java.io.IOException {
            if (!announced) {
                announced = true;
                ready.offer(this);
            }
            try {
                BluetoothSocket s = queue.take();
                if (closed || s.closed) throw new java.io.IOException("closed");
                return s;
            } catch (InterruptedException e) {
                throw new java.io.IOException(e);
            }
        }
        public void close() {
            closed = true;
            BluetoothSocket sentinel = new BluetoothSocket();
            sentinel.closed = true;
            queue.offer(sentinel);
        }
    """,
    "android.bluetooth.BluetoothAdapter": """
        public static final String ACTION_STATE_CHANGED = "state";
        public static final String EXTRA_STATE = "adapter_state";
        public static final int STATE_OFF = 10, STATE_ON = 12;
        public static final String ACTION_REQUEST_DISCOVERABLE = "discoverable";
        public static final String EXTRA_DISCOVERABLE_DURATION = "dur";
        public static final int SCAN_MODE_CONNECTABLE = 21;
        public static final int SCAN_MODE_CONNECTABLE_DISCOVERABLE = 23;
        public boolean enabled = true;
        public int scanMode = SCAN_MODE_CONNECTABLE;
        public boolean isEnabled() { return enabled; }
        public int getScanMode() { return scanMode; }
        public boolean isDiscovering() { return false; }
        public BluetoothDevice getRemoteDevice(byte[] addr) { return new BluetoothDevice(); }
        public BluetoothServerSocket listenUsingRfcommWithServiceRecord(String name, java.util.UUID uuid) {
            return new BluetoothServerSocket();
        }
    """,
    "dev.idroid.panel.Kernel": """
        static int gen = 1;
        static boolean carPlay = true;
        static int generation() { return gen; }
        static boolean carPlayBluetooth() { return carPlay; }
    """,
    "dev.idroid.panel.Device": """
        static final Device PHONE = new Device();
        static final Device WATCH = new Device();
        static Device active = PHONE;
        static Device current(android.content.Context c) { return active; }
    """,
    "dev.idroid.panel.BluetoothLink": """
        static android.bluetooth.BluetoothAdapter adapter = new android.bluetooth.BluetoothAdapter();
        static boolean permitted = true;
        static boolean permitted(android.content.Context c) { return permitted; }
        static android.bluetooth.BluetoothAdapter adapter(android.content.Context c) { return adapter; }
    """,
    "dev.idroid.panel.BluetoothInquiry": """
        static boolean idle(android.content.Context c, android.bluetooth.BluetoothAdapter a) { return true; }
        static int deviceClass(android.bluetooth.BluetoothClass cls) { return cls.getDeviceClass(); }
    """,
    "dev.idroid.panel.BluetoothOutput": """
        BluetoothOutput(android.content.Context c, android.bluetooth.BluetoothDevice d,
                android.net.LocalSocket s, BluetoothCarPlay.Session car) {}
        static int keySize(android.content.Context c, android.bluetooth.BluetoothDevice d) { return 16; }
        boolean focus(boolean foreground) { return foreground; }
        void stop() {}
        public void run() {}
    """,
    "dev.idroid.panel.BluetoothRfcomm": """
        interface Factory { Accessory open(GuestPort toGuest) throws java.io.IOException; }
        interface Accessory { void send(byte[] data) throws java.io.IOException; void close(); }
        interface GuestPort {
            void send(byte[] data) throws java.io.IOException;
            void disconnected() throws java.io.IOException;
        }
        static final class Reader implements Runnable {
            Reader(java.io.InputStream in, GuestPort port) {}
            void pump() {}
            public void run() {}
        }
    """,
    "dev.idroid.panel.BluetoothHandoff": """
        interface Target {
            void handoff(String ssid, String passphrase, String host, int port);
            default boolean joining() { return false; }
            default boolean requested() { return false; }
            default boolean requestSpent() { return false; }
            default void cancel() {}
        }
        BluetoothHandoff(Target t) {}
        void accept(byte[] data) {}
    """,
    "dev.idroid.panel.CarPlay": """
        static BluetoothHandoff.Target handoffTarget() { return null; }
        static Object route() { return null; }
        static int requestSession() { return 0; }
    """,
}

DRIVER = """package dev.idroid.panel;

import android.app.Activity;
import android.bluetooth.BluetoothServerSocket;
import android.bluetooth.BluetoothSocket;
import android.content.pm.PackageManager;
import android.net.LocalSocket;
import android.os.Handler;

public final class PairingReplay {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static BluetoothServerSocket awaitServer() throws Exception {
        BluetoothServerSocket srv = BluetoothServerSocket.ready.poll(3, java.util.concurrent.TimeUnit.SECONDS);
        if (srv == null) throw new AssertionError("server did not enter accept()");
        return srv;
    }

    private static void awaitCondition(java.util.function.BooleanSupplier cond, String msg) throws Exception {
        long until = System.currentTimeMillis() + 3000;
        while (!cond.getAsBoolean()) {
            if (System.currentTimeMillis() >= until) throw new AssertionError(msg);
            Thread.sleep(5);
        }
    }

    public static void main(String[] args) throws Exception {
        // 1. Focus loss without any visibility/pairing dialog must close carInquiry immediately.
        Activity act = new Activity();
        BluetoothPairing pairing = new BluetoothPairing(act);
        pairing.focus(true);
        LocalSocket ctrl1 = new LocalSocket();
        pairing.startCarInquiry(ctrl1);
        BluetoothServerSocket srv1 = awaitServer();
        check(!ctrl1.closed && !srv1.closed, "listener should be open");
        act.windowFocus = false;
        pairing.focus(false);
        check(ctrl1.closed && srv1.closed, "plain blur must close carInquiry immediately");

        // 2. Visibility dialog (DISCOVERABLE) and subsequent 45s pairing window must preserve
        //    carInquiry across focus(false) and allow bonded Wireless iAP connections while blurred.
        act.windowFocus = true;
        pairing.focus(true);
        LocalSocket ctrl2 = new LocalSocket();
        pairing.startCarInquiry(ctrl2);
        BluetoothServerSocket srv2 = awaitServer();
        LocalSocket vis2 = new LocalSocket();
        pairing.request(vis2);
        check(act.discoverableRequests == 1, "expected discoverable intent");
        // System discoverable dialog takes window focus.
        act.windowFocus = false;
        pairing.focus(false);
        check(!ctrl2.closed && !srv2.closed, "discoverable dialog blur must keep carInquiry alive");
        // User approves discoverable dialog -> enters 45s pairing window.
        pairing.result(45);
        check(!ctrl2.closed && !srv2.closed, "approved pairing window must keep carInquiry alive");
        // Another system dialog (Android pairing / PBAP permission) takes focus again while head unit connects.
        pairing.focus(false);
        check(!ctrl2.closed && !srv2.closed, "pairing window blur must keep carInquiry alive");
        BluetoothSocket bmwSock = new BluetoothSocket();
        srv2.queue.offer(bmwSock);
        awaitCondition(() -> pairing.carCandidate() != null, "inbound car socket should be accepted during pairing dialog");
        check(!bmwSock.closed, "bonded car socket must be retained across pairing dialog");
        // Regaining focus keeps the candidate ready for selection.
        act.windowFocus = true;
        pairing.focus(true);
        check(!ctrl2.closed && !bmwSock.closed && pairing.carCandidate() != null,
                "regaining focus must keep pending car connection");
        // Leaving foreground via onStop() (BluetoothPower.stop -> stopCarInquiry) still closes everything.
        pairing.stopCarInquiry();
        check(ctrl2.closed && srv2.closed && bmwSock.closed && pairing.carCandidate() == null,
                "stopCarInquiry must release listener and pending socket");
        pairing.stop();

        // 3. BLUETOOTH_ADVERTISE permission prompt + WAIT_FOCUS keeps carInquiry alive.
        act.advertisePermission = PackageManager.PERMISSION_DENIED;
        act.windowFocus = true;
        pairing.focus(true);
        LocalSocket ctrl3 = new LocalSocket();
        pairing.startCarInquiry(ctrl3);
        BluetoothServerSocket srv3 = awaitServer();
        LocalSocket vis3 = new LocalSocket();
        pairing.request(vis3);
        check(act.permissionRequests == 1, "expected advertise permission prompt");
        act.windowFocus = false;
        pairing.focus(false);
        check(!ctrl3.closed && !srv3.closed, "permission dialog blur must keep carInquiry alive");
        act.advertisePermission = PackageManager.PERMISSION_GRANTED;
        pairing.permissionResult(true); // enters WAIT_FOCUS
        check(!ctrl3.closed && !srv3.closed, "WAIT_FOCUS must keep carInquiry alive");
        act.windowFocus = true;
        pairing.focus(true); // re-prompts DISCOVERABLE
        check(act.discoverableRequests == 2, "expected discoverable intent after permission");
        act.windowFocus = false;
        pairing.focus(false);
        check(!ctrl3.closed && !srv3.closed, "follow-up discoverable blur must keep carInquiry alive");

        // 4a. Declining discoverable dialog (result(0)) followed by onResume()'s focus(false)
        //     before window focus returns must preserve the pending recheck and keep carInquiry
        //     alive once focus(true) arrives, while rejecting unguarded blurred accepts.
        pairing.result(0);
        check(vis3.closed && !ctrl3.closed && Handler.hasDelay(500L), "decline should arm 500ms focus recheck");
        // Simulate MainActivity.onResume() calling focus(false) while hasWindowFocus() is still false.
        pairing.focus(false);
        check(!ctrl3.closed && !srv3.closed && Handler.hasDelay(500L),
                "onResume focus(false) during recheck grace must keep carInquiry alive");
        // While blurred after decline, canAcceptCar() must reject any unguarded incoming socket.
        BluetoothSocket rejected = new BluetoothSocket();
        srv3.queue.offer(rejected);
        awaitCondition(() -> rejected.closed, "unguarded blurred socket after decline must be rejected");
        act.windowFocus = true;
        pairing.focus(true);
        check(!Handler.hasDelay(500L) && !ctrl3.closed && !srv3.closed,
                "regaining focus after decline must preserve carInquiry for paired cars");

        // 4b. Declining discoverable dialog without regaining focus (e.g. split-screen switch)
        //     closes carInquiry when the 500ms recheck fires, and PiP during grace closes immediately.
        LocalSocket vis4 = new LocalSocket();
        pairing.request(vis4);
        act.windowFocus = false;
        pairing.focus(false);
        pairing.result(0);
        check(!ctrl3.closed && Handler.hasDelay(500L), "expected 500ms recheck after decline");
        check(Handler.runDelay(500L), "expected 500ms runnable");
        check(ctrl3.closed && srv3.closed, "staying blurred after decline must close carInquiry");

        // 5. Entering PiP (!current()) must close carInquiry immediately during a dialog or recheck grace.
        act.windowFocus = true;
        pairing.focus(true);
        LocalSocket ctrl5 = new LocalSocket();
        pairing.startCarInquiry(ctrl5);
        BluetoothServerSocket srv5 = awaitServer();
        LocalSocket vis5 = new LocalSocket();
        pairing.request(vis5);
        act.pip = true;
        act.windowFocus = false;
        pairing.focus(false);
        check(ctrl5.closed && srv5.closed && vis5.closed, "PiP must immediately close carInquiry and pairing");
        pairing.result(0); // complete the system discoverable result from the aborted request

        act.pip = false;
        act.windowFocus = true;
        pairing.focus(true);
        LocalSocket ctrl6 = new LocalSocket();
        pairing.startCarInquiry(ctrl6);
        BluetoothServerSocket srv6 = awaitServer();
        LocalSocket vis6 = new LocalSocket();
        pairing.request(vis6);
        act.windowFocus = false;
        pairing.focus(false);
        pairing.result(0);
        check(!ctrl6.closed && Handler.hasDelay(500L), "expected recheck before PiP");
        act.pip = true;
        pairing.focus(false);
        check(ctrl6.closed && srv6.closed && !Handler.hasDelay(500L),
                "PiP during recheck grace must close carInquiry immediately");

        // 7. While a car session is live, its car reconnecting under the visibility dialog
        //    continues that session instead of becoming a new candidate.
        act.pip = false;
        act.windowFocus = true;
        pairing.focus(true);
        BluetoothSocket carSock = new BluetoothSocket();
        BluetoothCarPlay.Session live = new BluetoothCarPlay.Session(act, carSock, 16);
        live.attachOwner();
        BluetoothServerSocket reattach = awaitServer();
        LocalSocket ctrl7 = new LocalSocket();
        pairing.startCarInquiry(ctrl7);
        BluetoothServerSocket srv7 = awaitServer();
        check(reattach.closed && !srv7.closed, "the inquiry's listener replaces the session's own");
        pairing.request(new LocalSocket());
        act.windowFocus = false;
        pairing.focus(false);
        BluetoothSocket again = new BluetoothSocket();
        again.peer = carSock.peer;
        srv7.queue.offer(again);
        awaitCondition(live::consumeReattachNeeded, "the live session must take its car's new socket");
        check(!again.closed && carSock.closed && pairing.carCandidate() == null,
                "a reattached socket must not be offered for selection");
        live.close();
        pairing.stopCarInquiry();
        check(again.closed && srv7.closed, "closing the session and the inquiry releases both sockets");

        System.out.println("PairingReplay: ok");
    }
}
"""


class BluetoothPairingFocusTest(unittest.TestCase):
    def test_car_inquiry_survives_pairing_dialogs(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            base = {
                "ErrnoException": " extends Exception",
                "LocalSocket": " implements java.io.Closeable",
                "BluetoothSocket": " implements java.io.Closeable",
                "BluetoothServerSocket": " implements java.io.Closeable",
                "Activity": " extends android.content.Context",
                "BluetoothOutput": " implements Runnable",
            }
            for qualified, body in STUBS.items():
                package, name = qualified.rsplit(".", 1)
                decl = f"package {package}; public class {name}{base.get(name, '')} {{{body}}}\n"
                (folder / (name + ".java")).write_text(decl)
            (folder / "PairingReplay.java").write_text(DRIVER)
            sources = [PANEL / (name + ".java") for name in
                       ("BluetoothPairing", "BluetoothCarPlay", "BluetoothDiscovery")]
            subprocess.run(["javac", "--release", "8", "-Xlint:-options", "-d", tmp,
                            *folder.glob("*.java"), *sources], check=True)
            subprocess.run(["java", "-cp", tmp, "dev.idroid.panel.PairingReplay"], check=True, timeout=15)
