// SPDX-License-Identifier: GPL-3.0-or-later

// iOS's name lookups through Android's resolver, which uses the active network's DNS
// settings, including Private DNS (net.idroid.resolve4). Two ways in:
// - DNS-SD getaddrinfo requests from Network.framework, on com.apple.dnssd.service;
// - DNS queries from mDNSResponder, which answers libc's getaddrinfo (CFHost, C and C++
//   HTTP clients; issue #210). It asks the servers of iOS's DNS configuration, which configd
//   makes from the network services in its store: this daemon publishes en0's (its address
//   and router as the kernel reports them, as IPConfiguration would after DHCP) with this
//   daemon's own server at 127.0.0.1:53 as its DNS server.
#include <CoreFoundation/CoreFoundation.h>
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <notify.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <xpc/xpc.h>
#include <TargetConditionals.h>

#if defined(TARGET_OS_OSX) && TARGET_OS_OSX
#define IDROID_DNS_MAC 1
#endif

extern xpc_connection_t mach_listener(const char*, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");

enum { kTypeA = 1, kTypeAAAA = 28, kTypeHTTPS = 65, kClassIN = 1 };
static const struct in6_addr loopback6 = IN6ADDR_LOOPBACK_INIT;

// RFC 6761 assigns localhost and its subdomains to the local loopback interfaces.
static bool localhost_name(const char* name, size_t len) {
  static const char label[] = "localhost";
  size_t label_len = sizeof(label) - 1;
  if (len && name[len - 1] == '.') --len;
  // A dot escaped in a DNS-SD presentation name is part of a label.
  // Leave escaped names to the existing resolver, which rejects backslashes.
  if (len < label_len || memchr(name, '\\', len)) return false;
  size_t start = len - label_len;
  return (!start || name[start - 1] == '.') && !strncasecmp(name + start, label, label_len);
}

static size_t resolve_ipv4(const char* name, size_t len, bool local, uint32_t addresses[16]) {
  if (local) {
    addresses[0] = htonl(INADDR_LOOPBACK);
    return 1;
  }
  const size_t capacity = 16 * sizeof(*addresses);
  size_t bytes = capacity;
  if (sysctlbyname("net.idroid.resolve4", addresses, &bytes, (void*)name, len) || bytes > capacity)
    return 0;
  return bytes / sizeof(*addresses);
}

static void answer(xpc_connection_t peer, xpc_object_t request);
static int serve_queries(void);
static void publish_service(void);

enum { kRecheckSeconds = 10 };

static void start_udp(void* unused) {
  (void)unused;
  // en0's service names this daemon's server, so only once the server is there.
  if (serve_queries()) {
    publish_service();
    return;
  }
  // XPC keeps us alive after a transient bind failure. Retry the UDP side alone.
  dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, kRecheckSeconds * NSEC_PER_SEC),
                   dispatch_get_main_queue(), NULL, start_udp);
}

#ifdef IDROID_DNS_EMBEDDED
void idroid_dns_bridge_start(void) {
  static xpc_connection_t g_dns_listener;
  start_udp(NULL);
  g_dns_listener = mach_listener("com.apple.dnssd.service", NULL, XPC_CONNECTION_MACH_SERVICE_LISTENER);
  if (!g_dns_listener) return;
  xpc_connection_set_event_handler(g_dns_listener, ^(xpc_object_t peer) {
    if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
    xpc_connection_set_event_handler(peer, ^(xpc_object_t request) {
      xpc_type_t type = xpc_get_type(request);
      if (type == XPC_TYPE_DICTIONARY) answer(peer, request);
      else if (type == XPC_TYPE_ERROR) xpc_connection_cancel(peer);
    });
    xpc_connection_resume(peer);
  });
  xpc_connection_resume(g_dns_listener);
}
#else
int main(void) {
  start_udp(NULL);
  xpc_connection_t listener = mach_listener("com.apple.dnssd.service", NULL, XPC_CONNECTION_MACH_SERVICE_LISTENER);
  if (!listener) {
    // The embedded path returns here; the daemon keeps the UDP resolver that is already up
    // rather than dying on a NULL connection and being restarted into the same failure.
    fprintf(stderr, "idroid-dns: no DNS-SD service\n");
    dispatch_main();
  }
  xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
    if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
    xpc_connection_set_event_handler(peer, ^(xpc_object_t request) {
      xpc_type_t type = xpc_get_type(request);
      if (type == XPC_TYPE_DICTIONARY) answer(peer, request);
      else if (type == XPC_TYPE_ERROR) xpc_connection_cancel(peer);
    });
    xpc_connection_resume(peer);
  });
  xpc_connection_resume(listener);
  dispatch_main();
}
#endif

static void add_record(xpc_object_t results, const char* name, int type, const void* addr, size_t len) {
  xpc_object_t rr = xpc_dictionary_create(NULL, NULL, 0);
  xpc_dictionary_set_uint64(rr, "flags", 2);
  xpc_dictionary_set_uint64(rr, "rclass", kClassIN);
  xpc_dictionary_set_uint64(rr, "interface_index", 0);
  xpc_dictionary_set_int64(rr, "error", addr ? 0 : -65554);
  xpc_dictionary_set_data(rr, "rdata", addr ? addr : "", len);
  xpc_dictionary_set_uint64(rr, "rtype", type);
  xpc_dictionary_set_string(rr, "rname", name);
  xpc_dictionary_set_uint64(rr, "rprotocol", 1);
  xpc_array_append_value(results, rr);
  xpc_release(rr);
}

