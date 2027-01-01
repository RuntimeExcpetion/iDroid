// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.LinkAddress;
import android.net.LinkProperties;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.net.RouteInfo;
import android.net.wifi.WifiManager;
import android.net.wifi.WifiNetworkSpecifier;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.system.StructStat;
import android.util.Log;

import java.io.DataInputStream;
import java.io.File;
import java.io.FileDescriptor;
import java.io.IOException;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.nio.charset.StandardCharsets;
import java.util.Arrays;

/**
 * An explicitly selected, bonded accessory can hand off from RFCOMM to a
 * local-only Wi-Fi network. Android owns the association and any confirmation
 * prompt. Never change the process default network or save the passphrase.
 */
final class CarPlay {
    private static final String TAG = "iDroidCarPlay";
    private static volatile CarPlay current;
    private static int sequence;  // main handler, never zero on the wire
    private final Context app;
    private final ConnectivityManager cm;
    private final WifiManager wm;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Object joinLock = new Object();
    private volatile Request request; // written only on the main handler
    private volatile Link link;
    private WifiManager.MulticastLock multicastLock;
    private boolean failureListenerRegistered;
    private final WifiManager.LocalOnlyConnectionFailureListener failureListener = this::onLocalOnlyFailure;
    private String lastReadySsid;
    private boolean lastReadyHidden;
    private LocalSocket bound;
    private volatile LocalServerSocket server;

    static final class Link {
        final Network network;
        final NetworkCapabilities caps;
        final LinkProperties props;
        final String ssid;
        final byte[] peer;
        final int session;

        Link(Network network, NetworkCapabilities caps, LinkProperties props, String ssid,
                byte[] peer, int session) {
            this.network = network;
            this.caps = caps;
            this.props = props;
            this.ssid = ssid;
            this.peer = peer;
            this.session = session;
        }
    }

    private CarPlay(Context context) {
        app = context.getApplicationContext();
        cm = app.getSystemService(ConnectivityManager.class);
        wm = app.getSystemService(WifiManager.class);
        if (wm != null) {
            try {
                wm.addLocalOnlyConnectionFailureListener(main::post, failureListener);
                failureListenerRegistered = true;
            } catch (RuntimeException unavailable) {
                // Without this listener onUnavailable() has no failure reason
                // and releases instead of running the factory retry ladder.
                Log.w(TAG, "No local-only Wi-Fi failure reasons", unavailable);
                failureListenerRegistered = false;
            }
        }
    }

    private synchronized void acquireMulticastLock() {
        if (current != this || wm == null) return;
        try {
            if (multicastLock == null) {
                multicastLock = wm.createMulticastLock("idroid-carplay-mdns");
                multicastLock.setReferenceCounted(false);
            }
            if (!multicastLock.isHeld()) multicastLock.acquire();
        } catch (RuntimeException failure) {
            Log.w(TAG, "Unable to acquire CarPlay multicast lock");
        }
    }

    private synchronized void releaseMulticastLock() {
        if (multicastLock != null) {
            try {
                if (multicastLock.isHeld()) multicastLock.release();
            } catch (RuntimeException ignored) { }
        }
    }

    static synchronized void configure(Context c, boolean enable) {
        stop();
        if (enable && Build.VERSION.SDK_INT >= 36 && BluetoothLink.supported(c)) {
            CarPlay next = new CarPlay(c);
            if (next.cm != null) current = next;
        }
    }

    static boolean enabled(Context context) {
        return current != null && Device.current(context) == Device.PHONE;
    }

    static synchronized void stop() {
        CarPlay old = current;
        if (old == null) return;
        current = null;
        old.link = null;
        old.releaseMulticastLock();
        old.closeServer();
        old.unregisterFailureListener();
        LocationLink.onCarPlayRouteChanged();
        old.main.post(() -> old.release(old.request));
    }

    private void unregisterFailureListener() {
        if (!failureListenerRegistered || wm == null) return;
        failureListenerRegistered = false;
        try {
            wm.removeLocalOnlyConnectionFailureListener(failureListener);
        } catch (RuntimeException ignored) { }
    }

    private static boolean retryableFailureReason(int reason) {
        return reason == WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_ASSOCIATION
                || reason == WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_AUTHENTICATION
                || reason == WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_IP_PROVISIONING
                || reason == WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_NOT_FOUND
                || reason == WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_NO_RESPONSE;
    }

