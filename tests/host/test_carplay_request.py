# SPDX-License-Identifier: GPL-3.0-or-later
"""Replay the panel's CarPlay request lifecycle without Android, a radio or sockets."""

from pathlib import Path
import subprocess
import tempfile
import unittest

from test_wifi_link import PANEL, STUBS as WIFI_STUBS


STUBS = dict(WIFI_STUBS)
del STUBS["dev.idroid.panel.CarPlay"]
STUBS.update({
    "dev.idroid.panel.Device": """
        static final Device PHONE = new Device();
        static Device current(android.content.Context c) { return PHONE; }
    """,
    "dev.idroid.panel.BluetoothLink": "static boolean supported(android.content.Context c) { return true; }",
    "dev.idroid.panel.WifiLink": """
        static int announced;
        static void refresh() { announced = CarPlay.requestSession(); }
        static java.io.File socketPath(android.content.Context c) { return new java.io.File("unused"); }
    """,
    "dev.idroid.panel.LocationLink": """
        static int routeChanges;
        static void onCarPlayRouteChanged() { ++routeChanges; }
    """,
    "android.os.Looper": "public static Looper getMainLooper() { return new Looper(); }",
    "android.os.Handler": """
        public static final java.util.List<Runnable> delayed = new java.util.ArrayList<>();
        public static final java.util.List<Long> delays = new java.util.ArrayList<>();
        public Handler(Looper looper) {}
        public boolean post(Runnable r) { r.run(); return true; }
        public boolean postDelayed(Runnable r, long delay) {
            delayed.add(r);
            delays.add(delay);
            return true;
        }
        public void removeCallbacks(Runnable r) {
            int idx = delayed.indexOf(r);
            if (idx >= 0) {
                delayed.remove(idx);
                delays.remove(idx);
            }
        }
        public static void runLastDelayed() {
            int idx = delayed.size() - 1;
            if (idx < 0) throw new AssertionError("no delayed runnable");
            Runnable r = delayed.remove(idx);
            delays.remove(idx);
            r.run();
        }
    """,
    "android.net.wifi.WifiNetworkSpecifier": """
        public static String lastSsid;
        public static boolean lastHidden;
        public static boolean lastWpa3;
        public static int[] lastChannels;
        public static WifiNetworkSpecifier lastBuilt;
        public final String ssid;
        public final boolean hidden;
        public final boolean wpa3;
        public WifiNetworkSpecifier(String ssid, boolean hidden, boolean wpa3) {
            this.ssid = ssid;
            this.hidden = hidden;
            this.wpa3 = wpa3;
        }
        public static class Builder {
            private String ssid;
            private boolean hidden;
            private boolean wpa3;
            private int[] channels;
            public Builder setPreferredChannelsFrequenciesMhz(int[] mhz) { channels = mhz; return this; }
            public Builder setSsid(String s) { ssid = s; return this; }
            public Builder setWpa2Passphrase(String s) { wpa3 = false; return this; }
            public Builder setWpa3Passphrase(String s) { wpa3 = true; return this; }
            public Builder setIsHiddenSsid(boolean h) { hidden = h; return this; }
            public WifiNetworkSpecifier build() {
                lastSsid = ssid;
                lastHidden = hidden;
                lastWpa3 = wpa3;
                lastChannels = channels;
                lastBuilt = new WifiNetworkSpecifier(ssid, hidden, wpa3);
                return lastBuilt;
            }
        }
    """,
    "android.net.wifi.WifiManager": """
        public static final int STATUS_LOCAL_ONLY_CONNECTION_FAILURE_UNKNOWN = 0;
        public static final int STATUS_LOCAL_ONLY_CONNECTION_FAILURE_ASSOCIATION = 1;
        public static final int STATUS_LOCAL_ONLY_CONNECTION_FAILURE_AUTHENTICATION = 2;
        public static final int STATUS_LOCAL_ONLY_CONNECTION_FAILURE_IP_PROVISIONING = 3;
        public static final int STATUS_LOCAL_ONLY_CONNECTION_FAILURE_NOT_FOUND = 4;
        public static final int STATUS_LOCAL_ONLY_CONNECTION_FAILURE_NO_RESPONSE = 5;
        public static final int STATUS_LOCAL_ONLY_CONNECTION_FAILURE_USER_REJECT = 6;
        public interface LocalOnlyConnectionFailureListener {
            void onConnectionFailed(WifiNetworkSpecifier spec, int failureReason);
        }
        public LocalOnlyConnectionFailureListener failureListener;
        public void addLocalOnlyConnectionFailureListener(java.util.concurrent.Executor e,
                LocalOnlyConnectionFailureListener l) { failureListener = l; }
        public void removeLocalOnlyConnectionFailureListener(LocalOnlyConnectionFailureListener l) {
            if (failureListener == l) failureListener = null;
        }
        public void fireFailure(WifiNetworkSpecifier spec, int reason) {
            if (failureListener != null) failureListener.onConnectionFailed(spec, reason);
        }
    """,
    "android.net.Network": "public void bindSocket(java.io.FileDescriptor fd) { throw new AssertionError(); }",
    "android.net.RouteInfo": """
        public java.net.InetAddress getGateway() { return null; }
    """,
    "android.net.LinkAddress": """
        public java.net.InetAddress getAddress() {
            try { return java.net.InetAddress.getByAddress(new byte[]{(byte)192,0,2,2}); }
            catch (Exception e) { throw new AssertionError(e); }
        }
        public int getPrefixLength() { return 24; }
    """,
    "android.net.LinkProperties": """
        public java.util.List<LinkAddress> getLinkAddresses() {
            return java.util.Collections.singletonList(new LinkAddress());
        }
        public java.net.Inet4Address getDhcpServerAddress() {
            try { return (java.net.Inet4Address) java.net.InetAddress.getByAddress(new byte[]{(byte)192,0,2,1}); }
            catch (Exception e) { throw new AssertionError(e); }
        }
        public java.util.List<RouteInfo> getRoutes() {
            return java.util.Collections.emptyList();
        }
    """,
    "android.net.LocalServerSocket": """
        public LocalServerSocket(java.io.FileDescriptor fd) throws java.io.IOException {}
        public LocalSocket accept() throws java.io.IOException { throw new java.io.IOException(); }
        public void close() throws java.io.IOException {}
    """,
    "android.system.OsConstants": "public static final int ENOENT=2, SHUT_RDWR=2; public static boolean S_ISSOCK(int m){return false;}",
    "android.system.ErrnoException": "public int errno = OsConstants.ENOENT;",
    "android.system.StructStat": "public int st_mode, st_uid;",
    "android.system.Os": """
        public static StructStat lstat(String p) throws ErrnoException { throw new ErrnoException(); }
        public static StructStat fstat(java.io.FileDescriptor fd) throws ErrnoException { throw new AssertionError(); }
        public static void close(java.io.FileDescriptor fd) throws ErrnoException { throw new AssertionError(); }
        public static void shutdown(java.io.FileDescriptor fd, int how) throws ErrnoException {}
    """,
})
STUBS["android.content.Context"] = STUBS["android.content.Context"].replace(
    "public final ConnectivityManager cm = new ConnectivityManager();",
    """public final ConnectivityManager cm = new ConnectivityManager();
    public final android.net.wifi.WifiManager wm = new android.net.wifi.WifiManager();"""
).replace(
    "if (type == ConnectivityManager.class) return type.cast(cm);",
    """if (type == ConnectivityManager.class) return type.cast(cm);
    if (type == android.net.wifi.WifiManager.class) return type.cast(wm);"""
)
STUBS["android.util.Log"] += "public static int i(String t, String s) { return 0; }"
STUBS["android.net.wifi.WifiManager"] += """
    public MulticastLock lastMulticastLock;
    public static class MulticastLock {
        private boolean held;
        public void setReferenceCounted(boolean refCounted) {}
        public void acquire() { held = true; }
        public void release() { held = false; }
        public boolean isHeld() { return held; }
    }
    public MulticastLock createMulticastLock(String tag) { return lastMulticastLock = new MulticastLock(); }
"""
STUBS["android.net.LocalSocket"] += """
    public static final int SOCKET_STREAM = 1;
    public LocalSocket(int type) {}
    public void bind(LocalSocketAddress addr) {}
    public java.io.FileDescriptor getFileDescriptor() { return new java.io.FileDescriptor(); }
    public java.io.FileDescriptor[] getAncillaryFileDescriptors() { return null; }
    public void setSoTimeout(int ms) {}
"""
STUBS["android.net.NetworkCapabilities"] += "public static final int TRANSPORT_VPN=4, NET_CAPABILITY_INTERNET=12;"
STUBS["android.net.NetworkRequest"] = STUBS["android.net.NetworkRequest"].replace(
    "public static class Builder {", """public static class Builder {
        public Builder removeCapability(int c) { return this; }
        public Builder setNetworkSpecifier(android.net.wifi.WifiNetworkSpecifier spec) { return this; }""")