struct LookupQuery {
  char host[256];
  char name[256];
  size_t host_len;
  uint64_t req_id;
  int want_svcb;
};

static void answer(xpc_connection_t peer, xpc_object_t request) {
  const char* command = xpc_dictionary_get_string(request, "command");
  xpc_object_t params = xpc_dictionary_get_value(request, "params");
  const char* host = params && xpc_get_type(params) == XPC_TYPE_DICTIONARY ?
      xpc_dictionary_get_string(params, "hostname") : NULL;
  size_t host_len = host ? strlen(host) : 0;
  int lookup = command && !strcmp(command, "getaddrinfo") && host_len && host_len <= 254;
  xpc_object_t reply = xpc_dictionary_create_reply(request);
  if (reply) {
    xpc_dictionary_set_int64(reply, "error", lookup || (command && !strcmp(command, "stop")) ? 0 : -65544);
    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
  }
  if (!lookup) return;
  // Run the blocking Android resolver query concurrently so one slow lookup does not
  // head-of-line block other DNS requests on the same XPC connection.
  struct LookupQuery q;
  memcpy(q.host, host, host_len + 1);
  snprintf(q.name, sizeof q.name, "%s%s", q.host, q.host[host_len - 1] == '.' ? "" : ".");
  q.host_len = host_len;
  q.req_id = xpc_dictionary_get_uint64(request, "id");
  q.want_svcb = xpc_dictionary_get_value(params, "service_scheme") != NULL;
  xpc_retain(peer);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    uint32_t addresses[16];
    bool local = localhost_name(q.host, q.host_len);
    size_t count = resolve_ipv4(q.host, q.host_len, local, addresses);
    xpc_object_t results = xpc_array_create(NULL, 0);
    if (q.want_svcb) add_record(results, q.name, kTypeHTTPS, NULL, 0);
    add_record(results, q.name, kTypeAAAA, local ? &loopback6 : NULL, local ? sizeof(loopback6) : 0);
    if (!count) add_record(results, q.name, kTypeA, NULL, 0);
    for (size_t i = 0; i < count; ++i)
      add_record(results, q.name, kTypeA, &addresses[i], sizeof(addresses[i]));
    xpc_object_t event = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(event, "id", q.req_id);
    xpc_dictionary_set_value(event, "results", results);
    xpc_connection_send_message(peer, event);
    xpc_release(results);
    xpc_release(event);
    xpc_release(peer);
  });
}

// DNS queries (RFC 1035) on 127.0.0.1:53, for mDNSResponder: both loopback families are local.
// For other names, ask Android's resolver for A records, as for Network.framework's answers.
// The kernel keeps the port to iDroid (a local socket in the app's own directory).
enum { kDnsHeader = 12, kDnsMax = 512, kDnsTtl = 60 };

struct Query {
  int fd;
  struct sockaddr_storage from;
  socklen_t from_len;
  size_t len;
  uint8_t packet[kDnsMax + 1];  // distinguish an oversized datagram from an exact fit
};

static bool append_address(uint8_t* out, size_t* len, uint16_t type, const void* addr, size_t size) {
  // The owner is the question's name (a pointer to offset 12).
  const uint8_t rr[12] = {0xc0, kDnsHeader, 0, (uint8_t)type, 0, kClassIN,
                          0, 0, 0, kDnsTtl, 0, (uint8_t)size};
  if (*len + sizeof(rr) + size > kDnsMax) return false;
  memcpy(out + *len, rr, sizeof(rr));
  memcpy(out + *len + sizeof(rr), addr, size);
  *len += sizeof(rr) + size;
  return true;
}