    private void onLocalOnlyFailure(WifiNetworkSpecifier spec, int failureReason) {
        Request req = request;
        if (current != this || req == null || !req.active() || req.pending != null
                || spec == null || req.spec == null || !spec.equals(req.spec)) return;
        req.failureSeen = true;
        if (req.unavailableWait != null) {
            main.removeCallbacks(req.unavailableWait);
            req.unavailableWait = null;
        }
        if (failureReason == WifiManager.STATUS_LOCAL_ONLY_CONNECTION_FAILURE_USER_REJECT) {
            req.userRejected = true;
            req.retryableFailure = false;
            release(req);
            return;
        }
        if (retryableFailureReason(failureReason)) {
            req.retryableFailure = true;
            if (req.unavailableSeen) req.scheduleFactoryRetry();
        } else {
            req.retryableFailure = false;
            if (req.unavailableSeen) release(req);
        }
    }

    // One-shot handoff state shared across automatic factory retries so
    // Target.joining() remains true without gaps while a replacement Request
    // is created and waits for guest approval again.
    private final class Handoff implements BluetoothHandoff.Target {
        private boolean used;
        private boolean cancelled;
        private Runnable deferredFactoryJoin;
        private Request joined;
        private volatile boolean requested;

        @Override public void handoff(String ssid, String passphrase, String host, int port) {
            handoff(ssid, passphrase, host, port, 2);
        }

        @Override public void handoff(String ssid, String passphrase, String host, int port, int security) {
            handoff(ssid, passphrase, host, port, security, false);
        }

        @Override public void handoff(String ssid, String passphrase, String host, int port, int security,
                boolean immediateFactory) {
            handoff(ssid, passphrase, host, port, security, immediateFactory, 0);
        }

        @Override public void handoff(String ssid, String passphrase, String host, int port, int security,
                boolean immediateFactory, int channel) {
            main.post(() -> {
                if (cancelled || used || current != CarPlay.this) return;
                if (host != null && port >= 1 && port <= 65535) {
                    byte[] peer = CarPlayRoute.ipv4(host);
                    if (peer == null) return;
                    if (deferredFactoryJoin != null) {
                        main.removeCallbacks(deferredFactoryJoin);
                        deferredFactoryJoin = null;
                    }
                    joinOnce(ssid, passphrase, peer, security, channel);
                    return;
                }
                if (host == null && port == 0) {
                    if (deferredFactoryJoin != null) {
                        main.removeCallbacks(deferredFactoryJoin);
                        deferredFactoryJoin = null;
                    }
                    if (immediateFactory) {
                        joinOnce(ssid, passphrase, null, security, channel);
                        return;
                    }
                    Runnable job = () -> {
                        if (cancelled || used || current != CarPlay.this) return;
                        deferredFactoryJoin = null;
                        joinOnce(ssid, passphrase, null, security, channel);
                    };
                    deferredFactoryJoin = job;
                    main.postDelayed(job, 800L);
                }
            });
        }

        private void joinOnce(String ssid, String passphrase, byte[] peer, int security, int channel) {
            used = true; // a retry after guest power-off requires another selection
            boolean hidden = peer == null && ssid.equals(lastReadySsid) && lastReadyHidden;
            join(this, ssid, passphrase, peer, hidden, security, channel, 0);
            // Other threads read this together with requestSession(), so it
            // must not become true before join() has stored the request.
            synchronized (joinLock) {
                requested = true;
            }
        }

        @Override public boolean requested() { return requested; }

        @Override public boolean requestSpent() {
            synchronized (joinLock) {
                return requested && (joined == null || !joined.active());
            }
        }

        @Override public boolean joining() {
            synchronized (joinLock) {
                Request req = joined;
                return req != null && req.active() && (req.pending == null || req.retryStep > 0);
            }
        }

        @Override public void cancelDeferred() {
            main.post(() -> {
                if (deferredFactoryJoin != null) {
                    main.removeCallbacks(deferredFactoryJoin);
                    deferredFactoryJoin = null;
                }
            });
        }

        @Override public void cancel() {
            main.post(() -> {
                cancelled = true;
                if (deferredFactoryJoin != null) {
                    main.removeCallbacks(deferredFactoryJoin);
                    deferredFactoryJoin = null;
                }
            });
        }
    }

