# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise idroid-dns route-table parsing, NECP fallback, and Router publication."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


DNS_SOURCE = Path(__file__).resolve().parents[2] / "guest/dns/idroid-dns.c"


class DnsLeaseTest(unittest.TestCase):
    def test_route_dump_direct_gateway_and_necp_fallback(self):
        source = DNS_SOURCE.read_text()
        chunk = source[source.index("enum {\n  kNetRtDump = 1,"):source.index("static CFArrayRef one_address(")]
        code = r"""
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef CTL_NET
#define CTL_NET 4
#endif
#ifndef PF_ROUTE
#define PF_ROUTE 17
#endif

struct ifaddrs {
  struct ifaddrs* ifa_next;
  char* ifa_name;
  unsigned int ifa_flags;
  struct sockaddr* ifa_addr;
  struct sockaddr* ifa_netmask;
};

static struct ifaddrs* g_ifaddrs;
static int g_getifaddrs_rc;
static unsigned g_en0_index = 4;
static uint8_t g_route_buf[1024];
static size_t g_route_len;
static int g_sysctl_rc;
static int g_last_mib[6];
static int g_sysctl_calls;

static int stub_getifaddrs(struct ifaddrs** out) {
  if (g_getifaddrs_rc) return g_getifaddrs_rc;
  *out = g_ifaddrs;
  return 0;
}
static void stub_freeifaddrs(struct ifaddrs* list) { (void)list; }
static unsigned stub_if_nametoindex(const char* name) {
  return !strcmp(name, "en0") ? g_en0_index : 0;
}
static int stub_sysctl(int* name, unsigned namelen, void* oldp, size_t* oldlenp, void* newp, size_t newlen) {
  (void)newp;
  (void)newlen;
  assert(namelen == 6);
  memcpy(g_last_mib, name, sizeof g_last_mib);
  ++g_sysctl_calls;
  if (g_sysctl_rc) return g_sysctl_rc;
  if (!oldp) {
    *oldlenp = g_route_len;
    return 0;
  }
  assert(*oldlenp >= g_route_len);
  memcpy(oldp, g_route_buf, g_route_len);
  *oldlenp = g_route_len;
  return 0;
}
static int stub_sysctlbyname(const char* key, void* out, size_t* len, void* newp, size_t newlen) {
  (void)key;
  (void)out;
  (void)len;
  (void)newp;
  (void)newlen;
  return -1;
}

#define getifaddrs stub_getifaddrs
#define freeifaddrs stub_freeifaddrs
#define if_nametoindex stub_if_nametoindex
#define sysctl stub_sysctl
#define sysctlbyname stub_sysctlbyname
""" + chunk + r"""
static void put_darwin_sin(uint8_t* dst, uint32_t ip_be) {
  memset(dst, 0, 16);
  dst[0] = 16;
  dst[1] = kAfInet;
  memcpy(dst + 4, &ip_be, 4);
}

static size_t append_route(uint8_t* out, uint16_t index, int32_t flags, uint32_t dst_be,
                           bool has_gw_v4, uint32_t gw_be, bool gw_link,
                           bool compact_zero_mask, const uint8_t* custom_mask, size_t custom_mask_len) {
  uint8_t* m = out;
  memset(m, 0, sizeof(struct RouteMessage));
  size_t off = sizeof(struct RouteMessage);
  int32_t addrs = (1 << kRtaxDst) | (1 << kRtaxGateway);

  put_darwin_sin(m + off, dst_be);
  off += 16;

  if (has_gw_v4) {
    put_darwin_sin(m + off, gw_be);
    off += 16;
  } else if (gw_link) {
    memset(m + off, 0, 20);
    m[off + 0] = 20;
    m[off + 1] = kAfLink;
    memcpy(m + off + 2, &index, 2);
    m[off + 4] = 6;
    off += 20;
  }

  if (compact_zero_mask) {
    addrs |= (1 << kRtaxNetmask);
    memset(m + off, 0, 4);
    off += 4;
  } else if (custom_mask) {
    addrs |= (1 << kRtaxNetmask);
    size_t step = custom_mask_len ? ((custom_mask_len + 3) & ~(size_t)3) : 4;
    memset(m + off, 0, step);
    memcpy(m + off, custom_mask, custom_mask_len);
    off += step;
  } else {
    addrs |= (1 << kRtaxNetmask);
    put_darwin_sin(m + off, 0);
    off += 16;
  }

  struct RouteMessage rtm;
  memset(&rtm, 0, sizeof rtm);
  rtm.msglen = (uint16_t)off;
  rtm.version = 5;
  rtm.type = 4;
  rtm.index = index;
  rtm.flags = flags;
  rtm.addrs = addrs;
  memcpy(m, &rtm, sizeof rtm);
  return off;
}

static size_t put_tlv(uint8_t* out, uint8_t type, const void* value, uint32_t len) {
  out[0] = type;
  memcpy(out + 1, &len, 4);
  memcpy(out + 5, value, len);
  return 5 + len;
}

static uint32_t ip4(const char* s) {
  struct in_addr a;
  assert(inet_pton(AF_INET, s, &a) == 1);
  return a.s_addr;
}

int main(void) {
  (void)read_host_dns4;
  struct sockaddr_in en0_addr = {0}, en0_mask = {0};
  en0_addr.sin_family = AF_INET;
  en0_addr.sin_addr.s_addr = ip4("10.20.30.40");
  en0_mask.sin_family = AF_INET;
  en0_mask.sin_addr.s_addr = ip4("255.255.255.255");
  char en0_name[] = "en0";
  struct ifaddrs en0 = {
      .ifa_next = NULL,
      .ifa_name = en0_name,
      .ifa_flags = 0,
      .ifa_addr = (struct sockaddr*)&en0_addr,
      .ifa_netmask = (struct sockaddr*)&en0_mask,
  };
  g_ifaddrs = &en0;

  // 1. Direct cellular / CLAT / full-tunnel VPN default route (AF_LINK, no RTF_GATEWAY):
  //    read_lease must query NET_RT_DUMP and synthesize Router = en0's own IPv4 address.
  g_route_len = append_route(g_route_buf, 4, kRtfUp | 0x40 | 0x800, 0, false, 0, true, false, NULL, 0);
  assert(g_route_len == 144);
  struct Lease lease;
  g_sysctl_calls = 0;
  assert(read_lease(&lease, 0) == 1);
  assert(g_sysctl_calls == 2);
  assert(g_last_mib[0] == CTL_NET && g_last_mib[1] == PF_ROUTE && g_last_mib[3] == AF_INET &&
         g_last_mib[4] == kNetRtDump && g_last_mib[5] == 0);
  assert(lease.addr.s_addr == ip4("10.20.30.40"));
  assert(lease.mask.s_addr == ip4("255.255.255.255"));
  assert(lease.router.s_addr == ip4("10.20.30.40"));

  // 2. Gateway route (Wi-Fi): real next-hop IPv4 gateway is preserved.
  g_route_len = append_route(g_route_buf, 4, kRtfUp | 0x2 | 0x40 | 0x800, 0, true, ip4("192.168.1.1"),
                             false, false, NULL, 0);
  assert(read_lease(&lease, 0) == 1);
  assert(lease.router.s_addr == ip4("192.168.1.1"));

  // 3. Explicit AF_INET gateway takes precedence over an earlier AF_LINK direct default.
  g_route_len = append_route(g_route_buf, 4, kRtfUp, 0, false, 0, true, true, NULL, 0);
  g_route_len += append_route(g_route_buf + g_route_len, 4, kRtfUp | 0x2, 0, true, ip4("10.0.0.1"),
                              false, true, NULL, 0);
  assert(read_lease(&lease, 0) == 1);
  assert(lease.router.s_addr == ip4("10.0.0.1"));

  // 4. Compact XNU zero netmask (sa_len == 0) with AF_LINK is recognized as a direct default.
  g_route_len = append_route(g_route_buf, 4, kRtfUp, 0, false, 0, true, true, NULL, 0);
  assert(read_lease(&lease, 0) == 1);
  assert(lease.router.s_addr == ip4("10.20.30.40"));

  // 5. Non-default routes (compressed /1 mask 128.0.0.0, RTF_HOST, down route, wrong ifindex)
  //    must not produce a router on their own.
  uint8_t half_mask[5] = {5, kAfInet, 0, 0, 0x80};
  g_route_len = append_route(g_route_buf, 4, kRtfUp, 0, false, 0, true, false, half_mask, sizeof half_mask);
  g_route_len += append_route(g_route_buf + g_route_len, 4, kRtfUp | kRtfHost, 0, false, 0, true, true, NULL, 0);
  g_route_len += append_route(g_route_buf + g_route_len, 4, 0 /* not RTF_UP */, 0, false, 0, true, true, NULL, 0);
  g_route_len += append_route(g_route_buf + g_route_len, 5 /* wrong idx */, kRtfUp, 0, false, 0, true, true, NULL, 0);
  assert(read_lease(&lease, 0) == 1);
  assert(lease.router.s_addr == 0);

  // 6. Split-exclusion VPN (empty NET_RT_DUMP, NECP satisfied with IPv4 on en0):
  //    NECP TLV parser confirms en0 is routed and read_lease synthesizes Router = en0's address.
  uint8_t tlv[64];
  size_t tlen = 0;
  uint32_t necp_flags = 0x100024u;  // HAS_IPV4 | SATISFIED | IS_GLOBAL_INTERNET
  uint32_t necp_idx = 4;
  tlen += put_tlv(tlv + tlen, kNecpTlvFlags, &necp_flags, sizeof necp_flags);
  tlen += put_tlv(tlv + tlen, kNecpTlvInterfaceIndex, &necp_idx, sizeof necp_idx);
  unsigned routed_idx = necp_result_routed_ifindex(tlv, tlen);
  assert(routed_idx == 4);
  g_route_len = 0;
  assert(read_lease(&lease, routed_idx) == 1);
  assert(lease.router.s_addr == ip4("10.20.30.40"));

  // 7. Unsatisfied NECP result (offline / unrouted) returns 0 and leaves router unset.
  tlen = 0;
  necp_flags = 0;
  tlen += put_tlv(tlv + tlen, kNecpTlvFlags, &necp_flags, sizeof necp_flags);
  assert(necp_result_routed_ifindex(tlv, tlen) == 0);
  assert(read_lease(&lease, 0) == 1);
  assert(lease.router.s_addr == 0);

  // 8. Truncated NECP TLV and truncated RouteMessage must not crash or match.
  uint8_t bad_tlv[8] = {kNecpTlvFlags, 0xff, 0, 0, 0, 0x24, 0, 0};
  assert(necp_result_routed_ifindex(bad_tlv, sizeof bad_tlv) == 0);
  uint8_t bad_rt[sizeof(struct RouteMessage)] = {0};
  struct in_addr r = {0};
  assert(parse_default_router(bad_rt, sizeof bad_rt, 4, en0_addr.sin_addr, &r) == 0);
  assert(r.s_addr == 0);

  // 9. Offline (no AF_INET on en0) returns 0 even if NECP still reports routed (grace period).
  g_ifaddrs = NULL;
  assert(read_lease(&lease, 4) == 0);

  // 10. Transient sysctl failure returns -1 so the caller preserves the current service.
  g_ifaddrs = &en0;
  g_sysctl_rc = -1;
  assert(read_lease(&lease, 4) == -1);
  g_sysctl_rc = 0;
  g_getifaddrs_rc = -1;
  assert(read_lease(&lease, 4) == -1);

  return 0;
}
"""
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "dns-lease"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-x", "c", "-", "-o", exe],
                           input=code, text=True, check=True)
            subprocess.run([exe], check=True, timeout=5)

    @unittest.skipUnless(sys.platform == "darwin", "requires CoreFoundation")
    def test_publish_sets_router_and_primary_dns_for_direct_links(self):
        source = DNS_SOURCE.read_text()
        chunk = source[source.index("static CFArrayRef one_address("):source.index("#if !defined(IDROID_DNS_MAC)")]
        code = r"""
#include <CoreFoundation/CoreFoundation.h>
#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

#define SERVICE_KEY "State:/Network/Service/dev.idroid.en0/"
typedef const struct __SCDynamicStore* SCDynamicStoreRef;
struct Lease { struct in_addr addr, mask, router; };
struct DnsServers { size_t count; struct in_addr addrs[2]; };

static CFDictionaryRef g_last_set;
static Boolean store_set(SCDynamicStoreRef store, CFDictionaryRef keys, CFArrayRef remove, CFArrayRef notify) {
  (void)store;
  (void)remove;
  (void)notify;
  if (g_last_set) CFRelease(g_last_set);
  g_last_set = keys ? (CFDictionaryRef)CFRetain(keys) : NULL;
  return true;
}
static int sc_error(void) { return 0; }
static const char* sc_error_string(int e) { (void)e; return ""; }
""" + chunk + r"""
static uint32_t ip4(const char* s) {
  struct in_addr a;
  assert(inet_pton(AF_INET, s, &a) == 1);
  return a.s_addr;
}

int main(void) {
  struct DnsServers dns = {.count = 1, .addrs = {{.s_addr = ip4("1.1.1.1")}}};

  // Direct cellular lease (router == addr): Router present, no SupplementalMatchDomains.
  struct Lease direct = {.addr = {ip4("10.20.30.40")}, .mask = {ip4("255.255.255.255")}, .router = {ip4("10.20.30.40")}};
  assert(publish(NULL, &direct, &dns) == 1 && g_last_set != NULL);
  CFDictionaryRef ipv4 = CFDictionaryGetValue(g_last_set, CFSTR(SERVICE_KEY "IPv4"));
  CFDictionaryRef dns_dict = CFDictionaryGetValue(g_last_set, CFSTR(SERVICE_KEY "DNS"));
  assert(ipv4 && dns_dict);
  CFStringRef router = CFDictionaryGetValue(ipv4, CFSTR("Router"));
  assert(router && CFEqual(router, CFSTR("10.20.30.40")));
  assert(CFDictionaryGetValue(dns_dict, CFSTR("SupplementalMatchDomains")) == NULL);

  // Unrouted lease (router == 0): Router omitted, SupplementalMatchDomains retained.
  struct Lease unrouted = {.addr = {ip4("10.20.30.40")}, .mask = {ip4("255.255.255.0")}, .router = {0}};
  assert(publish(NULL, &unrouted, &dns) == 1 && g_last_set != NULL);
  ipv4 = CFDictionaryGetValue(g_last_set, CFSTR(SERVICE_KEY "IPv4"));
  dns_dict = CFDictionaryGetValue(g_last_set, CFSTR(SERVICE_KEY "DNS"));
  assert(CFDictionaryGetValue(ipv4, CFSTR("Router")) == NULL);
  assert(CFDictionaryGetValue(dns_dict, CFSTR("SupplementalMatchDomains")) != NULL);

  if (g_last_set) CFRelease(g_last_set);
  return 0;
}
"""
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "dns-publish"
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-framework", "CoreFoundation", "-x", "c", "-", "-o", exe],
                           input=code, text=True, check=True)
            subprocess.run([exe], check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()
