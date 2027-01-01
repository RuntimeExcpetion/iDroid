# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the DNS daemon's startup path without Apple frameworks or real-time waits."""
from pathlib import Path
import subprocess
import tempfile
import unittest


def startup():
    source = (Path(__file__).resolve().parents[2] / "guest/dns/idroid-dns.c").read_text()
    boot = source[source.index("static int serve_queries(void);"):source.index("static void add_record(")]
    return r"""
#include <assert.h>
#include <stddef.h>
#include <stdio.h>  // the daemon says on stderr when it cannot publish its name
static int busy, attempts, published, listeners, no_listener, entered_main;
static void (*retry)(void *);
#define NSEC_PER_SEC 1000000000ull
static void schedule(unsigned long long delay, void (*f)(void *)) {
    assert(delay == 10 * NSEC_PER_SEC && !retry);
    retry = f;
}
#define dispatch_time(now, delay) (delay)
#define dispatch_after_f(when, queue, arg, func) schedule(when, func)
#define xpc_connection_t int
#define mach_listener(...) (no_listener ? 0 : ++listeners)
#define xpc_connection_set_event_handler(peer, handler) assert((peer) != 0)
#define xpc_connection_resume(peer) assert((peer) == 1)
#define dispatch_main() do { ++entered_main; return 0; } while (0)
#define main dns_main
""" + boot + r"""
#undef main
static int serve_queries(void) { return ++attempts > busy; }
static void publish_service(void) { assert(attempts > busy); ++published; }
int main(void) {
    for (busy = 0; busy <= 3; ++busy) {
        attempts = published = listeners = 0;
        assert(dns_main() == 0 && listeners == 1 && attempts == 1);
        for (int i = 0; i < busy; ++i) {
            assert(!published && retry);
            void (*next)(void *) = retry;
            retry = NULL;
            next(NULL);
        }
        assert(!retry && listeners == 1 && published == 1 && attempts == busy + 1);
    }
    // No DNS-SD listener: the daemon keeps the UDP resolver that is already up rather than
    // handing a NULL connection to XPC.
    busy = 0;
    attempts = published = listeners = entered_main = 0;
    no_listener = 1;
    assert(dns_main() == 0);
    // The resolver is up and published before the listener is asked for, no connection is handed
    // to XPC, and the process is in its run loop rather than returning out of it.
    assert(attempts == 1 && published == 1 && listeners == 0 && entered_main == 1);
}
"""


class DnsStartTest(unittest.TestCase):
    def test_busy_port_then_release(self):
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "dns-start"
            subprocess.run(["cc", "-std=c11", "-x", "c", "-", "-o", exe],
                           input=startup(), text=True, check=True)
            subprocess.run([exe], cwd=folder, check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()