STUBS["android.net.ConnectivityManager"] = STUBS["android.net.ConnectivityManager"].replace(
    "public static class NetworkCallback {", """public static class NetworkCallback {
        public void onUnavailable() {}""") + """
    public int requests;
    public void requestNetwork(NetworkRequest r, NetworkCallback c, android.os.Handler h, int ms) {
        ++requests;
        registerNetworkCallback(r, c);
    }
"""

DRIVER = """package dev.idroid.panel;
import android.content.Context;
import android.net.*;
import android.net.ConnectivityManager.NetworkCallback;
import java.util.Arrays;

public class RequestReplay {
    static Context app = new Context();
    static ConnectivityManager cm = app.cm;
    static Network wifi = new Network();

    static void check(boolean ok) { if (!ok) throw new AssertionError(); }

    static int select(BluetoothHandoff.Target target) {
        WifiLink.announced = 0;
        target.handoff("test", "test-only", "192.0.2.1", 7000);
        int session = CarPlay.requestSession();
        check(session != 0 && WifiLink.announced == session && cm.registered.isEmpty());
        return session;
    }

    static void ready(NetworkCallback callback) {
        callback.onAvailable(wifi);
        callback.onCapabilitiesChanged(wifi, new NetworkCapabilities());
        callback.onLinkPropertiesChanged(wifi, new LinkProperties());
    }

    public static void main(String[] args) {
        check(CarPlay.requestSession() == 0 && CarPlay.handoffTarget() == null);
        CarPlay.configure(app, true);
        BluetoothHandoff.Target firstBoot = CarPlay.handoffTarget();
        firstBoot.handoff("test", "test-only", null, 0);
        check(CarPlay.requestSession() == 0 && cm.requests == 0 && !firstBoot.joining() && !firstBoot.requested());
        BluetoothHandoff.Target first = CarPlay.handoffTarget();
        check(!first.requested());
        int cancelled = select(first);
        check(first.requested());
        CarPlay.leave(cancelled);
        CarPlay.approve(cancelled);
        first.handoff("test", "test-only", "192.0.2.1", 7000); // retransmission after cancellation
        check(CarPlay.requestSession() == 0 && cm.requests == 0 && !first.joining());

        // The accessory's link may outlast the panel's focus from approval
        // until its own request ends, never before or after.
        BluetoothHandoff.Target second = CarPlay.handoffTarget();
        int pending = select(second);
        check(pending != cancelled && !first.joining() && !second.joining());
        CarPlay.approve(cancelled);
        CarPlay.leave(cancelled);
        check(cm.requests == 0 && CarPlay.requestSession() == pending);
        CarPlay.approve(pending);
        CarPlay.approve(pending);
        check(cm.requests == 1 && cm.registered.size() == 1 && second.joining() && !first.joining());
        NetworkCallback old = cm.callback;
        old.onAvailable(wifi);
        old.onCapabilitiesChanged(wifi, new NetworkCapabilities());
        check(CarPlay.route() == null);
        CarPlay.leave(pending); // still waiting for the first IPv4 address
        check(CarPlay.requestSession() == 0 && cm.registered.isEmpty() && !second.joining());
        ready(old);
        check(CarPlay.route() == null);

        BluetoothHandoff.Target third = CarPlay.handoffTarget();
        int next = select(third);
        check(next != pending);
        CarPlay.approve(next);
        NetworkCallback current = cm.callback;
        ready(old); // even a reused Android Network must belong to the right callback
        check(CarPlay.route() == null);
        ready(current);
        check(CarPlay.route() != null && CarPlay.route().network == wifi && CarPlay.route().session == next);
        android.net.wifi.WifiManager wm = app.getSystemService(android.net.wifi.WifiManager.class);
        check(wm.lastMulticastLock != null && wm.lastMulticastLock.isHeld());
        int changesBeforeStop = LocationLink.routeChanges;
        check(changesBeforeStop > 0);
        CarPlay.leave(pending);
        CarPlay.approve(pending);
        old.onLost(wifi);
        old.onUnavailable();
        check(cm.requests == 2 && cm.callback == current && CarPlay.route() != null);
        check(third.joining() && !second.joining());
        CarPlay.stop();
        check(CarPlay.requestSession() == 0 && cm.registered.isEmpty() && !third.joining()
                && LocationLink.routeChanges > changesBeforeStop);
        check(!wm.lastMulticastLock.isHeld());
        CarPlay.configure(app, true);
        firstBoot.handoff("test", "test-only", "192.0.2.1", 7000);
        ready(current);
        check(CarPlay.requestSession() == 0 && CarPlay.route() == null && cm.requests == 2);
        BluetoothHandoff.Target declined = CarPlay.handoffTarget();
        CarPlay.approve(select(declined));
        check(declined.joining());
        cm.callback.onUnavailable(); // cancelled in Android's prompt, or timed out
        check(!declined.joining() && CarPlay.requestSession() == 0);

        BluetoothHandoff.Target lost = CarPlay.handoffTarget();
        CarPlay.approve(select(lost));
        ready(cm.callback);
        check(lost.joining() && wm.lastMulticastLock != null && wm.lastMulticastLock.isHeld());
        cm.callback.onLost(wifi);
        check(!lost.joining() && CarPlay.route() == null && !wm.lastMulticastLock.isHeld());

        // A request for another network ends the active link, and the lock with it.
        BluetoothHandoff.Target replaced = CarPlay.handoffTarget();
        CarPlay.approve(select(replaced));
        ready(cm.callback);
        check(CarPlay.route() != null && wm.lastMulticastLock.isHeld());
        CarPlay.handoffTarget().handoff("DIRECT-OTHER", "pass1234", "192.0.2.9", 7000);
        check(CarPlay.route() == null && !replaced.joining() && !wm.lastMulticastLock.isHeld());
        CarPlay.leave(CarPlay.requestSession());

        // The accessory's channel is where Android looks first; none or an unknown one adds no hint.
        int[] named = {6, 0, 200};
        for (int channel : named) {
            CarPlay.handoffTarget().handoff("test", "test-only", "192.0.2.1", 7000, 2, false, channel);
            check(Arrays.equals(android.net.wifi.WifiNetworkSpecifier.lastChannels,
                    channel == 6 ? new int[]{2437} : null));
            CarPlay.leave(CarPlay.requestSession());
        }

        // Factory mode: immediateFactory (0x1d01 without 0x4301) queues immediately with
        // hidden=false; retryable AP failure backs off 1500 ms, then flips hidden=true, then
        // WPA3->WPA2 fallback, auto-discovers peer via DHCP server, and remembers lastReadyHidden.
        // Target.joining() must stay true across every retry step, including while a retry
        // Request is waiting for the guest's approval again, and turn false when lost or ended.
        android.os.Handler.delayed.clear();
        android.os.Handler.delays.clear();
        BluetoothHandoff.Target factory = CarPlay.handoffTarget();
        factory.handoff("DIRECT-OEM", "pass1234", null, 0, 3, true, 36);
        int fs1 = CarPlay.requestSession();
        check(fs1 != 0 && !factory.joining()
                && !android.net.wifi.WifiNetworkSpecifier.lastHidden
                && android.net.wifi.WifiNetworkSpecifier.lastWpa3);
        CarPlay.approve(fs1);
        check(factory.joining());
        NetworkCallback cb1 = cm.callback;
        app.wm.fireFailure(android.net.wifi.WifiNetworkSpecifier.lastBuilt,
                android.net.wifi.WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_NOT_FOUND);
        cb1.onUnavailable();
        check(factory.joining());
        check(android.os.Handler.delays.get(android.os.Handler.delays.size() - 1) == 1500L);
        android.os.Handler.runLastDelayed();
        int fs2 = CarPlay.requestSession();
        check(fs2 != fs1 && factory.joining()
                && !android.net.wifi.WifiNetworkSpecifier.lastHidden
                && android.net.wifi.WifiNetworkSpecifier.lastWpa3);
        CarPlay.approve(fs2);
        check(factory.joining());
        NetworkCallback cb2 = cm.callback;
        // Reverse order: onUnavailable arrives before onConnectionFailed(ASSOCIATION).
        cb2.onUnavailable();
        check(CarPlay.requestSession() == fs2 && factory.joining());
        app.wm.fireFailure(android.net.wifi.WifiNetworkSpecifier.lastBuilt,
                android.net.wifi.WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_ASSOCIATION);
        int fs3 = CarPlay.requestSession();
        check(fs3 != fs2 && factory.joining()
                && android.net.wifi.WifiNetworkSpecifier.lastHidden
                && android.net.wifi.WifiNetworkSpecifier.lastWpa3);
        CarPlay.approve(fs3);
        check(factory.joining());
        NetworkCallback cb3 = cm.callback;
        app.wm.fireFailure(android.net.wifi.WifiNetworkSpecifier.lastBuilt,
                android.net.wifi.WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_AUTHENTICATION);
        cb3.onUnavailable();
        int fs4 = CarPlay.requestSession();
        check(fs4 != fs3 && factory.joining()
                && Arrays.equals(android.net.wifi.WifiNetworkSpecifier.lastChannels, new int[]{5180})
                && !android.net.wifi.WifiNetworkSpecifier.lastHidden
                && !android.net.wifi.WifiNetworkSpecifier.lastWpa3);
        CarPlay.approve(fs4);
        check(factory.joining());
        NetworkCallback cb4 = cm.callback;
        ready(cb4);
        check(CarPlay.route() != null && CarPlay.route().session == fs4 && factory.joining());
        cb4.onLost(wifi);
        check(CarPlay.route() == null && CarPlay.requestSession() == 0 && !factory.joining());

        // Exhausting all factory retries must turn joining() false.
        android.os.Handler.delayed.clear();
        android.os.Handler.delays.clear();
        BluetoothHandoff.Target exhausted = CarPlay.handoffTarget();
        exhausted.handoff("DIRECT-OEM", "pass1234", null, 0, 2, true);
        int ex1 = CarPlay.requestSession();
        check(ex1 != 0 && !exhausted.joining());
        CarPlay.approve(ex1);
        check(exhausted.joining());
        app.wm.fireFailure(android.net.wifi.WifiNetworkSpecifier.lastBuilt,
                android.net.wifi.WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_NOT_FOUND);
        cm.callback.onUnavailable();
        check(exhausted.joining());
        android.os.Handler.runLastDelayed(); // retryStep=1
        int ex2 = CarPlay.requestSession();
        check(ex2 != ex1 && exhausted.joining());
        CarPlay.approve(ex2);
        app.wm.fireFailure(android.net.wifi.WifiNetworkSpecifier.lastBuilt,
                android.net.wifi.WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_NOT_FOUND);
        cm.callback.onUnavailable(); // retryStep=2 immediately
        int ex3 = CarPlay.requestSession();
        check(ex3 != ex2 && exhausted.joining());
        CarPlay.approve(ex3);
        app.wm.fireFailure(android.net.wifi.WifiNetworkSpecifier.lastBuilt,
                android.net.wifi.WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_NOT_FOUND);
        cm.callback.onUnavailable(); // WPA2 retries exhausted
        check(CarPlay.requestSession() == 0 && cm.registered.isEmpty() && !exhausted.joining());

        // Guest leaving while a retry request is still awaiting approval must turn joining() false.
        android.os.Handler.delayed.clear();
        android.os.Handler.delays.clear();
        BluetoothHandoff.Target leftOnRetry = CarPlay.handoffTarget();
        leftOnRetry.handoff("DIRECT-OEM", "pass1234", null, 0, 2, true);
        int lr1 = CarPlay.requestSession();
        CarPlay.approve(lr1);
        app.wm.fireFailure(android.net.wifi.WifiNetworkSpecifier.lastBuilt,
                android.net.wifi.WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_NOT_FOUND);
        cm.callback.onUnavailable();
        android.os.Handler.runLastDelayed();
        int lr2 = CarPlay.requestSession();
        check(lr2 != lr1 && leftOnRetry.joining());
        CarPlay.leave(lr2);
        check(CarPlay.requestSession() == 0 && !leftOnRetry.joining());

        // User rejection must stop retries immediately and turn joining() false.
        int requestsBeforeReject = cm.requests;
        BluetoothHandoff.Target rejectedTarget = CarPlay.handoffTarget();
        rejectedTarget.handoff("DIRECT-OEM", "pass1234", null, 0, 3, true);
        int fsReject = CarPlay.requestSession();
        check(fsReject != 0 && !rejectedTarget.joining());
        CarPlay.approve(fsReject);
        check(cm.requests == requestsBeforeReject + 1 && rejectedTarget.joining());
        NetworkCallback cbReject = cm.callback;
        app.wm.fireFailure(android.net.wifi.WifiNetworkSpecifier.lastBuilt,
                android.net.wifi.WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_USER_REJECT);
        cbReject.onUnavailable();
        check(CarPlay.requestSession() == 0 && cm.registered.isEmpty()
                && cm.requests == requestsBeforeReject + 1 && !rejectedTarget.joining());

        // Unexplained onUnavailable (no retryable reason within 200 ms) releases and turns joining() false.
        android.os.Handler.delayed.clear();
        android.os.Handler.delays.clear();
        BluetoothHandoff.Target unexplained = CarPlay.handoffTarget();
        unexplained.handoff("DIRECT-OEM", "pass1234", null, 0, 2, true);
        int fsUnexplained = CarPlay.requestSession();
        CarPlay.approve(fsUnexplained);
        check(unexplained.joining());
        NetworkCallback cbUnexplained = cm.callback;
        cbUnexplained.onUnavailable();
        check(unexplained.joining() && android.os.Handler.delays.get(android.os.Handler.delays.size() - 1) == 200L);
        check(!android.os.Handler.delays.contains(45000L));
        android.os.Handler.runLastDelayed();
        check(CarPlay.requestSession() == 0 && cm.registered.isEmpty() && !unexplained.joining());

        // A retryable failure arriving right around the 45 s address timer must not be aborted
        // by the stale expiry callback during either the 1500 ms retry backoff or 200 ms wait.
        android.os.Handler.delayed.clear();
        android.os.Handler.delays.clear();
        BluetoothHandoff.Target lateRetry = CarPlay.handoffTarget();
        lateRetry.handoff("DIRECT-OEM", "pass1234", null, 0, 2, true);
        int lrLate1 = CarPlay.requestSession();
        check(android.os.Handler.delays.equals(java.util.Collections.singletonList(45000L)));
        CarPlay.approve(lrLate1);
        NetworkCallback cbLate1 = cm.callback;
        app.wm.fireFailure(android.net.wifi.WifiNetworkSpecifier.lastBuilt,
                android.net.wifi.WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_NOT_FOUND);
        cbLate1.onUnavailable();
        check(lateRetry.joining() && android.os.Handler.delays.equals(java.util.Collections.singletonList(1500L)));
        android.os.Handler.runLastDelayed();
        int lrLate2 = CarPlay.requestSession();
        check(lrLate2 != lrLate1 && lateRetry.joining());
        check(android.os.Handler.delays.equals(java.util.Collections.singletonList(45000L)));
        CarPlay.approve(lrLate2);
        NetworkCallback cbLate2 = cm.callback;
        cbLate2.onUnavailable();
        check(lateRetry.joining() && android.os.Handler.delays.equals(java.util.Collections.singletonList(200L)));
        app.wm.fireFailure(android.net.wifi.WifiNetworkSpecifier.lastBuilt,
                android.net.wifi.WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_ASSOCIATION);
        // retryStep == 1 posts the next join immediately (synchronously under this Handler stub).
        int lrLate3 = CarPlay.requestSession();
        check(lrLate3 != lrLate2 && lateRetry.joining());
        check(android.os.Handler.delays.equals(java.util.Collections.singletonList(45000L)));
        CarPlay.leave(lrLate3);
        check(CarPlay.requestSession() == 0 && !lateRetry.joining() && android.os.Handler.delayed.isEmpty());

        // The target counts as used only once the deferred factory join has made its request.
        android.os.Handler.delayed.clear();
        android.os.Handler.delays.clear();
        BluetoothHandoff.Target deferred = CarPlay.handoffTarget();
        deferred.handoff("DIRECT-OEM", "pass1234", null, 0, 3, false);
        check(CarPlay.requestSession() == 0 && !deferred.requested());
        android.os.Handler.runLastDelayed();
        int deferredSession = CarPlay.requestSession();
        check(deferredSession != 0 && deferred.requested()
                && android.net.wifi.WifiNetworkSpecifier.lastWpa3);
        CarPlay.leave(deferredSession);
        check(CarPlay.requestSession() == 0 && deferred.requested());

        // Deferred 800 ms factory join is superseded by a direct 0x4301 announcement.
        android.os.Handler.delayed.clear();
        android.os.Handler.delays.clear();
        BluetoothHandoff.Target mixed = CarPlay.handoffTarget();
        mixed.handoff("DIRECT-OEM", "pass1234", null, 0, 2, false);
        check(CarPlay.requestSession() == 0 && !mixed.joining()
                && android.os.Handler.delays.size() == 1 && android.os.Handler.delays.get(0) == 800L);
        mixed.handoff("DIRECT-OEM", "pass1234", "192.0.2.9", 7000, 2, false);
        int directSession = CarPlay.requestSession();
        check(directSession != 0 && !mixed.joining() && !android.os.Handler.delays.contains(800L));
        CarPlay.leave(directSession);

        // Cancelling the handoff target before the 800 ms timer fires prevents any join.
        android.os.Handler.delayed.clear();
        android.os.Handler.delays.clear();
        BluetoothHandoff.Target cancelledFactory = CarPlay.handoffTarget();
        cancelledFactory.handoff("DIRECT-OEM", "pass1234", null, 0, 2, false);
        check(android.os.Handler.delayed.size() == 1);
        cancelledFactory.cancel();
        check(android.os.Handler.delayed.isEmpty() && CarPlay.requestSession() == 0 && !cancelledFactory.joining());
        cancelledFactory.handoff("DIRECT-OEM", "pass1234", null, 0, 2, true);
        check(CarPlay.requestSession() == 0 && !cancelledFactory.joining() && !cancelledFactory.requested());

        // Reconnecting the same SSID after visible WPA2 fallback starts visible.
        int visibleReconnect = 0;
        CarPlay.handoffTarget().handoff("DIRECT-OEM", "pass1234", null, 0, 2, true);
        visibleReconnect = CarPlay.requestSession();
        check(visibleReconnect != 0 && !android.net.wifi.WifiNetworkSpecifier.lastHidden);
        CarPlay.leave(visibleReconnect);

        // Successful hidden-SSID association must be remembered on reconnection,
        // and the credential-bearing specifier must be cleared once associated so
        // late failure callbacks cannot tear down an active link.
        android.os.Handler.delayed.clear();
        android.os.Handler.delays.clear();
        BluetoothHandoff.Target hiddenFirst = CarPlay.handoffTarget();
        hiddenFirst.handoff("DIRECT-HIDDEN", "pass1234", null, 0, 2, true);
        int hs1 = CarPlay.requestSession();
        check(hs1 != 0 && !android.net.wifi.WifiNetworkSpecifier.lastHidden);
        CarPlay.approve(hs1);
        app.wm.fireFailure(android.net.wifi.WifiNetworkSpecifier.lastBuilt,
                android.net.wifi.WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_NOT_FOUND);
        cm.callback.onUnavailable();
        android.os.Handler.runLastDelayed(); // retryStep=1 (visible)
        int hs2 = CarPlay.requestSession();
        check(hs2 != hs1 && !android.net.wifi.WifiNetworkSpecifier.lastHidden);
        CarPlay.approve(hs2);
        app.wm.fireFailure(android.net.wifi.WifiNetworkSpecifier.lastBuilt,
                android.net.wifi.WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_ASSOCIATION);
        cm.callback.onUnavailable(); // retryStep=2 (hidden=true)
        int hs3 = CarPlay.requestSession();
        check(hs3 != hs2 && android.net.wifi.WifiNetworkSpecifier.lastHidden);
        android.net.wifi.WifiNetworkSpecifier hiddenSpec = android.net.wifi.WifiNetworkSpecifier.lastBuilt;
        CarPlay.approve(hs3);
        NetworkCallback hiddenCb = cm.callback;
        ready(hiddenCb);
        check(CarPlay.route() != null && CarPlay.route().session == hs3 && hiddenFirst.joining());
        // Specifier was cleared on association; late failure notifications must be ignored.
        app.wm.fireFailure(hiddenSpec,
                android.net.wifi.WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_USER_REJECT);
        check(CarPlay.route() != null && CarPlay.requestSession() == hs3 && hiddenFirst.joining());
        hiddenCb.onLost(wifi);
        check(CarPlay.route() == null && CarPlay.requestSession() == 0 && !hiddenFirst.joining());
        // Reconnecting to the same hidden SSID must start with hidden=true immediately.
        BluetoothHandoff.Target hiddenReconnect = CarPlay.handoffTarget();
        hiddenReconnect.handoff("DIRECT-HIDDEN", "pass1234", null, 0, 2, true);
        int hs4 = CarPlay.requestSession();
        check(hs4 != 0 && android.net.wifi.WifiNetworkSpecifier.lastHidden);
        CarPlay.leave(hs4);
        // A different SSID resets the initial specifier back to visible.
        CarPlay.handoffTarget().handoff("DIRECT-OTHER", "pass1234", null, 0, 2, true);
        int otherSession = CarPlay.requestSession();
        check(otherSession != 0 && !android.net.wifi.WifiNetworkSpecifier.lastHidden);
        CarPlay.leave(otherSession);

        // Reusing an active factory request from a replacement Bluetooth target transfers
        // retry ownership so the new target stays joining() across automatic retries and
        // renewed guest approval.
        android.os.Handler.delayed.clear();
        android.os.Handler.delays.clear();
        BluetoothHandoff.Target reuseOwner1 = CarPlay.handoffTarget();
        reuseOwner1.handoff("DIRECT-REUSE", "pass1234", null, 0, 2, true);
        int rs1 = CarPlay.requestSession();
        check(rs1 != 0 && !reuseOwner1.joining());
        CarPlay.approve(rs1);
        check(reuseOwner1.joining());
        app.wm.fireFailure(android.net.wifi.WifiNetworkSpecifier.lastBuilt,
                android.net.wifi.WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_NOT_FOUND);
        cm.callback.onUnavailable();
        check(reuseOwner1.joining());
        BluetoothHandoff.Target reuseOwner2 = CarPlay.handoffTarget();
        reuseOwner2.handoff("DIRECT-REUSE", "pass1234", null, 0, 2, true);
        check(CarPlay.requestSession() == rs1 && !reuseOwner1.joining() && reuseOwner2.joining());
        android.os.Handler.runLastDelayed(); // retryStep=1 awaiting renewed approval
        int rs2 = CarPlay.requestSession();
        check(rs2 != rs1 && !reuseOwner1.joining() && reuseOwner2.joining());
        CarPlay.approve(rs2);
        check(reuseOwner2.joining());
        ready(cm.callback);
        check(CarPlay.route() != null && CarPlay.route().session == rs2 && reuseOwner2.joining());
        CarPlay.leave(rs2);
        check(CarPlay.requestSession() == 0 && !reuseOwner2.joining());

        // Direct session also clears its specifier upon association.
        BluetoothHandoff.Target directClear = CarPlay.handoffTarget();
        int ds = select(directClear);
        android.net.wifi.WifiNetworkSpecifier directSpec = android.net.wifi.WifiNetworkSpecifier.lastBuilt;
        CarPlay.approve(ds);
        ready(cm.callback);
        check(CarPlay.route() != null && CarPlay.route().session == ds);
        app.wm.fireFailure(directSpec,
                android.net.wifi.WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_USER_REJECT);
        check(CarPlay.route() != null && CarPlay.requestSession() == ds && directClear.joining());
        CarPlay.leave(ds);

        // cancelDeferred() removes a pending 800 ms factory join (e.g. after an unusable IPv6 0x4301)
        // without closing the target so a later usable direct IPv4 0x4301 still works.
        android.os.Handler.delayed.clear();
        android.os.Handler.delays.clear();
        BluetoothHandoff.Target ipv6Cancel = CarPlay.handoffTarget();
        ipv6Cancel.handoff("DIRECT-IPV6", "pass1234", null, 0, 2, false);
        check(CarPlay.requestSession() == 0 && android.os.Handler.delayed.size() == 1);
        ipv6Cancel.cancelDeferred();
        check(CarPlay.requestSession() == 0 && android.os.Handler.delayed.isEmpty() && !ipv6Cancel.joining());
        ipv6Cancel.handoff("DIRECT-IPV6", "pass1234", "192.0.2.20", 7000, 2, false);
        int ds2 = CarPlay.requestSession();
        check(ds2 != 0 && "DIRECT-IPV6".equals(android.net.wifi.WifiNetworkSpecifier.lastSsid));
        CarPlay.approve(ds2);
        ipv6Cancel.cancelDeferred();
        check(CarPlay.requestSession() == ds2 && ipv6Cancel.joining());
        CarPlay.leave(ds2);

        CarPlay.stop();
        check(app.wm.failureListener == null);
    }
}
"""