static void reply(struct Query* q) {
  const uint8_t* p = q->packet;
  uint8_t out[kDnsMax];
  // The question: one, its name in labels (never compressed in a question).
  int rcode = 0, qend = 0, count = 0;
  char name[256];  // as Android's resolver takes it: absolute, with its last dot
  size_t at = kDnsHeader, name_len = 0;
  if (q->len < kDnsHeader || (p[2] & 0x80)) return;  // not a query
  if ((p[2] & 0x78) || p[4] || p[5] != 1) rcode = (p[2] & 0x78) ? 4 : 1;  // NOTIMP / FORMERR
  while (!rcode && at < q->len && p[at]) {
    size_t label = p[at++];
    if (label > 63 || at + label > q->len || at + label - kDnsHeader > 254) {
      rcode = 1;
      break;
    }
    // Preserve label boundaries in the dotted C string and pass only bytes
    // that Android's dnsproxyd command parser will leave alone.
    for (size_t i = 0; i < label; ++i) {
      uint8_t c = p[at + i];
      if (c <= ' ' || c == '.' || c == '"' || c == '\\') { rcode = 1; break; }
    }
    if (rcode) break;
    if (name_len) name[name_len++] = '.';
    memcpy(name + name_len, p + at, label);
    name_len += label;
    at += label;
  }
  if (!rcode && at + 5 > q->len) rcode = 1;
  if (!rcode && name_len) name[name_len++] = '.';  // the root label: no search domains
  if (!rcode) qend = (int)(at + 5);
  memcpy(out, p, rcode ? kDnsHeader : (size_t)qend);
  out[2] = 0x80 | (p[2] & 0x79);  // a response, the query's opcode and RD
  out[3] = 0x80 | rcode;          // RA
  out[4] = 0;
  out[5] = rcode ? 0 : 1;
  memset(out + 6, 0, 6);
  size_t len = rcode ? kDnsHeader : (size_t)qend;
  uint16_t type = rcode ? 0 : (uint16_t)(p[at + 1] << 8 | p[at + 2]);
  uint16_t qclass = rcode ? 0 : (uint16_t)(p[at + 3] << 8 | p[at + 4]);
  if (!rcode && qclass == kClassIN && name_len) {
    name[name_len] = 0;
    bool local = localhost_name(name, name_len);
    if (type == kTypeA) {
      uint32_t addresses[16];
      size_t found = resolve_ipv4(name, name_len, local, addresses);
      for (size_t i = 0; i < found; ++i) {
        if (!append_address(out, &len, type, &addresses[i], sizeof(addresses[i]))) break;
        ++count;
      }
    } else if (type == kTypeAAAA && local) {
      count = append_address(out, &len, type, &loopback6, sizeof(loopback6));
    }
  }
  out[7] = (uint8_t)count;
  sendto(q->fd, out, len, 0, (struct sockaddr*)&q->from, q->from_len);
}

// 1 where the server is listening.
static int serve_queries(void) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in addr = {.sin_len = sizeof addr, .sin_family = AF_INET, .sin_port = htons(53),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  if (fd < 0 || bind(fd, (struct sockaddr*)&addr, sizeof addr) != 0) {
    fprintf(stderr, "idroid-dns: no server at 127.0.0.1:53: %s\n", strerror(errno));
    if (fd >= 0) close(fd);
    return 0;
  }
  int flags = fcntl(fd, F_GETFL);
  if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
    fprintf(stderr, "idroid-dns: cannot make UDP socket nonblocking: %s\n", strerror(errno));
    close(fd);
    return 0;
  }
  dispatch_source_t source =
      dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0, dispatch_queue_create("dev.idroid.dns.udp", NULL));
  dispatch_source_set_event_handler(source, ^{
    for (;;) {
      struct Query* q = malloc(sizeof *q);
      if (!q) return;
      q->fd = fd;
      q->from_len = sizeof q->from;
      ssize_t n = recvfrom(fd, q->packet, sizeof q->packet, 0, (struct sockaddr*)&q->from, &q->from_len);
      if (n <= 0 || n > kDnsMax) {
        int error = errno;
        free(q);
        if (n >= 0 || error == EINTR) continue;
        return;
      }
      q->len = (size_t)n;
      // Android's resolver blocks: each query on its own, as the DNS-SD requests are.
      dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        reply(q);
        free(q);
      });
    }
  });
  dispatch_resume(source);
  return 1;
}

// en0's service in configd's store: State:/Network/Service/<id>/IPv4 and DNS. IPMonitor
// only marks a service routable and elects it primary when IPv4 carries a Router; without
// a primary service, configd drops a lone supplemental DNS resolver and leaves mDNSResponder
// with no DNS configuration. Direct routed links (cellular, 464XLAT CLAT, TUN VPNs) have no
// next-hop IPv4 gateway, so publishing en0's own IPv4 address as Router tells IPMonitor the
// default route is on-link. Looked at again every few seconds, as nothing tells this daemon
// when Android's network changes; published again when it has, or when the store has lost
// it (configd started again).
//
// The iOS SDK marks configd's store unavailable (it is the system's own interface there) and
// has no <net/route.h>, so the store's functions, its key and property names, the routing
// messages' layout, and the NECP client action/result constants are declared here: the names
// as SystemConfiguration exports them and its schema spells them, the routing layout as
// Darwin's routing sysctl writes it (struct rt_msghdr and RTF_*/RTAX_* in XNU's
// bsd/net/route.h), and the NECP action, TLV, and flag values from XNU's bsd/net/necp.h.
typedef const struct __SCDynamicStore* SCDynamicStoreRef;
extern SCDynamicStoreRef store_create(CFAllocatorRef, CFStringRef, void*, void*) __asm__("_SCDynamicStoreCreate");
extern Boolean store_set(SCDynamicStoreRef, CFDictionaryRef, CFArrayRef, CFArrayRef)
    __asm__("_SCDynamicStoreSetMultiple");
extern CFPropertyListRef store_copy(SCDynamicStoreRef, CFStringRef) __asm__("_SCDynamicStoreCopyValue");
extern int sc_error(void) __asm__("_SCError");
extern const char* sc_error_string(int) __asm__("_SCErrorString");
extern int necp_open(int flags) __asm__("_necp_open");
extern int necp_client_action(int necp_fd, uint32_t action, uint8_t* client_id,
                              size_t client_id_len, uint8_t* buffer, size_t buffer_size)
    __asm__("_necp_client_action");

#define SERVICE_KEY "State:/Network/Service/dev.idroid.en0/"
#define PROXY_KEY "State:/Network/Global/Proxies"

