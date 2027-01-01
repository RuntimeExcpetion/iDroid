# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise CellularLink's default-network callback handling with host Android stubs."""

from pathlib import Path
import subprocess
import tempfile
import unittest


PANEL = Path(__file__).resolve().parents[2] / "app/src/dev/idroid/panel"

STUBS = {
    "android.Manifest": """
        public static final class permission {
            public static final String READ_PHONE_STATE = "android.permission.READ_PHONE_STATE";
        }
    """,
    "android.app.Activity": """
        public void requestPermissions(String[] permissions, int requestCode) {}
    """,
    "android.content.Context": """
        public static final int MODE_PRIVATE = 0;
        public Context getApplicationContext() { return this; }
        public android.content.pm.PackageManager getPackageManager() { return null; }
        public android.content.SharedPreferences getSharedPreferences(String name, int mode) { return null; }
        public int checkSelfPermission(String perm) { return 0; }
        public <T> T getSystemService(Class<T> type) { return null; }
    """,
    "android.content.SharedPreferences": """
        public interface Editor {
            Editor putBoolean(String key, boolean value);
            void apply();
        }
        public boolean getBoolean(String key, boolean defValue) { return defValue; }
        public Editor edit() { return null; }
    """,
    "android.content.pm.PackageManager": """
        public static final String FEATURE_TELEPHONY = "android.hardware.telephony";
        public static final int PERMISSION_GRANTED = 0;
        public boolean hasSystemFeature(String name) { return false; }
    """,
    "android.net.Network": """
        private final int id;
        public Network(int id) { this.id = id; }
        @Override public boolean equals(Object o) { return o instanceof Network && ((Network) o).id == id; }
        @Override public int hashCode() { return id; }
    """,
    "android.net.NetworkCapabilities": """
        public static final int TRANSPORT_CELLULAR = 0;
        public static final int TRANSPORT_WIFI = 1;
        private final boolean cellular;
        public NetworkCapabilities(boolean cellular) { this.cellular = cellular; }
        public boolean hasTransport(int t) { return cellular && t == TRANSPORT_CELLULAR; }
    """,
    "android.net.ConnectivityManager": """
        public static class NetworkCallback {
            public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {}
            public void onLost(Network network) {}
        }
        public void registerDefaultNetworkCallback(NetworkCallback cb, android.os.Handler handler) {}
        public void unregisterNetworkCallback(NetworkCallback cb) {}
    """,
    "android.os.Build": """
        public static final class VERSION {
            public static final int SDK_INT = 35;
        }
    """,
    "android.os.Looper": """
        private static final Looper MAIN = new Looper();
        public static Looper getMainLooper() { return MAIN; }
    """,
    "android.os.Handler": """
        public int posted;
        public int removed;
        public Runnable last;
        public Handler(Looper looper) {}
        public boolean postDelayed(Runnable r, long delayMillis) {
            posted++;
            last = r;
            return true;
        }
        public void removeCallbacks(Runnable r) {
            removed++;
        }
    """,
    "android.telephony.PhoneStateListener": """
        public static final int LISTEN_NONE = 0;
        public static final int LISTEN_SERVICE_STATE = 1;
        public static final int LISTEN_SIGNAL_STRENGTHS = 256;
        public static final int LISTEN_DATA_CONNECTION_STATE = 64;
        public static final int LISTEN_DISPLAY_INFO_CHANGED = 1048576;
        public void onServiceStateChanged(ServiceState state) {}
        public void onSignalStrengthsChanged(SignalStrength strength) {}
        public void onDisplayInfoChanged(TelephonyDisplayInfo info) {}
        public void onDataConnectionStateChanged(int state, int networkType) {}
    """,
    "android.telephony.ServiceState": """
        public static final int STATE_IN_SERVICE = 0;
        public static final int STATE_OUT_OF_SERVICE = 1;
        public static final int STATE_POWER_OFF = 3;
        private final int state;
        public ServiceState(int state) { this.state = state; }
        public int getState() { return state; }
    """,
    "android.telephony.SignalStrength": """
        private final int level;
        public SignalStrength(int level) { this.level = level; }
        public int getLevel() { return level; }
    """,
    "android.telephony.SubscriptionInfo": """
        public int getSubscriptionId() { return 1; }
        public CharSequence getCarrierName() { return "TestCarrier"; }
    """,
    "android.telephony.SubscriptionManager": """
        public static int defaultDataSubId = 1;
        public static class OnSubscriptionsChangedListener {
            public void onSubscriptionsChanged() {}
        }
        public void addOnSubscriptionsChangedListener(OnSubscriptionsChangedListener l) {}
        public void removeOnSubscriptionsChangedListener(OnSubscriptionsChangedListener l) {}
        public java.util.List<SubscriptionInfo> getActiveSubscriptionInfoList() { return null; }
        public static int getDefaultDataSubscriptionId() { return defaultDataSubId; }
    """,
    "android.telephony.TelephonyDisplayInfo": """
        public int getNetworkType() { return 13; }
        public int getOverrideNetworkType() { return 0; }
    """,
    "android.telephony.TelephonyManager": """
        public TelephonyManager createForSubscriptionId(int subId) { return this; }
        public void listen(PhoneStateListener listener, int events) {}
    """,
    "android.util.Log": """
        public static int w(String tag, String msg, Throwable tr) { return 0; }
    """,
    "dev.idroid.panel.Device": """
        PHONE;
        public static Device current(android.content.Context c) { return PHONE; }
    """,
    "dev.idroid.panel.BatteryLink": """
        public static byte[] last;
        public static int posts;
        static void post(android.content.Context c, byte[] data) {
            last = data;
            posts++;
        }
    """,
}

