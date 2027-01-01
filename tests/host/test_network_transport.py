# SPDX-License-Identifier: GPL-3.0-or-later
"""Replay the production multi-network publisher with synthetic Android services."""
from pathlib import Path
import subprocess
import tempfile
import unittest
from test_network_dns import PANEL, STUBS as DNS_STUBS

STUBS = dict(DNS_STUBS)
STUBS.update({
    "android.content.Context": """
        public android.net.ConnectivityManager cm = new android.net.ConnectivityManager();
        public Context getApplicationContext() { return this; }
        public <T> T getSystemService(Class<T> type) { return type.cast(cm); }
    """,
    "android.net.NetworkCapabilities": """
        public static final int TRANSPORT_WIFI=1, TRANSPORT_CELLULAR=0, TRANSPORT_ETHERNET=3, TRANSPORT_VPN=4;
        public static final int NET_CAPABILITY_NOT_VPN=15, NET_CAPABILITY_NOT_METERED=11,
                                NET_CAPABILITY_TEMPORARILY_NOT_METERED=25;
        public int transports;
        public boolean metered, temporary, vpn;
        public NetworkCapabilities(int bits) { transports=bits; }
        public boolean hasTransport(int t) { return (transports & (1<<t)) != 0; }
        public boolean hasCapability(int c) {
            return c==NET_CAPABILITY_NOT_VPN ? !vpn :
                   c==NET_CAPABILITY_NOT_METERED ? !metered : temporary;
        }
    """,
    "android.net.ConnectivityManager": """
        public static class NetworkCallback {
            public void onAvailable(Network n) {}
            public void onLost(Network n) {}
            public void onLinkPropertiesChanged(Network n, LinkProperties p) {}
            public void onCapabilitiesChanged(Network n, NetworkCapabilities c) {}
        }
        public Network active;
        public boolean deny;
        public int capabilityQueries;
        public NetworkCallback primary, vpn;
        public Runnable onRegisterDefault;
        public java.util.Map<Network,LinkProperties> links = new java.util.HashMap<>();
        public java.util.Map<Network,NetworkCapabilities> caps = new java.util.HashMap<>();
        public boolean seedFails;
        public Network getActiveNetwork() {
            if (seedFails) throw new SecurityException("active network unavailable");
            return active;
        }
        public Network[] getAllNetworks() { return new Network[0]; }
        public LinkProperties getLinkProperties(Network n) { return links.get(n); }
        public NetworkCapabilities getNetworkCapabilities(Network n) {
            capabilityQueries++;
            if (deny) throw new SecurityException();
            return caps.get(n);
        }
        public void registerDefaultNetworkCallback(NetworkCallback c) {
            primary=c;
            if (onRegisterDefault != null) {
                Runnable r = onRegisterDefault;
                onRegisterDefault = null;
                r.run();
            }
        }
        public void registerNetworkCallback(NetworkRequest r, NetworkCallback c) { vpn=c; }
        public void unregisterNetworkCallback(NetworkCallback c) {}
    """,
    "android.net.LinkAddress": """
        public java.net.InetAddress address;
        public java.net.InetAddress getAddress() { return address; }
        public int getPrefixLength() { return 24; }
    """,
    "android.net.IpPrefix": """
        private String address="0.0.0.0";
        private int prefix;
        public IpPrefix() {}
        public IpPrefix(String address, int prefix) { this.address=address; this.prefix=prefix; }
        public java.net.InetAddress getAddress() {
            try { return java.net.InetAddress.getByName(address); }
            catch (Exception e) { throw new AssertionError(e); }
        }
        public int getPrefixLength() { return prefix; }
    """,
    "android.net.RouteInfo": """
        public static final int RTN_UNICAST=1;
        public int getType() { return RTN_UNICAST; }
        private IpPrefix prefix=new IpPrefix();
        public RouteInfo() {}
        public RouteInfo(String address, int bits) { prefix=new IpPrefix(address,bits); }
        public boolean isDefaultRoute() { return prefix.getPrefixLength()==0; }
        public IpPrefix getDestination() { return prefix; }
        public java.net.InetAddress getGateway() { return null; }
    """,
    "android.system.Os": """
        public static int if_nametoindex(String name) {
            if (name.equals("hidden")) throw new SecurityException();
            return Integer.parseInt(name);
        }
    """,
    "dev.idroid.panel.WifiLink": "static int updates; static void refresh() { ++updates; }",
})
STUBS["android.net.LinkProperties"] = STUBS["android.net.LinkProperties"].replace(
    "public java.util.List<LinkAddress> getLinkAddresses() { return java.util.Collections.emptyList(); }",
    "public String iface=\"7\"; public LinkAddress address = new LinkAddress(); "
    "public java.util.List<LinkAddress> getLinkAddresses() { return java.util.Collections.singletonList(address); }")