enum {
  kNetRtDump = 1,
  kRtfUp = 0x1,
  kRtfHost = 0x4,
  kAfInet = 2,
  kAfLink = 18,
  kRtaxDst = 0,
  kRtaxGateway = 1,
  kRtaxNetmask = 2,
  kRtaxMax = 8,
  kNecpActionAdd = 1,
  kNecpActionCopyUpdatedResult = 16,
  kNecpTlvInterfaceIndex = 5,
  kNecpTlvFlags = 7,
  kNecpFlagHasIpv4 = 0x4u,
  kNecpFlagSatisfied = 0x20u,
};
struct RouteMessage {
  uint16_t msglen;
  uint8_t version, type;
  uint16_t index;
  int32_t flags, addrs, pid, seq, error, use;
  uint32_t inits;
  uint32_t metrics[14];
};
_Static_assert(sizeof(struct RouteMessage) == 92, "struct rt_msghdr");

struct Lease {
  struct in_addr addr, mask, router;
};

struct DnsServers {
  size_t count;
  struct in_addr addrs[2];  // up to 2 host IPv4 resolvers + 127.0.0.1 fallback (BSD MAXNS = 3)
};

static void read_host_dns4(struct DnsServers* out) {
  memset(out, 0, sizeof *out);
  uint32_t raw[4] = {0, 0, 0, 0};
  size_t len = sizeof raw;
  if (sysctlbyname("net.idroid.dns4", raw, &len, NULL, 0) != 0) return;
  size_t total = len / sizeof(uint32_t);
  for (size_t i = 0; i < total && out->count < 2; ++i) {
    uint32_t h = ntohl(raw[i]);
    if (h == 0 || (h >> 24) == 127) continue;
    out->addrs[out->count++].s_addr = raw[i];
  }
}

static bool is_zero_netmask(const uint8_t* sa) {
  if (!sa) return false;
  size_t len = sa[0];
  if (len > 8) len = 8;
  for (size_t i = 4; i < len; ++i) {
    if (sa[i] != 0) return false;
  }
  return true;
}

// Parses a Darwin PF_ROUTE NET_RT_DUMP buffer for index's IPv4 default route.
// Returns 1 and writes the next-hop gateway (or local_addr for a direct AF_LINK
// default route) to *out_router, or 0 if no IPv4 default route exists on index.
static int parse_default_router(const uint8_t* table, size_t size, unsigned index,
                                struct in_addr local_addr, struct in_addr* out_router) {
  bool direct = false;
  for (size_t off = 0; off + sizeof(struct RouteMessage) <= size;) {
    struct RouteMessage rtm;
    memcpy(&rtm, table + off, sizeof rtm);
    if (rtm.msglen < sizeof rtm || off + rtm.msglen > size) break;
    size_t end = off + rtm.msglen;
    const uint8_t* found[kRtaxMax] = {0};
    size_t sa = off + sizeof rtm;
    // Each message: its header, then its addresses in RTA_ bit order, each rounded up to 4 bytes.
    for (int bit = 0; bit < kRtaxMax && sa + 2 <= end; ++bit) {
      if (!(rtm.addrs & (1 << bit))) continue;
      size_t sa_len = table[sa];
      size_t need = sa_len ? sa_len : 4;
      if (sa + need > end) break;
      found[bit] = table + sa;
      size_t step = sa_len ? ((sa_len + 3) & ~(size_t)3) : 4;
      if (sa + step > end) {
        sa = end;
        break;
      }
      sa += step;
    }
    const uint8_t* dst = found[kRtaxDst];
    const uint8_t* gw = found[kRtaxGateway];
    const uint8_t* mask = found[kRtaxNetmask];
    if (rtm.index == index && (rtm.flags & kRtfUp) && !(rtm.flags & kRtfHost) && dst &&
        dst[0] >= 8 && dst[1] == kAfInet && is_zero_netmask(mask) && gw && gw[0] >= 2) {
      uint32_t dst_ip = 0;
      memcpy(&dst_ip, dst + 4, sizeof dst_ip);
      if (dst_ip == 0) {
        if (gw[1] == kAfInet && gw[0] >= 8) {
          uint32_t gw_ip = 0;
          memcpy(&gw_ip, gw + 4, sizeof gw_ip);
          if (gw_ip != 0) {
            out_router->s_addr = gw_ip;
            return 1;
          }
        } else if (gw[1] == kAfLink) {
          direct = true;
        }
      }
    }
    off = end;
  }
  if (direct) {
    *out_router = local_addr;
    return 1;
  }
  return 0;
}

// Extracts the routed IPv4 interface index from a Darwin NECP client result TLV buffer.
static unsigned necp_result_routed_ifindex(const uint8_t* buf, size_t len) {
  uint32_t flags = 0, ifindex = 0;
  for (size_t off = 0; off + 5 <= len;) {
    uint8_t type = buf[off];
    uint32_t vlen = 0;
    memcpy(&vlen, buf + off + 1, sizeof vlen);
    if (vlen > len - off - 5) break;
    if (type == kNecpTlvFlags && vlen == sizeof flags)
      memcpy(&flags, buf + off + 5, sizeof flags);
    else if (type == kNecpTlvInterfaceIndex && vlen == sizeof ifindex)
      memcpy(&ifindex, buf + off + 5, sizeof ifindex);
    off += 5 + vlen;
  }
  if ((flags & (kNecpFlagHasIpv4 | kNecpFlagSatisfied)) == (kNecpFlagHasIpv4 | kNecpFlagSatisfied))
    return ifindex;
  return 0;
}