class CarPlayRequestTest(unittest.TestCase):
    def test_request_lifecycle(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            base = {"ErrnoException": " extends Exception", "LocalSocket": " implements java.io.Closeable"}
            for qualified, body in STUBS.items():
                package, name = qualified.rsplit(".", 1)
                decl = f"package {package}; public class {name}{base.get(name, '')} {{{body}}}\n"
                (folder / (name + ".java")).write_text(decl)
            (folder / "RequestReplay.java").write_text(DRIVER)
            sources = [PANEL / (name + ".java") for name in
                       ("CarPlay", "CarPlayRoute", "BluetoothHandoff", "LocalSocketInput")]
            subprocess.run(["javac", "--release", "8", "-Xlint:-options", "-d", tmp,
                            *folder.glob("*.java"), *sources], check=True)
            subprocess.run(["java", "-cp", tmp, "dev.idroid.panel.RequestReplay"], check=True, timeout=15)

    def test_stop_shuts_down_blocked_bind_listener(self):
        stubs = dict(STUBS)
        stubs["android.net.LocalSocket"] = """
            public static final int SOCKET_STREAM = 1;
            public static volatile LocalSocket lastBound;
            public final java.io.FileDescriptor fd = new java.io.FileDescriptor();
            public final java.util.concurrent.CountDownLatch closed = new java.util.concurrent.CountDownLatch(1);
            public final java.util.concurrent.atomic.AtomicInteger closeCount = new java.util.concurrent.atomic.AtomicInteger();
            public volatile boolean closedOutsideAcceptThread;
            public volatile String closedByThread;
            public LocalSocket(int type) {}
            public void bind(LocalSocketAddress addr) { lastBound = this; }
            public java.io.FileDescriptor getFileDescriptor() { return fd; }
            public java.io.FileDescriptor[] getAncillaryFileDescriptors() { return null; }
            public void setSoTimeout(int ms) {}
            public LocalSocket getPeerCredentials() { return this; }
            public int getUid() { return 42; }
            public java.io.InputStream getInputStream() { return new java.io.ByteArrayInputStream(new byte[0]); }
            public java.io.OutputStream getOutputStream() { return new java.io.ByteArrayOutputStream(); }
            public void close() throws java.io.IOException {
                String who = Thread.currentThread().getName();
                closedByThread = who;
                if (!"carplay-bind".equals(who)) closedOutsideAcceptThread = true;
                closeCount.incrementAndGet();
                closed.countDown();
            }
        """
        stubs["android.net.LocalServerSocket"] = """
            public static volatile LocalServerSocket lastListener;
            public final java.io.FileDescriptor fd;
            public final java.util.concurrent.CountDownLatch accepting = new java.util.concurrent.CountDownLatch(1);
            public final java.util.concurrent.CountDownLatch woken = new java.util.concurrent.CountDownLatch(1);
            public final java.util.concurrent.CountDownLatch closed = new java.util.concurrent.CountDownLatch(1);
            public final java.util.concurrent.atomic.AtomicInteger closeCount = new java.util.concurrent.atomic.AtomicInteger();
            public volatile String closedByThread;
            public volatile boolean closedOutsideAcceptThread;
            public LocalServerSocket(java.io.FileDescriptor fd) throws java.io.IOException {
                this.fd = fd;
                lastListener = this;
            }
            public LocalSocket accept() throws java.io.IOException {
                accepting.countDown();
                try {
                    if (!woken.await(5, java.util.concurrent.TimeUnit.SECONDS)) {
                        throw new AssertionError("accept() stayed blocked: shutdown(SHUT_RDWR) was not called");
                    }
                } catch (InterruptedException e) {
                    throw new AssertionError(e);
                }
                throw new java.io.IOException("shut down");
            }
            public void close() throws java.io.IOException {
                closedByThread = Thread.currentThread().getName();
                if (!"carplay-bind".equals(closedByThread)) closedOutsideAcceptThread = true;
                closeCount.incrementAndGet();
                closed.countDown();
            }
        """
        stubs["android.system.Os"] = """
            public static volatile java.io.FileDescriptor lastShutdownFd;
            public static volatile int lastShutdownHow = -1;
            public static StructStat lstat(String p) throws ErrnoException { throw new ErrnoException(); }
            public static StructStat fstat(java.io.FileDescriptor fd) throws ErrnoException { throw new AssertionError(); }
            public static void close(java.io.FileDescriptor fd) throws ErrnoException { throw new AssertionError(); }
            public static void shutdown(java.io.FileDescriptor fd, int how) throws ErrnoException {
                lastShutdownFd = fd;
                lastShutdownHow = how;
                android.net.LocalServerSocket l = android.net.LocalServerSocket.lastListener;
                if (l != null && l.fd == fd && how == OsConstants.SHUT_RDWR) l.woken.countDown();
            }
        """
        driver = """package dev.idroid.panel;
import android.content.Context;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.system.Os;
import android.system.OsConstants;
import java.util.concurrent.TimeUnit;

public class BindShutdownReplay {
    static void check(boolean ok, String msg) { if (!ok) throw new AssertionError(msg); }

    public static void main(String[] args) throws Exception {
        Context app = new Context();
        CarPlay.configure(app, true);
        BluetoothHandoff.Target target = CarPlay.handoffTarget();
        target.handoff("DIRECT-CAR", "pass1234", "192.0.2.1", 7000);
        CarPlay.approve(CarPlay.requestSession());

        LocalSocket bound = LocalSocket.lastBound;
        LocalServerSocket listener = LocalServerSocket.lastListener;
        check(bound != null && listener != null, "bind server not started");
        check(listener.accepting.await(5, TimeUnit.SECONDS), "carplay-bind did not enter accept()");

        CarPlay.stop();

        check(Os.lastShutdownFd == bound.fd && Os.lastShutdownHow == OsConstants.SHUT_RDWR,
                "stop() did not call Os.shutdown(boundFd, SHUT_RDWR)");
        check(listener.closed.await(5, TimeUnit.SECONDS), "listener was not closed after stop()");
        check(bound.closed.await(5, TimeUnit.SECONDS), "bound socket was not closed after stop()");
        check(!listener.closedOutsideAcceptThread, "listener was closed off carplay-bind thread");
        check(!bound.closedOutsideAcceptThread, "bound socket was closed off carplay-bind thread");
        check(listener.closeCount.get() == 1, "listener closeCount=" + listener.closeCount.get());
        check(bound.closeCount.get() == 1, "bound closeCount=" + bound.closeCount.get());
        check("carplay-bind".equals(listener.closedByThread), "listener closed by " + listener.closedByThread);
        check("carplay-bind".equals(bound.closedByThread), "bound closed by " + bound.closedByThread);

        // If the bind listener exits on its own (accept failure), it detaches server/bound
        // before closing so stop() does not call Os.shutdown() on a closed descriptor and a
        // subsequent handoff can start a fresh listener.
        Os.lastShutdownFd = null;
        Os.lastShutdownHow = -1;
        CarPlay.configure(app, true);
        BluetoothHandoff.Target t2 = CarPlay.handoffTarget();
        t2.handoff("DIRECT-CAR-2", "pass1234", "192.0.2.1", 7000);
        CarPlay.approve(CarPlay.requestSession());
        LocalSocket bound2 = LocalSocket.lastBound;
        LocalServerSocket listener2 = LocalServerSocket.lastListener;
        check(listener2 != listener && listener2.accepting.await(5, TimeUnit.SECONDS), "second listener not accepting");
        listener2.woken.countDown(); // simulate spontaneous accept() IOException
        check(listener2.closed.await(5, TimeUnit.SECONDS), "failed listener did not close");
        check(bound2.closed.await(5, TimeUnit.SECONDS), "failed bound socket did not close");
        // A later handoff recreates the listener instead of reusing the dead one.
        BluetoothHandoff.Target t3 = CarPlay.handoffTarget();
        t3.handoff("DIRECT-CAR-3", "pass1234", "192.0.2.2", 7000);
        CarPlay.approve(CarPlay.requestSession());
        LocalServerSocket listener3 = LocalServerSocket.lastListener;
        check(listener3 != listener2 && listener3.accepting.await(5, TimeUnit.SECONDS), "replacement listener not started");
        CarPlay.stop();
        check(listener3.closed.await(5, TimeUnit.SECONDS), "replacement listener not closed on stop");
        check(LocalSocket.lastBound.closed.await(5, TimeUnit.SECONDS), "replacement bound socket not closed on stop");
        check(!LocalSocket.lastBound.closedOutsideAcceptThread && LocalSocket.lastBound.closeCount.get() == 1,
                "replacement bound socket closed off thread or more than once");
    }
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            base = {"ErrnoException": " extends Exception", "LocalSocket": " implements java.io.Closeable"}
            for qualified, body in stubs.items():
                package, name = qualified.rsplit(".", 1)
                decl = f"package {package}; public class {name}{base.get(name, '')} {{{body}}}\n"
                (folder / (name + ".java")).write_text(decl)
            (folder / "BindShutdownReplay.java").write_text(driver)
            sources = [PANEL / (name + ".java") for name in
                       ("CarPlay", "CarPlayRoute", "BluetoothHandoff", "LocalSocketInput")]
            subprocess.run(["javac", "--release", "8", "-Xlint:-options", "-d", tmp,
                            *folder.glob("*.java"), *sources], check=True)
            subprocess.run(["java", "-cp", tmp, "dev.idroid.panel.BindShutdownReplay"], check=True, timeout=15)

    def test_failed_new_join_preserves_existing_session(self):
        stubs = dict(STUBS)
        stubs["android.net.wifi.WifiNetworkSpecifier"] = """
            public static String lastSsid;
            public static boolean lastHidden;
            public static boolean lastWpa3;
            public static int[] lastChannels;
            public static WifiNetworkSpecifier lastBuilt;
            public final String ssid;
            public final boolean hidden;
            public final boolean wpa3;
            public WifiNetworkSpecifier(String ssid, boolean hidden, boolean wpa3) {
                this.ssid = ssid;
                this.hidden = hidden;
                this.wpa3 = wpa3;
            }
            public static class Builder {
                private String ssid;
                private boolean hidden;
                private boolean wpa3;
                private int[] channels;
                private static void checkAscii(String s) {
                    for (int i = 0; i < s.length(); i++) {
                        if (s.charAt(i) > 0x7f) {
                            throw new IllegalArgumentException("passphrase is not ASCII");
                        }
                    }
                }
                public Builder setPreferredChannelsFrequenciesMhz(int[] mhz) { channels = mhz; return this; }
                public Builder setSsid(String s) { ssid = s; return this; }
                public Builder setWpa2Passphrase(String s) { checkAscii(s); wpa3 = false; return this; }
                public Builder setWpa3Passphrase(String s) { checkAscii(s); wpa3 = true; return this; }
                public Builder setIsHiddenSsid(boolean h) { hidden = h; return this; }
                public static int retryBuildCount;
                public WifiNetworkSpecifier build() {
                    if ("THROW-BUILD".equals(ssid)) {
                        throw new IllegalArgumentException("bad specifier");
                    }
                    if ("THROW-ON-RETRY".equals(ssid) && ++retryBuildCount > 1) {
                        throw new IllegalArgumentException("retry specifier failed");
                    }
                    lastSsid = ssid;
                    lastHidden = hidden;
                    lastWpa3 = wpa3;
                    lastChannels = channels;
                    lastBuilt = new WifiNetworkSpecifier(ssid, hidden, wpa3);
                    return lastBuilt;
                }
            }
        """
        stubs["dev.idroid.panel.WifiLink"] = """
            static int announced;
            static boolean failNextRefresh;
            static void refresh() {
                if (failNextRefresh) {
                    failNextRefresh = false;
                    throw new RuntimeException("refresh failed");
                }
                announced = CarPlay.requestSession();
            }
            static java.io.File socketPath(android.content.Context c) { return new java.io.File("unused"); }
        """
        driver = """package dev.idroid.panel;
import android.content.Context;
import android.net.ConnectivityManager;
import android.os.Handler;
import java.nio.charset.StandardCharsets;

public class FailedJoinReplay {
    static void check(boolean ok, String msg) { if (!ok) throw new AssertionError(msg); }

    public static void main(String[] args) {
        Context app = new Context();
        CarPlay.configure(app, true);
        BluetoothHandoff.Target active = CarPlay.handoffTarget();
        active.handoff("ACTIVE-CAR", "pass1234", "192.0.2.1", 7000);
        int activeSession = CarPlay.requestSession();
        check(activeSession != 0, "active session was not created");
        CarPlay.approve(activeSession);
        ConnectivityManager.NetworkCallback activeCb = app.cm.callback;
        check(activeCb != null && app.cm.registered.contains(activeCb), "active request was not registered");
        android.net.Network wifi = new android.net.Network();
        activeCb.onAvailable(wifi);
        activeCb.onCapabilitiesChanged(wifi, new android.net.NetworkCapabilities());
        activeCb.onLinkPropertiesChanged(wifi, new android.net.LinkProperties());
        CarPlay.Link activeRoute = CarPlay.route();
        android.net.wifi.WifiManager wm = app.getSystemService(android.net.wifi.WifiManager.class);
        check(activeRoute != null && activeRoute.session == activeSession, "active route was not published");
        check(wm.lastMulticastLock != null && wm.lastMulticastLock.isHeld(), "multicast lock was not acquired");
        check(!active.requestSpent(), "active handoff must not be spent");

        // 8 non-ASCII UTF-8 characters (16 bytes): accepted by BluetoothHandoff.text() and
        // CarPlay.join() length check, then rejected by WifiNetworkSpecifier.Builder.
        String nonAscii = "\\u00e9\\u00e9\\u00e9\\u00e9\\u00e9\\u00e9\\u00e9\\u00e9";
        check(nonAscii.length() == 8 && nonAscii.getBytes(StandardCharsets.UTF_8).length == 16,
                "bad non-ASCII passphrase fixture");
        BluetoothHandoff.Target incoming = CarPlay.handoffTarget();
        incoming.handoff("BAD-CAR", nonAscii, "192.0.2.2", 7000);
        check(CarPlay.requestSession() == activeSession, "failed retryStep=0 join cleared active session");
        check(CarPlay.route() == activeRoute, "failed retryStep=0 join cleared active route");
        check(wm.lastMulticastLock.isHeld(), "failed retryStep=0 join released multicast lock");
        check(app.cm.registered.contains(activeCb), "failed retryStep=0 join released active callback");
        check(active.joining() && !active.requestSpent(), "failed retryStep=0 join detached active handoff");
        check(!incoming.joining() && incoming.requested() && incoming.requestSpent(),
                "failed retryStep=0 handoff must be marked spent");

        // Build failure on a new SSID with retryStep=0 must also preserve active.
        BluetoothHandoff.Target buildFail = CarPlay.handoffTarget();
        buildFail.handoff("THROW-BUILD", "pass1234", "192.0.2.3", 7000);
        check(CarPlay.requestSession() == activeSession, "build failure on new SSID cleared active session");
        check(CarPlay.route() == activeRoute, "build failure on new SSID cleared active route");
        check(wm.lastMulticastLock.isHeld(), "build failure on new SSID released multicast lock");
        check(app.cm.registered.contains(activeCb), "build failure on new SSID released active callback");
        check(buildFail.requested() && buildFail.requestSpent(), "build failure handoff must be marked spent");

        // After replacing request with next, a failure in WifiLink.refresh() must release next.
        WifiLink.failNextRefresh = true;
        BluetoothHandoff.Target next = CarPlay.handoffTarget();
        next.handoff("NEXT-CAR", "pass5678", "192.0.2.4", 7000);
        check(CarPlay.requestSession() == 0, "post-install refresh failure left broken request active");
        check(!next.joining() && next.requestSpent(), "post-install refresh failure left next handoff joined");
        check(active.requestSpent(), "replaced handoff must be marked spent");

        // retryStep > 0 failure on the active handoff itself must release it (matching join() guard).
        Handler.delayed.clear();
        Handler.delays.clear();
        BluetoothHandoff.Target retry = CarPlay.handoffTarget();
        retry.handoff("THROW-ON-RETRY", "pass1234", null, 0, 2, true);
        int retrySession = CarPlay.requestSession();
        check(retrySession != 0, "retry fixture session was not created");
        CarPlay.approve(retrySession);
        ConnectivityManager.NetworkCallback retryCb = app.cm.callback;
        check(retryCb != null && app.cm.registered.contains(retryCb), "retry callback was not registered");
        android.net.wifi.WifiNetworkSpecifier badSpec = android.net.wifi.WifiNetworkSpecifier.lastBuilt;
        app.wm.fireFailure(badSpec, android.net.wifi.WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_NOT_FOUND);
        retryCb.onUnavailable();
        check(Handler.delays.get(Handler.delays.size() - 1) == 1500L, "factory retry was not scheduled");
        Handler.runLastDelayed();
        check(android.net.wifi.WifiNetworkSpecifier.Builder.retryBuildCount == 2,
                "retryStep>0 build was not attempted");
        check(CarPlay.requestSession() == 0, "retryStep>0 failure on active handoff kept stale session");
        check(!app.cm.registered.contains(retryCb), "retryStep>0 failure did not unregister active callback");
        check(!retry.joining() && retry.requestSpent(), "retryStep>0 failure left retry handoff joining");

        CarPlay.stop();
    }
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            folder = Path(tmp)
            base = {"ErrnoException": " extends Exception", "LocalSocket": " implements java.io.Closeable"}
            for qualified, body in stubs.items():
                package, name = qualified.rsplit(".", 1)
                decl = f"package {package}; public class {name}{base.get(name, '')} {{{body}}}\n"
                (folder / (name + ".java")).write_text(decl)
            (folder / "FailedJoinReplay.java").write_text(driver)
            sources = [PANEL / (name + ".java") for name in
                       ("CarPlay", "CarPlayRoute", "BluetoothHandoff", "LocalSocketInput")]
            subprocess.run(["javac", "--release", "8", "-Xlint:-options", "-d", tmp,
                            *folder.glob("*.java"), *sources], check=True)
            subprocess.run(["java", "-cp", tmp, "dev.idroid.panel.FailedJoinReplay"], check=True, timeout=15)