DRIVER = """
package dev.idroid.panel;

import android.content.Context;
import android.net.ConnectivityManager;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.os.Handler;
import android.telephony.ServiceState;
import android.telephony.SignalStrength;
import android.telephony.SubscriptionManager;
import android.telephony.TelephonyManager;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.util.Collections;

public final class CellularLinkReplay {
    private static void check(boolean ok, String msg) {
        if (!ok) throw new AssertionError(msg);
    }

    private static int firstSimType() {
        check(BatteryLink.last != null && BatteryLink.last.length >= 7, "missing battery record");
        return BatteryLink.last[6] & 0xff;
    }

    @SuppressWarnings("unchecked")
    public static void main(String[] args) throws Exception {
        Context app = new Context();
        TelephonyManager tm = new TelephonyManager();
        SubscriptionManager sm = new SubscriptionManager();
        ConnectivityManager cm = new ConnectivityManager();

        Constructor<CellularLink> ctor = CellularLink.class.getDeclaredConstructor(
                Context.class, TelephonyManager.class, SubscriptionManager.class, ConnectivityManager.class);
        ctor.setAccessible(true);
        CellularLink link = ctor.newInstance(app, tm, sm, cm);

        Field runningF = CellularLink.class.getDeclaredField("running");
        runningF.setAccessible(true);
        runningF.set(null, link);

        Field cbF = CellularLink.class.getDeclaredField("networkCallback");
        cbF.setAccessible(true);
        ConnectivityManager.NetworkCallback cb = (ConnectivityManager.NetworkCallback) cbF.get(link);

        Field mainF = CellularLink.class.getDeclaredField("main");
        mainF.setAccessible(true);
        Handler main = (Handler) mainF.get(link);

        Field simsF = CellularLink.class.getDeclaredField("sims");
        simsF.setAccessible(true);
        Class<?> simCls = Class.forName("dev.idroid.panel.CellularLink$Sim");
        Constructor<?> simCtor = simCls.getDeclaredConstructor(CellularLink.class, int.class);
        simCtor.setAccessible(true);
        Object sim = simCtor.newInstance(link, 1);
        Field carrierF = simCls.getDeclaredField("carrier");
        carrierF.setAccessible(true);
        carrierF.set(sim, "Carrier");
        Field serviceF = simCls.getDeclaredField("service");
        serviceF.setAccessible(true);
        serviceF.set(sim, new ServiceState(ServiceState.STATE_IN_SERVICE));
        Field barsF = simCls.getDeclaredField("bars");
        barsF.setAccessible(true);
        barsF.setInt(sim, 3);
        Field typeF = simCls.getDeclaredField("type");
        typeF.setAccessible(true);
        typeF.setInt(sim, 6); // LTE
        simsF.set(link, Collections.singletonList(sim));

        Method publish = CellularLink.class.getDeclaredMethod("publish");
        publish.setAccessible(true);

        Network wifi = new Network(10);
        Network cell1 = new Network(20);
        Network cell2 = new Network(21);
        NetworkCapabilities wifiCaps = new NetworkCapabilities(false);
        NetworkCapabilities cellCaps = new NetworkCapabilities(true);

        // 1. Transition Wi-Fi -> Cellular; delayed onLost(wifi) must not clear mobileData.
        cb.onCapabilitiesChanged(wifi, wifiCaps);
        publish.invoke(link);
        check(firstSimType() == 0, "expected type 0 on Wi-Fi, got " + firstSimType());

        cb.onCapabilitiesChanged(cell1, cellCaps);
        cb.onLost(wifi);
        publish.invoke(link);
        check(firstSimType() == 6, "delayed onLost(wifi) cleared LTE type, got " + firstSimType());

        // 2. Transition Cellular 1 -> Cellular 2; delayed onLost(cell1) must not clear mobileData.
        cb.onCapabilitiesChanged(cell2, cellCaps);
        cb.onLost(cell1);
        publish.invoke(link);
        check(firstSimType() == 6, "delayed onLost(cell1) cleared LTE type, got " + firstSimType());

        // 3. onLost(current) clears mobileData and publishes type 0.
        cb.onLost(cell2);
        publish.invoke(link);
        check(firstSimType() == 0, "onLost(cell2) did not clear LTE type, got " + firstSimType());

        // 4. Stale callbacks delivered after stop() must be ignored and not re-post publish.
        cb.onCapabilitiesChanged(cell2, cellCaps);
        CellularLink.stop();
        int postedAfterStop = main.posted;
        cb.onCapabilitiesChanged(cell2, cellCaps);
        cb.onLost(cell2);
        check(main.posted == postedAfterStop, "late callbacks after stop() scheduled publish");
        Field mobileDataF = CellularLink.class.getDeclaredField("mobileData");
        mobileDataF.setAccessible(true);
        check(!mobileDataF.getBoolean(link), "stop() left mobileData true");

        System.out.println("CellularLinkReplay: ok");
    }
}
"""