// 1 for a complete lease, 0 for no service. A failed snapshot (-1) must not
// withdraw the working resolver while a link change is still being observed.
static int read_lease(struct Lease* lease, unsigned necp_routed_ifindex) {
  memset(lease, 0, sizeof *lease);
  struct ifaddrs* list = NULL;
  if (getifaddrs(&list) != 0) return -1;
  for (struct ifaddrs* i = list; i; i = i->ifa_next) {
    if (strcmp(i->ifa_name, "en0") || !i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
    lease->addr = ((struct sockaddr_in*)i->ifa_addr)->sin_addr;
    if (i->ifa_netmask) lease->mask = ((struct sockaddr_in*)i->ifa_netmask)->sin_addr;
    break;
  }
  freeifaddrs(list);
  if (!lease->addr.s_addr) return 0;
  unsigned index = if_nametoindex("en0");
  int mib[6] = {CTL_NET, PF_ROUTE, 0, AF_INET, kNetRtDump, 0};
  size_t size = 0;
  if (!index || sysctl(mib, 6, NULL, &size, NULL, 0) != 0) return -1;
  if (size) {
    uint8_t* table = malloc(size);
    if (!table || sysctl(mib, 6, table, &size, NULL, 0) != 0) {
      free(table);
      return -1;
    }
    parse_default_router(table, size, index, lease->addr, &lease->router);
    free(table);
  }
  // A split-exclusion VPN routes Internet traffic over en0 without publishing a /0
  // route in NET_RT_DUMP; NECP still reports en0 as satisfied with IPv4.
  if (!lease->router.s_addr && necp_routed_ifindex == index) lease->router = lease->addr;
  return 1;
}

static CFArrayRef one_address(struct in_addr addr) {
  char text[INET_ADDRSTRLEN];
  inet_ntop(AF_INET, &addr, text, sizeof text);
  CFStringRef s = CFStringCreateWithCString(NULL, text, kCFStringEncodingUTF8);
  CFArrayRef array = CFArrayCreate(NULL, (const void**)&s, 1, &kCFTypeArrayCallBacks);
  CFRelease(s);
  return array;
}

static CFArrayRef server_addresses(const struct DnsServers* dns) {
  CFStringRef items[3] = {NULL, NULL, NULL};
  CFIndex count = 0;
  char text[INET_ADDRSTRLEN];
  if (dns) {
    for (size_t i = 0; i < dns->count && i < 2; ++i) {
      if (inet_ntop(AF_INET, &dns->addrs[i], text, sizeof text)) {
        CFStringRef s = CFStringCreateWithCString(NULL, text, kCFStringEncodingUTF8);
        if (s) items[count++] = s;
      }
    }
  }
  CFStringRef lo = CFStringCreateWithCString(NULL, "127.0.0.1", kCFStringEncodingUTF8);
  if (lo) items[count++] = lo;
  CFArrayRef array = CFArrayCreate(NULL, (const void**)items, count, &kCFTypeArrayCallBacks);
  for (CFIndex i = 0; i < count; ++i) CFRelease(items[i]);
  return array;
}

static CFDictionaryRef dictionary(const void** keys, const void** values, CFIndex count) {
  return CFDictionaryCreate(NULL, keys, values, count, &kCFTypeDictionaryKeyCallBacks,
                            &kCFTypeDictionaryValueCallBacks);
}

// Sets en0's service (lease) or takes it away (NULL); 1 where the store took the change.
static int publish(SCDynamicStoreRef store, const struct Lease* lease, const struct DnsServers* dns_list) {
  CFStringRef ipv4_key = CFSTR(SERVICE_KEY "IPv4"), dns_key = CFSTR(SERVICE_KEY "DNS");
  Boolean done;
  if (!lease) {
    const void* keys[] = {ipv4_key, dns_key};
    CFArrayRef gone = CFArrayCreate(NULL, keys, 2, &kCFTypeArrayCallBacks);
    done = store_set(store, NULL, gone, NULL);
    CFRelease(gone);
  } else {
    CFArrayRef addresses = one_address(lease->addr), masks = one_address(lease->mask),
               router = one_address(lease->router), servers = server_addresses(dns_list);
    const void* ipv4_keys[] = {CFSTR("Addresses"), CFSTR("SubnetMasks"), CFSTR("InterfaceName"), CFSTR("Router")};
    const void* ipv4_values[] = {addresses, masks, CFSTR("en0"), CFArrayGetValueAtIndex(router, 0)};
    // Routed links carry a Router (gateway or en0's own IPv4 for direct routes) so
    // IPMonitor elects dev.idroid.en0 primary; fall back to a supplemental root-domain
    // resolver only when no route is present.
    const void* root = CFSTR("");
    CFArrayRef domains = CFArrayCreate(NULL, &root, 1, &kCFTypeArrayCallBacks);
    const void* dns_keys[] = {CFSTR("ServerAddresses"), CFSTR("SupplementalMatchDomains")};
    const void* dns_values[] = {servers, domains};
    CFDictionaryRef ipv4 = dictionary(ipv4_keys, ipv4_values, lease->router.s_addr ? 4 : 3);
    CFDictionaryRef dns = dictionary(dns_keys, dns_values, lease->router.s_addr ? 1 : 2);
    CFRelease(domains);
    const void* keys[] = {ipv4_key, dns_key};
    const void* values[] = {ipv4, dns};
    CFDictionaryRef both = dictionary(keys, values, 2);
    done = store_set(store, both, NULL, NULL);
    CFRelease(both);
    CFRelease(dns);
    CFRelease(ipv4);
    CFRelease(servers);
    CFRelease(router);
    CFRelease(masks);
    CFRelease(addresses);
  }
  if (!done) fprintf(stderr, "idroid-dns: cannot publish en0's service: %s\n", sc_error_string(sc_error()));
  return done;
}

#if !defined(IDROID_DNS_MAC)

enum ProxyReadStatus {
  kProxyReadError = -1,
  kProxyReadDisabled = 0,
  kProxyReadEnabled = 1,
};

static bool cf_truthy(CFDictionaryRef dict, CFStringRef key) {
  CFTypeRef value = CFDictionaryGetValue(dict, key);
  if (!value) return false;
  if (CFGetTypeID(value) == CFBooleanGetTypeID()) return CFBooleanGetValue((CFBooleanRef)value);
  if (CFGetTypeID(value) == CFNumberGetTypeID()) {
    int n = 0;
    return CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, &n) && n != 0;
  }
  return false;
}