    // Accept both direct CarPlayStartSession (0x4301 with IPv4 + port) and
    // factory head unit WiFiInformation / WiFiConfigurationInformation
    // (0x5701 / 0x5703 with SSID + passphrase only; head unit IPv4 is then
    // discovered via DHCP server / gateway on the local-only Wi-Fi link).
    // All mutable target state is serialized on the main handler.
    static BluetoothHandoff.Target handoffTarget() {
        CarPlay owner = current;
        return owner == null ? null : owner.new Handoff();
    }

    static int requestSession() {
        CarPlay owner = current;
        Request req = owner == null ? null : owner.request;
        return req != null && req.active() ? req.session : 0;
    }

    // The guest must know which request to cancel before Android can
    // associate. Delayed or repeated grants cannot start another request.
    static void approve(int session) {
        CarPlay owner = current;
        if (owner == null) return;
        owner.main.post(() -> {
            Request req = owner.request;
            if (req == null || !req.active() || req.session != session || req.pending == null) return;
            if (owner.vpnActive()) {
                owner.release(req);
                return;
            }
            NetworkRequest pending = req.pending;
            req.pending = null;
            try {
                owner.cm.requestNetwork(pending, req, owner.main, 45000);
                req.approved();
                Log.i(TAG, "Requested head unit Wi-Fi");
            } catch (RuntimeException failure) {
                Log.w(TAG, "Unable to request head unit Wi-Fi");
                owner.release(req);
            }
        });
    }

    static void leave(int session) {
        CarPlay owner = current;
        if (owner == null) return;
        owner.main.post(() -> {
            Request req = owner.request;
            if (req != null && session != 0 && req.session == session) owner.release(req);
        });
    }

