// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.app.Activity;
import android.content.Context;
import android.content.pm.PackageManager;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.telephony.PhoneStateListener;
import android.telephony.ServiceState;
import android.telephony.SignalStrength;
import android.telephony.SubscriptionInfo;
import android.telephony.SubscriptionManager;
import android.telephony.TelephonyDisplayInfo;
import android.telephony.TelephonyManager;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayList;
import java.util.List;

/**
 * The phone's SIM cards for iOS's status bar: signal bars, carrier and network type go to
 * ikernel as an 'IDCL' record over the battery link (kernel/cellular.h), and idroid-cellular
 * (guest/cellular) shows them in iOS.
 *
 * Off until it is turned on in Settings, since it needs Android's Phone permission. It listens
 * only while iDroid is in front (onStart to onStop), on the main thread.
 */
@SuppressWarnings("deprecation")  // PhoneStateListener: the one listener of every Android version
final class CellularLink {
    static final int MAGIC = 0x4c434449;  // 'IDCL'
    static final int REQUEST = 42;        // Activity.requestPermissions' code
    private static final String KEY = "cellular-status";  // the "panel" preferences' key
    private static final int SIMS = 2;
    private static final long SETTLE_MS = 200;

    private static CellularLink running;
    /** The latest window to want the SIM cards (stopFor): one closing after it must not stop them. */
    private static java.lang.ref.WeakReference<Context> owner;

    private final Context app;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Runnable publish = this::publish;
    private final TelephonyManager telephony;
    private final SubscriptionManager subscriptions;
    private final ConnectivityManager connectivity;
    private boolean networkRegistered;
    private boolean subscriptionsRegistered;
    private List<Sim> sims;      // null: not read yet
    private Network defaultNetwork;
    private boolean mobileData;  // Android's Internet connection is a SIM card's

    private final SubscriptionManager.OnSubscriptionsChangedListener subscriptionListener =
            new SubscriptionManager.OnSubscriptionsChangedListener() {
                @Override
                public void onSubscriptionsChanged() {
                    readSims();
                }
            };
    private final ConnectivityManager.NetworkCallback networkCallback = new ConnectivityManager.NetworkCallback() {
        @Override
        public void onCapabilitiesChanged(Network network, NetworkCapabilities capabilities) {
            if (running != CellularLink.this) return;
            defaultNetwork = network;
            mobileData = capabilities.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR);
            changed();
        }