static bool proxy_enabled(CFDictionaryRef proxies) {
  if (!proxies || CFGetTypeID(proxies) != CFDictionaryGetTypeID()) return false;
  return cf_truthy(proxies, CFSTR("HTTPEnable")) || cf_truthy(proxies, CFSTR("HTTPSEnable")) ||
         cf_truthy(proxies, CFSTR("SOCKSEnable")) || cf_truthy(proxies, CFSTR("ProxyAutoConfigEnable")) ||
         cf_truthy(proxies, CFSTR("ProxyAutoDiscoveryEnable"));
}

// The real en0 service in ServiceOrder. Settings writes proxy changes there;
// dev.idroid.en0 is only the synthetic service idroid-dns publishes. Skip missing
// or non-en0 services so a cellular/other service ahead of Wi-Fi cannot be chosen.
// An invalid service order is a read error. Only a valid search can disable the proxy.
static enum ProxyReadStatus preferences_proxies(CFDictionaryRef doc, CFDictionaryRef* out) {
  CFDictionaryRef services = CFDictionaryGetValue(doc, CFSTR("NetworkServices"));
  if (!services || CFGetTypeID(services) != CFDictionaryGetTypeID()) return kProxyReadError;
  CFStringRef cur_set = CFDictionaryGetValue(doc, CFSTR("CurrentSet"));
  if (!cur_set || CFGetTypeID(cur_set) != CFStringGetTypeID()) return kProxyReadError;
  CFStringRef prefix = CFSTR("/Sets/");
  CFIndex start = CFStringGetLength(prefix), length = CFStringGetLength(cur_set);
  if (!CFStringHasPrefix(cur_set, prefix) || start == length) return kProxyReadError;
  CFStringRef set_id = CFStringCreateWithSubstring(NULL, cur_set, CFRangeMake(start, length - start));
  if (!set_id) return kProxyReadError;
  CFDictionaryRef sets = CFDictionaryGetValue(doc, CFSTR("Sets"));
  CFDictionaryRef set = sets && CFGetTypeID(sets) == CFDictionaryGetTypeID()
                            ? CFDictionaryGetValue(sets, set_id) : NULL;
  CFRelease(set_id);
  if (!set || CFGetTypeID(set) != CFDictionaryGetTypeID()) return kProxyReadError;
  CFDictionaryRef network = CFDictionaryGetValue(set, CFSTR("Network"));
  CFDictionaryRef global = network && CFGetTypeID(network) == CFDictionaryGetTypeID()
                               ? CFDictionaryGetValue(network, CFSTR("Global")) : NULL;
  CFDictionaryRef ipv4 = global && CFGetTypeID(global) == CFDictionaryGetTypeID()
                             ? CFDictionaryGetValue(global, CFSTR("IPv4")) : NULL;
  CFArrayRef order = ipv4 && CFGetTypeID(ipv4) == CFDictionaryGetTypeID()
                         ? CFDictionaryGetValue(ipv4, CFSTR("ServiceOrder")) : NULL;
  if (!order || CFGetTypeID(order) != CFArrayGetTypeID()) return kProxyReadError;
  for (CFIndex i = 0; i < CFArrayGetCount(order); ++i) {
    CFStringRef id = CFArrayGetValueAtIndex(order, i);
    if (!id || CFGetTypeID(id) != CFStringGetTypeID()) return kProxyReadError;
    if (CFEqual(id, CFSTR("dev.idroid.en0"))) continue;
    CFDictionaryRef service = CFDictionaryGetValue(services, id);
    if (!service) continue;
    if (CFGetTypeID(service) != CFDictionaryGetTypeID()) return kProxyReadError;
    CFDictionaryRef iface = CFDictionaryGetValue(service, CFSTR("Interface"));
    if (!iface) continue;
    if (CFGetTypeID(iface) != CFDictionaryGetTypeID()) return kProxyReadError;
    CFStringRef device = CFDictionaryGetValue(iface, CFSTR("DeviceName"));
    if (!device) continue;
    if (CFGetTypeID(device) != CFStringGetTypeID()) return kProxyReadError;
    if (!CFEqual(device, CFSTR("en0"))) continue;
    CFDictionaryRef proxies = CFDictionaryGetValue(service, CFSTR("Proxies"));
    if (proxies && CFGetTypeID(proxies) != CFDictionaryGetTypeID()) return kProxyReadError;
    if (!proxy_enabled(proxies)) return kProxyReadDisabled;
    *out = (CFDictionaryRef)CFRetain(proxies);
    return kProxyReadEnabled;
  }
  return kProxyReadDisabled;
}