    private boolean vpnActive() {
        try {
            Network active = cm.getActiveNetwork();
            if (active == null) return false;
            NetworkCapabilities caps = cm.getNetworkCapabilities(active);
            return caps == null || caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)
                    || !caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN);
        } catch (RuntimeException unavailable) {
            return true;
        }
    }

    static Link route() {
        CarPlay owner = current;
        if (owner == null) return null;
        Link route = owner.link;
        if (route == null) return null;
        if (owner.vpnActive()) {
            leave(route.session);
            return null;
        }
        return current == owner && owner.link == route ? route : null;
    }

    private void join(Handoff handoff, String ssid, String passphrase, byte[] peer, boolean hidden,
            int security, int channel, int retryStep) {
        if (current != this || vpnActive() || ssid == null || ssid.isEmpty()
                || ssid.getBytes(StandardCharsets.UTF_8).length > 32
                || passphrase == null || passphrase.length() < 8 || passphrase.length() > 63) {
            if (retryStep > 0 && request != null && request.handoff == handoff) release(request);
            return;
        }
        int effectiveSec = (security == 3 && Build.VERSION.SDK_INT >= 29) ? 3 : 2;
        if (retryStep == 0 && request != null && request.ssid.equals(ssid)
                && request.security == effectiveSec
                && Arrays.equals(request.peer, peer)) {
            synchronized (joinLock) {
                if (handoff != null) {
                    if (request.handoff != null && request.handoff != handoff) {
                        request.handoff.joined = null;
                    }
                    request.handoff = handoff;
                    handoff.joined = request;
                }
            }
            return;
        }
        Request old = request;
        Request next = null;
        try {
            WifiNetworkSpecifier.Builder specBuilder = new WifiNetworkSpecifier.Builder()
                    .setSsid(ssid);
            if (effectiveSec == 3) specBuilder.setWpa3Passphrase(passphrase);
            else specBuilder.setWpa2Passphrase(passphrase);
            if (hidden) specBuilder.setIsHiddenSsid(true);
            // Android scans this channel first and every band right after it.
            // Otherwise a missed first scan costs ten seconds or more, and a
            // receiver may not wait for the next one.
            int frequency = CarPlayRoute.frequency(channel);
            if (frequency != 0) specBuilder.setPreferredChannelsFrequenciesMhz(new int[]{frequency});
            WifiNetworkSpecifier spec = specBuilder.build();
            NetworkRequest req = new NetworkRequest.Builder()
                    .addTransportType(NetworkCapabilities.TRANSPORT_WIFI)
                    .addCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                    .removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                    .setNetworkSpecifier(spec).build();
            if (!startServer()) {
                if (old != null) release(old);
                return;
            }
            // Retain passphrase only in memory for in-flight retryable AP failures;
            // cleared on link ready or release(). Never persisted to disk.
            next = new Request(handoff, ssid, peer == null ? passphrase : null, peer, hidden,
                    effectiveSec, channel, retryStep, spec, req);
            synchronized (joinLock) {
                if (old != null && old.handoff != null && old.handoff != handoff) {
                    old.handoff.joined = null;
                }
                request = next;
                link = null;
                if (handoff != null) handoff.joined = next;
            }
            if (old != null) cleanupRequest(old);
            next.waitForAddress();
            WifiLink.refresh();
        } catch (RuntimeException | IOException failure) {
            // Framework exception messages can contain the network specifier.
            Log.w(TAG, "Unable to request head unit Wi-Fi");
            if (next != null) {
                release(next);
            } else if (retryStep > 0 && handoff != null && old != null && old.handoff == handoff) {
                release(old);
            }
        }
    }

    private void release(Request expected) {
        synchronized (joinLock) {
            if (expected == null || request != expected) return;
            if (expected.handoff != null && expected.handoff.joined == expected) {
                expected.handoff.joined = null;
            }
            request = null;
            link = null;
        }
        cleanupRequest(expected);
        LocationLink.onCarPlayRouteChanged();
        if (current == this) WifiLink.refresh();
    }

    private void cleanupRequest(Request expected) {
        releaseMulticastLock();
        main.removeCallbacks(expected.expiry);
        if (expected.pendingRetry != null) {
            main.removeCallbacks(expected.pendingRetry);
            expected.pendingRetry = null;
        }
        if (expected.unavailableWait != null) {
            main.removeCallbacks(expected.unavailableWait);
            expected.unavailableWait = null;
        }
        expected.passphrase = null;
        expected.spec = null;
        NetworkRequest hadPending = expected.pending;
        expected.pending = null;
        if (hadPending == null) {
            try { cm.unregisterNetworkCallback(expected); } catch (RuntimeException ignored) { }
        }
    }

    private static byte[] resolveFactoryPeer(LinkProperties props, byte[] local, int prefix) {
        if (Build.VERSION.SDK_INT >= 30) {
            Inet4Address dhcp = props.getDhcpServerAddress();
            if (dhcp != null) {
                byte[] addr = dhcp.getAddress();
                if (CarPlayRoute.onLink(local, prefix, addr)) return addr;
            }
        }
        for (RouteInfo route : props.getRoutes()) {
            InetAddress gw = route == null ? null : route.getGateway();
            if (gw instanceof Inet4Address) {
                byte[] addr = gw.getAddress();
                if (CarPlayRoute.onLink(local, prefix, addr)) return addr;
            }
        }
        if (prefix >= 8 && prefix <= 30) {
            int ip = ((local[0] & 255) << 24) | ((local[1] & 255) << 16)
                    | ((local[2] & 255) << 8) | (local[3] & 255);
            int mask = 0xffffffff << (32 - prefix);
            int gw = (ip & mask) | 1;
            byte[] guess = {(byte) (gw >>> 24), (byte) (gw >>> 16), (byte) (gw >>> 8), (byte) gw};
            if (CarPlayRoute.onLink(local, prefix, guess)) return guess;
        }
        return null;
    }

    private final class Request extends ConnectivityManager.NetworkCallback {
        Handoff handoff;
        final String ssid;
        String passphrase;
        final byte[] peer;
        final boolean hidden;
        final int security;
        final int channel;
        final int retryStep;
        WifiNetworkSpecifier spec;
        Network network;
        NetworkCapabilities caps;
        LinkProperties props;
        final int session;
        volatile NetworkRequest pending; // written only on the main handler
        private final Runnable expiry = () -> release(this);
        Runnable pendingRetry;
        Runnable unavailableWait;
        boolean failureSeen;
        boolean retryableFailure;
        boolean userRejected;
        boolean unavailableSeen;
        private boolean waiting;

        // Android's request timeout ends at onAvailable. An AP without a
        // usable address must not hold an association indefinitely.
        void waitForAddress() {
            if (waiting) return;
            waiting = true;
            main.postDelayed(expiry, 45000);
        }

        // The framework is not asked until the guest approves, and its own
        // prompt has a 45 s budget from requestNetwork(). Restart the address
        // deadline there so the approval wait is not spent from the same
        // timer that bounds the association.
        void approved() {
            main.removeCallbacks(expiry);
            waiting = true;
            main.postDelayed(expiry, 45000);
        }

        Request(Handoff handoff, String ssid, String passphrase, byte[] peer, boolean hidden,
                int security, int channel, int retryStep, WifiNetworkSpecifier spec, NetworkRequest pending) {
            super(ConnectivityManager.NetworkCallback.FLAG_INCLUDE_LOCATION_INFO);
            if (++sequence == 0) ++sequence;
            session = sequence;
            this.handoff = handoff;
            this.pending = pending;
            this.spec = spec;
            this.ssid = ssid;
            this.passphrase = passphrase;
            this.peer = peer;
            this.hidden = hidden;
            this.security = security;
            this.channel = channel;
            this.retryStep = retryStep;
        }

        boolean active() { return current == CarPlay.this && request == this; }

        @Override public void onAvailable(Network n) {
            if (!active() || n.equals(network)) return;
            if (network != null) {
                // A network replacement needs a new session. Never carry
                // a binding or a delayed approval across the two handles.
                release(this);
                return;
            }
            network = n;
            spec = null;
            waitForAddress();
        }

        @Override public void onLinkPropertiesChanged(Network n, LinkProperties p) {
            if (!active() || !n.equals(network)) return;
            props = p;
            publish();
        }

        @Override public void onCapabilitiesChanged(Network n, NetworkCapabilities c) {
            if (!active() || !n.equals(network)) return;
            caps = c;
            publish();
        }

        private void publish() {
            if (props == null || caps == null) return;
            if (!caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)
                    || !caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                    || caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN) || vpnActive()) {
                release(this);
                return;
            }
            boolean onLink = false;
            byte[] resolvedPeer = peer;
            for (LinkAddress addr : props.getLinkAddresses()) {
                if (addr.getAddress() instanceof Inet4Address && !addr.getAddress().isLoopbackAddress()) {
                    byte[] localIp = addr.getAddress().getAddress();
                    int prefixLen = addr.getPrefixLength();
                    if (resolvedPeer == null) {
                        resolvedPeer = resolveFactoryPeer(props, localIp, prefixLen);
                    }
                    onLink = resolvedPeer != null && CarPlayRoute.onLink(localIp, prefixLen, resolvedPeer);
                    break; // WifiLink publishes the first non-loopback IPv4 address
                }
            }
            if (onLink) {
                main.removeCallbacks(expiry);
                waiting = false;
                passphrase = null;
                spec = null;
                lastReadySsid = ssid;
                lastReadyHidden = hidden;
                acquireMulticastLock();
                if (link == null) Log.i(TAG, "Head unit network ready");
                link = new Link(network, caps, props, ssid, resolvedPeer, session);
            } else {
                link = null;
                releaseMulticastLock();
                waitForAddress();
            }
            LocationLink.onCarPlayRouteChanged();
            WifiLink.refresh();
        }

        @Override public void onLost(Network n) {
            if (active() && n.equals(network)) release(this);
        }

        void scheduleFactoryRetry() {
            if (!active() || network != null || peer != null || passphrase == null
                    || userRejected || !retryableFailure || pendingRetry != null) {
                release(this);
                return;
            }
            if (retryStep == 0) {
                // OEM head units may briefly drop the AP while moving from 2.4 GHz to 5 GHz.
                // Retry once with the same hidden flag after a short backoff before flipping it.
                Runnable job = () -> {
                    if (!active() || passphrase == null || userRejected) return;
                    join(handoff, ssid, passphrase, null, hidden, security, channel, 1);
                };
                pendingRetry = job;
                main.postDelayed(job, 1500L);
                return;
            }
            if (retryStep == 1) {
                Runnable job = () -> {
                    if (!active() || passphrase == null || userRejected) return;
                    join(handoff, ssid, passphrase, null, !hidden, security, channel, 2);
                };
                pendingRetry = job;
                main.post(job);
                return;
            }
            if (retryStep == 2 && security == 3) {
                Runnable job = () -> {
                    if (!active() || passphrase == null || userRejected) return;
                    join(handoff, ssid, passphrase, null, false, 2, channel, 3);
                };
                pendingRetry = job;
                main.post(job);
                return;
            }
            release(this);
        }

        @Override public void onUnavailable() {
            if (!active()) return;
            unavailableSeen = true;
            if (userRejected || network != null || peer != null || passphrase == null
                    || !failureListenerRegistered) {
                release(this);
                return;
            }
            // Android's request has ended without an association; do not let the stale
            // 45 s address timer cancel the 200 ms failure wait or 1500 ms factory retry.
            main.removeCallbacks(expiry);
            waiting = false;
            if (retryableFailure) {
                scheduleFactoryRetry();
                return;
            }
            if (failureSeen) {
                release(this);
                return;
            }
            // Wait briefly in case Android delivers onConnectionFailed() right after onUnavailable().
            // If no retryable AP failure arrives (e.g. user rejection or unknown), release without retry.
            Runnable wait = () -> {
                unavailableWait = null;
                if (active() && !retryableFailure) release(this);
            };
            unavailableWait = wait;
            main.postDelayed(wait, 200L);
        }
    }

    // The guest cannot name a Network or choose the app's default route.
    // Bind one unconnected descriptor from ikernel for this exact session.
    private synchronized boolean startServer() throws IOException {
        if (current != this) return false;
        if (server != null) return true;
        File path = new File(WifiLink.socketPath(app).getPath() + ".bind");
        try {
            StructStat st = Os.lstat(path.getPath());
            if (!OsConstants.S_ISSOCK(st.st_mode) || st.st_uid != android.os.Process.myUid()
                    || !path.delete()) throw new IOException("Wi-Fi socket occupied");
        } catch (ErrnoException e) {
            if (e.errno != OsConstants.ENOENT) throw new IOException(e);
        }
        LocalSocket socket = new LocalSocket(LocalSocket.SOCKET_STREAM);
        LocalServerSocket listener;
        try {
            socket.bind(new LocalSocketAddress(path.getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            listener = new LocalServerSocket(socket.getFileDescriptor());
        } catch (IOException | RuntimeException e) {
            try { socket.close(); } catch (IOException ignored) { }
            throw e;
        }
        bound = socket;
        server = listener;
        try {
            new Thread(() -> serve(socket, listener), "carplay-bind").start();
        } catch (RuntimeException e) {
            server = null;
            bound = null;
            try { listener.close(); } catch (IOException ignored) { }
            try { socket.close(); } catch (IOException ignored) { }
            throw e;
        }
        return true;
    }

    private synchronized void closeServer() {
        // Wake a blocked accept() on the listening descriptor; the listener thread owns close().
        if (bound != null) {
            try { Os.shutdown(bound.getFileDescriptor(), OsConstants.SHUT_RDWR); }
            catch (ErrnoException ignored) { }
        }
        server = null;
        bound = null;
    }

    private void serve(LocalSocket socket, LocalServerSocket listener) {
        try {
            while (current == this && server == listener) {
                LocalSocket client;
                try { client = listener.accept(); } catch (IOException closed) { return; }
                try (LocalSocket owned = client) {
                    if (owned.getPeerCredentials().getUid() != android.os.Process.myUid()) continue;
                    owned.setSoTimeout(500);
                    DataInputStream input = new DataInputStream(new LocalSocketInput(owned.getInputStream()));
                    int op = input.read();
                    FileDescriptor[] fds = owned.getAncillaryFileDescriptors();
                    boolean ok = false;
                    try {
                        if (op == 'B' && fds != null && fds.length == 1) {
                            int id = Integer.reverseBytes(input.readInt());
                            Link selected = route();
                            if (current == this && selected != null && selected.session == id
                                    && OsConstants.S_ISSOCK(Os.fstat(fds[0]).st_mode)) {
                                selected.network.bindSocket(fds[0]);
                                Link now = route();
                                ok = current == this && now != null && id == now.session
                                        && selected.network.equals(now.network);
                            }
                        }
                    } catch (IOException | ErrnoException | RuntimeException unavailable) {
                        ok = false;
                    } finally {
                        if (fds != null) for (FileDescriptor fd : fds) {
                            if (fd != null) try { Os.close(fd); } catch (ErrnoException ignored) { }
                        }
                    }
                    owned.getOutputStream().write(ok ? '1' : '0');
                } catch (IOException | RuntimeException ignored) { }
            }
        } finally {
            synchronized (this) {
                if (server == listener) {
                    server = null;
                    bound = null;
                }
            }
            try { listener.close(); } catch (IOException ignored) { }
            try { socket.close(); } catch (IOException ignored) { }
        }
    }
}