STUBS["android.net.LinkProperties"] = STUBS["android.net.LinkProperties"].replace(
    "public java.util.List<RouteInfo> getRoutes() { return java.util.Collections.emptyList(); }",
    "public java.util.List<RouteInfo> routes=new java.util.ArrayList<>(java.util.Collections.singletonList(new RouteInfo())); "
    "public java.util.List<RouteInfo> getRoutes() { return routes; }")
STUBS["android.net.LinkProperties"] = STUBS["android.net.LinkProperties"].replace(
    "public String getInterfaceName() { return null; }", "public String getInterfaceName() { return iface; }")

DRIVER = r"""package dev.idroid.panel;
import android.content.Context;
import android.net.*;
import java.nio.*;
import java.nio.file.*;
import java.net.InetAddress;
import java.util.Collections;
public class TransportReplay {
    static Path home;
    static int count;
    static void expect(int... flags) throws Exception {
        byte[] bytes=Files.readAllBytes(home.resolve("network-v4"));
        if (bytes.length!=flags.length*16) throw new AssertionError("record count");
        ByteBuffer b=ByteBuffer.wrap(bytes);
        for (int i=0;i<flags.length;i++)
            if (b.getInt(i*16+12)!=flags[i]) throw new AssertionError("flags "+Integer.toHexString(b.getInt(i*16+12)));
        count++;
    }
    static LinkProperties link(String index,String ip,String dns) throws Exception {
        LinkProperties p=new LinkProperties(); p.iface=index;
        p.address.address=InetAddress.getByName(ip);
        p.setDnsServers(Collections.singletonList(InetAddress.getByName(dns))); return p;
    }
    static void expectLink(int flags, String address, String dns) throws Exception {
        expect(flags);
        byte[] route = Files.readAllBytes(home.resolve("network-v4"));
        byte[] actualAddress = java.util.Arrays.copyOfRange(route, 0, 4);
        if (!InetAddress.getByAddress(actualAddress).getHostAddress().equals(address))
            throw new AssertionError("published the wrong default address");
        String actualDns = new String(Files.readAllBytes(home.resolve("network-dns")), "UTF-8");
        if (!actualDns.equals(dns + "\n"))
            throw new AssertionError("published the wrong default DNS");
    }
    static void expectNoLink() throws Exception {
        expect();
        if (Files.size(home.resolve("network-dns")) != 0)
            throw new AssertionError("published stale default DNS");
    }
    static void select(ConnectivityManager cm, Network network) {
        cm.active = network;
        cm.primary.onAvailable(network);
        cm.primary.onLinkPropertiesChanged(network, cm.links.get(network));
    }
    public static void main(String[] args) throws Exception {
        home=Paths.get(args[0]); Context c=new Context(); ConnectivityManager cm=c.cm;
        Network a=new Network(); cm.active=a;
        LinkProperties p=link("7","192.0.2.1","192.0.2.53"); cm.links.put(a,p);
        NetworkCapabilities wifi=new NetworkCapabilities(1<<1); cm.caps.put(a,wifi);
        NetworkLink.start(c,home.toFile(),false); expect(0x0727);
        NetworkCapabilities cell=new NetworkCapabilities(1); cell.metered=true; cm.caps.put(a,cell);
        cm.caps.put(a,wifi); // Deliberately stale synchronous service reply.
        cm.primary.onCapabilitiesChanged(a,cell); expect(0x076d);
        // A repeated callback can arrive when a new staging file cannot be written.
        Path staging = Files.createDirectory(home.resolve("network-v4.tmp"));
        Path blocker = Files.createFile(staging.resolve("blocker"));
        int updates = WifiLink.updates;
        cm.primary.onCapabilitiesChanged(a,cell);
        expectLink(0x076d, "192.0.2.1", "192.0.2.53");
        if (WifiLink.updates == updates) throw new AssertionError("skipped Wi-Fi refresh");
        cm.primary.onLinkPropertiesChanged(a,link("7","192.0.2.1","192.0.2.54"));
        expectLink(0x076d, "192.0.2.1", "192.0.2.54");
        // A genuinely changed route must still withdraw both stale files on failure.
        cm.primary.onLinkPropertiesChanged(a,link("7","192.0.2.2","192.0.2.55"));
        if (Files.exists(home.resolve("network-v4")) || Files.size(home.resolve("network-dns")) != 0)
            throw new AssertionError("kept stale routes or DNS");
        Files.delete(blocker);
        Files.delete(staging);
        cm.primary.onLinkPropertiesChanged(a,p);
        expectLink(0x076d, "192.0.2.1", "192.0.2.53");
        cell.temporary=true; cm.primary.onCapabilitiesChanged(a,cell); expect(0x072d);
        cm.caps.put(a,wifi); wifi.metered=true; cm.primary.onCapabilitiesChanged(a,wifi); expect(0x0767);
        wifi.metered=false; cm.primary.onCapabilitiesChanged(a,wifi); expect(0x0727);
        cm.caps.put(a,null); cm.primary.onCapabilitiesChanged(a,null); expect(0x0701);
        cm.caps.put(a,wifi); cm.primary.onCapabilitiesChanged(a,wifi);
        p.iface="hidden"; cm.primary.onLinkPropertiesChanged(a,p); expect(0x27);
        p.iface="7"; cm.primary.onLinkPropertiesChanged(a,p); expect(0x0727);
        Network v=new Network(); LinkProperties vp=link("8","198.51.100.1","198.51.100.53");
        cm.links.put(v,vp); NetworkCapabilities vpn=new NetworkCapabilities(1<<4); vpn.vpn=true;
        // An unsorted full VPN default need not use /0 or the conventional /1 pair.
        vp.routes=java.util.Arrays.asList(new RouteInfo("192.0.0.0",2),new RouteInfo("0.0.0.0",2),
                new RouteInfo("128.0.0.0",2),new RouteInfo("64.0.0.0",2));
        cm.caps.put(v,vpn); cm.vpn.onAvailable(v); expect(0x0825,0x0727);
        vp.routes=vp.routes.subList(0,3); cm.vpn.onLinkPropertiesChanged(v,vp); expect(0x0727);
        vp.routes=java.util.Arrays.asList(new RouteInfo("128.0.0.0",1),new RouteInfo("0.0.0.0",2),
                new RouteInfo("64.0.0.0",2),new RouteInfo("0.0.0.0",3));
        cm.vpn.onLinkPropertiesChanged(v,vp); expect(0x0825,0x0727);
        if (!new String(Files.readAllBytes(home.resolve("network-dns")),"UTF-8").equals("198.51.100.53\n"))
            throw new AssertionError("VPN DNS precedence");
        vpn.metered=true; cm.vpn.onCapabilitiesChanged(v,vpn); expect(0x0865,0x0727);
        // Android may select a VPN with intentional reserved-space exclusions.
        // It is still published as defaultNetwork even without complete /0 coverage.
        vp.routes=java.util.Arrays.asList(new RouteInfo("0.0.0.0",1),new RouteInfo("128.0.0.0",2),
                new RouteInfo("192.0.0.0",3));
        select(cm,v); expect(0x0864);
        select(cm,a); expect(0x0727);
        cm.vpn.onLost(v); expect(0x0727);
        // Leave genuinely different callback capabilities cached for a before
        // selecting another default. Reselecting a must query its new Wi-Fi value.
        cell.temporary=false; cm.primary.onCapabilitiesChanged(a,cell); expect(0x076d);
        Network next=new Network(); cm.active=next;
        cm.links.put(next,link("9","192.0.2.1","192.0.2.53")); cm.caps.put(next,wifi);
        select(cm,next); expect(0x0927);
        cm.caps.put(a,cell); cm.primary.onCapabilitiesChanged(a,cell); expect(0x0927);
        Network denied=new Network(); cm.active=denied;
        cm.links.put(denied,link("10","192.0.2.1","192.0.2.53"));
        int queries=cm.capabilityQueries;
        cm.deny=true; select(cm,denied); expect(0x0a01);
        if (cm.capabilityQueries==queries) throw new AssertionError("denial did not reach service");
        cm.deny=false; cm.primary.onCapabilitiesChanged(denied,wifi); expect(0x0a27);
        cm.active=a; cm.caps.put(a,wifi); queries=cm.capabilityQueries;
        select(cm,a); expect(0x0727);
        if (cm.capabilityQueries==queries) throw new AssertionError("reselection kept stale cache");
        // The callback can carry new LinkProperties while the synchronous service
        // reply still returns the old values. Use distinct addresses and resolvers
        // to catch stale publication even after the transport flag changes.
        Network ethernet = new Network();
        NetworkCapabilities wiredCaps = new NetworkCapabilities(1 << 3);
        cm.caps.put(ethernet, wiredCaps);
        cm.links.put(ethernet, p);
        cm.active = ethernet;
        cm.primary.onAvailable(ethernet);
        expectNoLink();
        cm.primary.onCapabilitiesChanged(ethernet, wiredCaps);
        expectNoLink();
        cm.primary.onLinkPropertiesChanged(a, p);
        expectNoLink();
        LinkProperties wired = link("11", "198.51.100.4", "198.51.100.53");
        cm.primary.onLinkPropertiesChanged(ethernet, wired);
        expectLink(0x0b35, "198.51.100.4", "198.51.100.53");
        cm.primary.onCapabilitiesChanged(ethernet, wiredCaps);
        expectLink(0x0b35, "198.51.100.4", "198.51.100.53");
        cm.active = a;
        cm.primary.onLost(ethernet);
        expectNoLink();
        cm.primary.onAvailable(a);
        expectNoLink();
        cm.primary.onCapabilitiesChanged(a, wifi);
        cm.primary.onLinkPropertiesChanged(a, p);
        expectLink(0x0727, "192.0.2.1", "192.0.2.53");
        // When a full-tunnel VPN is also the default network, the VPN loop must
        // publish defaultProperties rather than a stale synchronous lookup.
        Network defaultVpn = new Network();
        LinkProperties staleVpn = link("12", "198.51.100.1", "198.51.100.53");
        LinkProperties freshVpn = link("12", "198.51.100.9", "198.51.100.54");
        cm.links.put(defaultVpn, staleVpn);
        cm.caps.put(defaultVpn, vpn);
        cm.vpn.onAvailable(defaultVpn);
        cm.active = defaultVpn;
        cm.primary.onAvailable(defaultVpn);
        expectNoLink();
        cm.primary.onLinkPropertiesChanged(defaultVpn, freshVpn);
        expectLink(0x0c65, "198.51.100.9", "198.51.100.54");
        cm.vpn.onLost(defaultVpn);
        cm.primary.onLost(defaultVpn);
        expectNoLink();
        // A non-default full-tunnel VPN's onLinkPropertiesChanged callback is authoritative
        // even when synchronous cm.getLinkProperties(vpn) still returns stale routes or DNS.
        cm.active = a;
        cm.primary.onAvailable(a);
        cm.primary.onCapabilitiesChanged(a, wifi);
        cm.primary.onLinkPropertiesChanged(a, p);
        expectLink(0x0727, "192.0.2.1", "192.0.2.53");
        Network sideVpn = new Network();
        LinkProperties staleSide = link("13", "198.51.100.2", "198.51.100.52");
        staleSide.routes = java.util.Collections.singletonList(new RouteInfo("10.0.0.0", 8));
        LinkProperties freshSide = link("13", "198.51.100.8", "198.51.100.58");
        freshSide.routes = java.util.Arrays.asList(
                new RouteInfo("0.0.0.1", 1), new RouteInfo("128.0.0.1", 1));
        cm.links.put(sideVpn, staleSide);
        cm.caps.put(sideVpn, vpn);
        cm.vpn.onAvailable(sideVpn);
        expectLink(0x0727, "192.0.2.1", "192.0.2.53");
        cm.vpn.onLinkPropertiesChanged(sideVpn, freshSide);
        expect(0x0d65, 0x0727);
        byte[] sideBytes = Files.readAllBytes(home.resolve("network-v4"));
        byte[] sideAddr = java.util.Arrays.copyOfRange(sideBytes, 0, 4);
        if (!InetAddress.getByAddress(sideAddr).getHostAddress().equals("198.51.100.8"))
            throw new AssertionError("stale non-default VPN address");
        if (!new String(Files.readAllBytes(home.resolve("network-dns")), "UTF-8").equals("198.51.100.58\n"))
            throw new AssertionError("stale non-default VPN DNS");
        // An explicit null callback update withdraws the VPN instead of falling back to stale data.
        cm.links.put(sideVpn, freshSide);
        cm.vpn.onLinkPropertiesChanged(sideVpn, null);
        expectLink(0x0727, "192.0.2.1", "192.0.2.53");
        // Losing and re-adding the same Network instance clears the cached properties.
        cm.vpn.onLost(sideVpn);
        cm.links.put(sideVpn, freshSide);
        cm.vpn.onAvailable(sideVpn);
        expect(0x0d65, 0x0727);
        cm.vpn.onLost(sideVpn);
        expectLink(0x0727, "192.0.2.1", "192.0.2.53");
        // If the active network disappears during callback registration, start()
        // must not seed and publish its disconnected properties.
        Path startupHome = Files.createDirectory(home.resolve("startup"));
        home = startupHome;
        cm.active = a;
        cm.links.put(a, p);
        cm.onRegisterDefault = () -> { cm.active = null; cm.links.remove(a); };
        NetworkLink.start(c, startupHome.toFile(), false);
        expectNoLink();
        // An IPv6-only default can gain a stacked CLAT route with both files still empty.
        // Keep a hard link to the old inode to observe the rename that wakes ikernel.
        Network v6 = new Network();
        LinkProperties clat = link("9","2001:db8::1","2001:db8::53");
        clat.setUsePrivateDns(true);
        cm.primary.onAvailable(v6);
        cm.primary.onCapabilitiesChanged(v6,cell);
        Path route = home.resolve("network-v4");
        Path old = Files.createLink(home.resolve("offline"), route);
        cm.primary.onLinkPropertiesChanged(v6,clat);
        expectNoLink();
        if (Files.isSameFile(old,route)) throw new AssertionError("no route wakeup for CLAT");
        staging = Files.createDirectory(home.resolve("network-v4.tmp"));
        blocker = Files.createFile(staging.resolve("blocker"));
        cm.primary.onLinkPropertiesChanged(v6,clat);
        expectNoLink();
        Files.delete(blocker);
        Files.delete(staging);
        // A failed synchronous seed must not unregister either live callback.
        home = Files.createDirectory(home.resolve("denied"));
        cm.seedFails = true;
        cm.links.put(a, p);
        cm.caps.put(a, wifi);
        NetworkLink.start(c, home.toFile(), false);
        expectNoLink();
        select(cm, a);
        expectLink(0x0727, "192.0.2.1", "192.0.2.53");
        cm.vpn.onAvailable(sideVpn);
        expect(0x0d65, 0x0727);
        System.out.println("transport replay: "+count+" file-backed cases ok");
        bridge(Paths.get(args[0]));
    }

    static void bridge(Path folder) throws Exception {
        home = Files.createDirectory(folder.resolve("bridge"));
        Context c = new Context();
        ConnectivityManager cm = c.cm;
        Network net = new Network();
        NetworkCapabilities wifi = new NetworkCapabilities(1 << 1);
        String ip = "192.0.2.3", dns = "192.0.2.53";
        LinkProperties p = link("7", ip, dns);
        cm.active = net;
        cm.links.put(net, p);
        cm.caps.put(net, wifi);
        NetworkLink.start(c, home.toFile(), true);
        expectLink(0x07a7, ip, dns);
        NetworkLink.start(c, home.toFile(), false);
        expectLink(0x0727, ip, dns);
        NetworkLink.start(c, home.toFile(), true);
        RouteInfo v4 = new RouteInfo("0.0.0.0", 0);
        p.routes = java.util.Arrays.asList(v4, new RouteInfo("fe80::", 64));
        cm.primary.onLinkPropertiesChanged(net, p);
        expect(0x07a7);
        p.routes = java.util.Arrays.asList(v4, new RouteInfo("::", 0));
        cm.primary.onLinkPropertiesChanged(net, p);
        expectLink(0x0727, ip, dns);
        p.routes = Collections.emptyList();
        cm.primary.onLinkPropertiesChanged(net, p);
        expect(0x0726);
        p.routes = Collections.singletonList(v4);
        LinkAddress extra = new LinkAddress();
        LinkProperties mixed = new LinkProperties() {
            @Override public java.util.List<LinkAddress> getLinkAddresses() {
                return java.util.Arrays.asList(address, extra);
            }
        };
        mixed.address = p.address;
        mixed.setDnsServers(p.getDnsServers());
        for (String v6 : new String[] {"2001:db8::1", "fd00::1", "fe80::1"}) {
            extra.address = InetAddress.getByName(v6);
            cm.primary.onLinkPropertiesChanged(net, mixed);
            expect(v6.equals("fe80::1") ? 0x07a7 : 0x0727);
        }
        cm.primary.onLinkPropertiesChanged(net, link("7", "192.0.0.4", dns));
        expect(0x0727);  // CLAT
        cm.primary.onLinkPropertiesChanged(net, link("7", ip, "2001:db8::53"));
        expect(0x0727);
        p.setUsePrivateDns(true);
        cm.primary.onLinkPropertiesChanged(net, p);
        expect(0x0727);
        if (Files.size(home.resolve("network-dns")) != 0) throw new AssertionError("private DNS");
        p.setUsePrivateDns(false);
        cm.primary.onLinkPropertiesChanged(net, p);
        expectLink(0x07a7, ip, dns);
        Network side = new Network();
        cm.vpn.onAvailable(side);
        expectLink(0x0727, ip, dns);
        cm.vpn.onLost(side);
        expect(0x07a7);
        cm.primary.onCapabilitiesChanged(net, new NetworkCapabilities(1 << 3));
        expect(0x07b5);
        cm.primary.onCapabilitiesChanged(net, new NetworkCapabilities(1));
        expect(0x072d);
        cm.primary.onCapabilitiesChanged(net, null);
        expect(0x0701);
        cm.primary.onLost(net);
        expectNoLink();
        System.out.println("transport and DNS bridge replay: "+count+" file-backed cases ok");
    }
}
"""
class NetworkTransportTest(unittest.TestCase):
    def test_same_address_capabilities_and_multi_network_records(self):
        with tempfile.TemporaryDirectory() as tmp:
            folder=Path(tmp)
            for qualified,body in STUBS.items():
                package,name=qualified.rsplit(".",1)
                (folder/(name+".java")).write_text(f"package {package}; public class {name} {{{body}}}\n")
            (folder/'TransportReplay.java').write_text(DRIVER)
            subprocess.run(['javac','--release','8','-d',str(folder),*map(str,folder.glob('*.java')),
                            str(PANEL/'NetworkLink.java')],check=True)
            subprocess.run(['java','-cp',str(folder),'dev.idroid.panel.TransportReplay',str(folder)],check=True)
"""No real network service, application permissions or physical route is exercised."""