// Reads the real en0 service's Proxies from preferences.plist. A disabled proxy
// dictionary (Settings leaves one with no HTTPEnable/HTTPSEnable) is kProxyReadDisabled.
// A failed open, parse or malformed preferences is kProxyReadError: the caller keeps the
// existing store value until a later refresh succeeds.
static enum ProxyReadStatus read_preferences_proxies(CFDictionaryRef* out) {
  *out = NULL;
  CFURLRef url = CFURLCreateWithFileSystemPath(
      NULL, CFSTR("/private/var/preferences/SystemConfiguration/preferences.plist"),
      kCFURLPOSIXPathStyle, false);
  if (!url) return kProxyReadError;
  CFReadStreamRef stream = CFReadStreamCreateWithFile(NULL, url);
  CFRelease(url);
  if (!stream) return kProxyReadError;
  if (!CFReadStreamOpen(stream)) {
    CFRelease(stream);
    return kProxyReadError;
  }
  CFPropertyListRef plist = CFPropertyListCreateWithStream(NULL, stream, 0, kCFPropertyListImmutable, NULL, NULL);
  CFReadStreamClose(stream);
  CFRelease(stream);
  if (!plist) return kProxyReadError;
  enum ProxyReadStatus status = CFGetTypeID(plist) == CFDictionaryGetTypeID()
                                    ? preferences_proxies((CFDictionaryRef)plist, out)
                                    : kProxyReadError;
  CFRelease(plist);
  return status;
}