class CellularLinkTest(unittest.TestCase):
    def test_default_network_transition_and_stop(self):
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "src"
            cls = Path(td) / "cls"
            src.mkdir()
            cls.mkdir()
            sources = []
            for qualified, body in STUBS.items():
                package, name = qualified.rsplit(".", 1)
                pkg_dir = src / package.replace(".", "/")
                pkg_dir.mkdir(parents=True, exist_ok=True)
                kind = "enum" if qualified.endswith(".Device") else "class"
                header = f"package {package}; public {kind} {name}"
                if qualified == "android.app.Activity":
                    header += " extends android.content.Context"
                java_file = pkg_dir / (name + ".java")
                java_file.write_text(f"{header} {{{body}}}\n", encoding="utf-8")
                sources.append(str(java_file))
            driver_file = src / "dev/idroid/panel/CellularLinkReplay.java"
            driver_file.write_text(DRIVER, encoding="utf-8")
            sources.append(str(driver_file))
            sources.append(str(PANEL / "CellularLink.java"))
            sources.append(str(PANEL / "CellularMapping.java"))
            subprocess.run(
                ["javac", "--release", "8", "-Xlint:all", "-Xlint:-options", "-d", str(cls), *sources],
                check=True,
            )
            result = subprocess.run(
                ["java", "-cp", str(cls), "dev.idroid.panel.CellularLinkReplay"],
                capture_output=True, text=True,
            )
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