        @Override
        public void onLost(Network network) {
            if (running != CellularLink.this) return;
            if (defaultNetwork != null && !defaultNetwork.equals(network)) return;
            defaultNetwork = null;
            mobileData = false;
            changed();
        }
    };

    /** One SIM card, and what Android last said about it. */
    private final class Sim extends PhoneStateListener {
        final int id;
        final TelephonyManager manager;
        String carrier;
        ServiceState service;
        int bars, type;

        Sim(int id) {
            this.id = id;
            manager = telephony.createForSubscriptionId(id);
            manager.listen(this, LISTEN_SERVICE_STATE | LISTEN_SIGNAL_STRENGTHS
                    | (Build.VERSION.SDK_INT >= 30 ? LISTEN_DISPLAY_INFO_CHANGED : LISTEN_DATA_CONNECTION_STATE));
        }

        @Override
        public void onServiceStateChanged(ServiceState state) {
            service = state;
            changed();
        }

        @Override
        public void onSignalStrengthsChanged(SignalStrength strength) {
            if (strength == null) return;
            bars = Math.max(0, Math.min(4, strength.getLevel()));
            changed();
        }

        @Override
        public void onDisplayInfoChanged(TelephonyDisplayInfo info) {
            if (info == null) return;
            type = CellularMapping.type(info.getNetworkType(), info.getOverrideNetworkType());
            changed();
        }

        @Override
        public void onDataConnectionStateChanged(int state, int networkType) {
            type = CellularMapping.type(networkType, 0);
            changed();
        }

        int status() {
            int state = service.getState();
            return CellularMapping.status(state == ServiceState.STATE_POWER_OFF,
                    state == ServiceState.STATE_IN_SERVICE, type);
        }
    }

    private CellularLink(Context app, TelephonyManager telephony,
                         SubscriptionManager subscriptions, ConnectivityManager connectivity) {
        this.app = app;
        this.telephony = telephony;
        this.subscriptions = subscriptions;
        this.connectivity = connectivity;
    }

    private boolean begin() {
        try {
            connectivity.registerDefaultNetworkCallback(networkCallback, main);
            networkRegistered = true;
            // Register after running is assigned so an immediate callback sees running == this.
            subscriptions.addOnSubscriptionsChangedListener(subscriptionListener);
            subscriptionsRegistered = true;
            return true;
        } catch (RuntimeException e) {
            Log.w("iDroid", "CellularLink registration failed", e);
            return false;
        }
    }

    static boolean supported(Context c) {
        return Device.current(c) == Device.PHONE
                && c.getPackageManager().hasSystemFeature(PackageManager.FEATURE_TELEPHONY);
    }

    static boolean optedIn(Context c) {
        return supported(c) && c.getSharedPreferences("panel", Context.MODE_PRIVATE).getBoolean(KEY, false);
    }

    static boolean granted(Context c) {
        return c.checkSelfPermission(Manifest.permission.READ_PHONE_STATE) == PackageManager.PERMISSION_GRANTED;
    }

    /** Changes the setting; to turn it on, the permission is asked for first where it is missing. */
    static void toggle(Activity a, boolean on) {
        if (on && !granted(a)) {
            a.requestPermissions(new String[] {Manifest.permission.READ_PHONE_STATE}, REQUEST);
            return;
        }
        a.getSharedPreferences("panel", Context.MODE_PRIVATE).edit().putBoolean(KEY, on).apply();
        if (!on) {
            stop();
            clear(a);
        }
    }

    static void start(Context c) {
        if (!optedIn(c)) {
            // Not for this window's system (an iPad or Mac switched to from the iPhone, whose
            // window may still be listening: DesktopWindow.openAs), nor turned on.
            stop();
            return;
        }
        owner = new java.lang.ref.WeakReference<>(c);
        if (running != null) return;
        if (!granted(c)) {
            clear(c);  // the permission was taken back
            return;
        }
        Context app = c.getApplicationContext();
        TelephonyManager telephony = app.getSystemService(TelephonyManager.class);
        SubscriptionManager subscriptions = app.getSystemService(SubscriptionManager.class);
        ConnectivityManager connectivity = app.getSystemService(ConnectivityManager.class);
        if (telephony == null || subscriptions == null || connectivity == null) {
            clear(app);
            return;
        }
        CellularLink link = new CellularLink(app, telephony, subscriptions, connectivity);
        running = link;
        if (!link.begin()) {
            stop();
            clear(app);
        }
    }

    /**
     * At a window's onStop: stops listening unless a newer window wants the SIM cards (a system
     * switched to in a desktop window opens before the old window stops: DesktopWindow.openAs).
     */
    static void stopFor(Context c) {
        Context o = owner == null ? null : owner.get();
        if (o != null && o != c) return;
        stop();
    }

    /** Stops listening. iOS keeps what it has, for when iDroid is in front again. */
    static void stop() {
        owner = null;
        CellularLink link = running;
        if (link == null) return;
        running = null;
        link.main.removeCallbacks(link.publish);
        if (link.networkRegistered) {
            link.networkRegistered = false;
            try { link.connectivity.unregisterNetworkCallback(link.networkCallback); }
            catch (RuntimeException ignored) { }
        }
        if (link.subscriptionsRegistered) {
            link.subscriptionsRegistered = false;
            try { link.subscriptions.removeOnSubscriptionsChangedListener(link.subscriptionListener); }
            catch (RuntimeException ignored) { }
        }
        link.defaultNetwork = null;
        link.mobileData = false;
        link.drop(link.sims);
        link.sims = null;
    }

    private static void clear(Context c) {
        BatteryLink.post(c, record().array());
    }

    private static ByteBuffer record() {
        return ByteBuffer.allocate(4 + SIMS * (3 + CellularMapping.CARRIER_BYTES))
                .order(ByteOrder.LITTLE_ENDIAN).putInt(MAGIC);
    }

    private void readSims() {
        if (running != this) return;
        List<Sim> before = sims == null ? new ArrayList<>() : sims;
        List<Sim> next = new ArrayList<>();
        try {
            List<SubscriptionInfo> active = subscriptions.getActiveSubscriptionInfoList();  // by slot; null: none
            for (int i = 0; active != null && i < active.size() && i < SIMS; i++) {
                SubscriptionInfo info = active.get(i);
                Sim sim = null;
                for (Sim s : before) if (s.id == info.getSubscriptionId()) sim = s;
                if (sim == null) sim = new Sim(info.getSubscriptionId());
                CharSequence carrier = info.getCarrierName();
                sim.carrier = carrier == null ? "" : carrier.toString();
                next.add(sim);
            }
        } catch (SecurityException e) {
            before.removeAll(next);
            drop(before);
            sims = next;
            stop();
            clear(app);
            return;
        }
        sims = next;
        before.removeAll(sims);
        drop(before);
        changed();
    }

    private void drop(List<Sim> gone) {
        if (gone == null) return;
        for (Sim s : gone) {
            try { s.manager.listen(s, PhoneStateListener.LISTEN_NONE); }
            catch (RuntimeException ignored) { }
        }
    }

    /** Android tells one thing at a time, and all of it at the start: one record for them together. */
    private void changed() {
        main.removeCallbacks(publish);
        main.postDelayed(publish, SETTLE_MS);
    }

    private void publish() {
        if (running != this || sims == null) return;
        ByteBuffer b = record();
        // iOS names the network of the SIM card its data goes over, and none on Wi-Fi.
        int data = mobileData ? SubscriptionManager.getDefaultDataSubscriptionId() : -1;
        for (Sim sim : sims) {
            if (sim.service == null) return;  // not all known yet
            int status = sim.status();
            if (status == CellularMapping.STATUS_NONE) continue;
            b.put((byte) status).put((byte) sim.bars).put((byte) (sim.id == data ? sim.type : 0));
            b.put(CellularMapping.carrier(sim.carrier));
        }
        BatteryLink.post(app, b.array());
    }
}