// Builds State:/Network/Global/Proxies as CFNetwork expects it: the flat proxy dictionary
// plus __SCOPED__/en0 for the only network interface iDroid exposes.
static CFDictionaryRef global_proxy_dictionary(CFDictionaryRef proxies) {
  if (!proxies) return NULL;
  CFMutableDictionaryRef flat = CFDictionaryCreateMutableCopy(NULL, 0, proxies);
  if (!flat) return NULL;
  CFDictionaryRemoveValue(flat, CFSTR("__SCOPED__"));
  CFMutableDictionaryRef scoped = CFDictionaryCreateMutable(
      NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  if (!scoped) {
    CFRelease(flat);
    return NULL;
  }
  CFDictionarySetValue(scoped, CFSTR("en0"), flat);
  CFMutableDictionaryRef global = CFDictionaryCreateMutableCopy(NULL, 0, flat);
  if (global) CFDictionarySetValue(global, CFSTR("__SCOPED__"), scoped);
  CFRelease(scoped);
  CFRelease(flat);
  return global;
}

static int publish_proxy(SCDynamicStoreRef store) {
  CFDictionaryRef proxies = NULL;
  enum ProxyReadStatus status = read_preferences_proxies(&proxies);
  if (status == kProxyReadError) {
    fprintf(stderr, "idroid-dns: cannot read proxy preferences; keeping existing proxy\n");
    return 0;
  }
  if (status == kProxyReadDisabled) {
    CFPropertyListRef existing = store_copy(store, CFSTR(PROXY_KEY));
    if (!existing) return 1;
    CFRelease(existing);
    const void* keys[] = {CFSTR(PROXY_KEY)};
    CFArrayRef gone = CFArrayCreate(NULL, keys, 1, &kCFTypeArrayCallBacks);
    Boolean done = store_set(store, NULL, gone, NULL);
    CFRelease(gone);
    if (done) notify_post("com.apple.system.config.proxy_change");
    if (!done) fprintf(stderr, "idroid-dns: cannot remove global proxies: %s\n", sc_error_string(sc_error()));
    return done;
  }
  CFDictionaryRef global = global_proxy_dictionary(proxies);
  CFRelease(proxies);
  if (!global) {
    fprintf(stderr, "idroid-dns: cannot build global proxy dictionary; keeping existing proxy\n");
    return 0;
  }
  CFPropertyListRef existing = store_copy(store, CFSTR(PROXY_KEY));
  if (existing && CFEqual(existing, global)) {
    CFRelease(existing);
    CFRelease(global);
    return 1;
  }
  if (existing) CFRelease(existing);
  const void* keys[] = {CFSTR(PROXY_KEY)};
  const void* values[] = {global};
  CFDictionaryRef dict = dictionary(keys, values, 1);
  Boolean done = store_set(store, dict, NULL, NULL);
  CFRelease(dict);
  CFRelease(global);
  if (done) notify_post("com.apple.system.config.proxy_change");
  if (!done) fprintf(stderr, "idroid-dns: cannot publish global proxies: %s\n", sc_error_string(sc_error()));
  return done;
}

#endif  // !defined(IDROID_DNS_MAC)

// Whether the store still has en0's service with the expected DNS ServerAddresses.
static int still_published(SCDynamicStoreRef store, const struct DnsServers* dns_list) {
  CFPropertyListRef dns = store_copy(store, CFSTR(SERVICE_KEY "DNS"));
  if (!dns) return 0;
  int ok = 0;
  if (CFGetTypeID(dns) == CFDictionaryGetTypeID()) {
    CFArrayRef arr = (CFArrayRef)CFDictionaryGetValue((CFDictionaryRef)dns, CFSTR("ServerAddresses"));
    CFIndex want_n = (CFIndex)(dns_list ? dns_list->count : 0) + 1;
    if (arr && CFGetTypeID(arr) == CFArrayGetTypeID() && CFArrayGetCount(arr) == want_n) {
      CFTypeRef last = CFArrayGetValueAtIndex(arr, want_n - 1);
      if (last && CFEqual(last, CFSTR("127.0.0.1"))) {
        ok = 1;
        for (size_t i = 0; dns_list && i < dns_list->count; ++i) {
          char text[INET_ADDRSTRLEN];
          if (!inet_ntop(AF_INET, &dns_list->addrs[i], text, sizeof text)) { ok = 0; break; }
          CFStringRef want = CFStringCreateWithCString(NULL, text, kCFStringEncodingUTF8);
          if (!want) { ok = 0; break; }
          CFTypeRef got = CFArrayGetValueAtIndex(arr, (CFIndex)i);
          if (!got || !CFEqual(got, want)) ok = 0;
          CFRelease(want);
          if (!ok) break;
        }
      }
    }
  }
  CFRelease(dns);
  if (!ok) return 0;
  CFPropertyListRef ipv4 = store_copy(store, CFSTR(SERVICE_KEY "IPv4"));
  if (!ipv4) return 0;
  CFRelease(ipv4);
  return 1;
}

static void publish_service(void) {
  dispatch_queue_t queue = dispatch_queue_create("dev.idroid.dns.service", NULL);
  // Subscribe to NECP route/DNS notifications before the first sync so network
  // switches publish immediately and split-route VPNs can confirm en0's routed state.
  static uint8_t client_id[16];
  int necp_fd = necp_open(0);
  dispatch_source_t necp_src = NULL;
  if (necp_fd >= 0) {
    uint8_t dummy = 0;
    if (necp_client_action(necp_fd, kNecpActionAdd, client_id, sizeof client_id, &dummy, 1) == 0) {
      necp_src = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)necp_fd, 0, queue);
    }
    if (!necp_src) {
      close(necp_fd);
      necp_fd = -1;
    }
  }
  // The session is the queue's: one that failed (configd gone, or back without it) is let go,
  // and the next look opens another and publishes again.
  __block SCDynamicStoreRef store = NULL;
  __block struct Lease last;
  __block struct DnsServers last_dns;
  memset(&last, 0, sizeof last);
  memset(&last_dns, 0, sizeof last_dns);
  __block int have = -1;  // what the store has: -1 unknown, 0 nothing, 1 the lease in last
  __block unsigned necp_routed_ifindex = 0;
  void (^sync_now)(void) = ^{
    if (necp_fd >= 0) {
      uint8_t buf[512];
      int n;
      while ((n = necp_client_action(necp_fd, kNecpActionCopyUpdatedResult, client_id,
                                     sizeof client_id, buf, sizeof buf)) > 0) {
        necp_routed_ifindex = necp_result_routed_ifindex(buf, (size_t)n);
      }
    }
    if (!store && !(store = store_create(NULL, CFSTR("dev.idroid.dns"), NULL, NULL))) {
      fprintf(stderr, "idroid-dns: no configd store: %s\n", sc_error_string(sc_error()));
      return;
    }
#if !defined(IDROID_DNS_MAC)
    // Proxy publication is independent of IPv4/DNS publication. A rejected proxy write
    // must not prevent the resolver from being registered; the next tick retries it.
    (void)publish_proxy(store);
#endif
    struct Lease now;
    int up = read_lease(&now, necp_routed_ifindex);
    if (up < 0) return;
    struct DnsServers dns;
    memset(&dns, 0, sizeof dns);
    if (up) read_host_dns4(&dns);
    if (up == have &&
        (!up || (!memcmp(&now, &last, sizeof now) && !memcmp(&dns, &last_dns, sizeof dns) &&
                 still_published(store, &dns)))) {
      return;
    }
    // Remembered only once the store has it, so a refused change is made again next time.
    if (!publish(store, up ? &now : NULL, &dns)) {
      CFRelease(store);
      store = NULL;
      have = -1;
      return;
    }
    last = now;
    last_dns = dns;
    have = up;
  };

  dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
  dispatch_source_set_event_handler(timer, sync_now);
  dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 0), kRecheckSeconds * NSEC_PER_SEC,
                            NSEC_PER_SEC);
  dispatch_resume(timer);

  if (necp_src) {
    dispatch_source_set_event_handler(necp_src, sync_now);
    dispatch_resume(necp_src);
  }
}
