// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of who runs first while the system starts.
//   scripts/test-host.sh
#include <cstdio>
#include <initializer_list>

#include "../../kernel/start_order.h"

namespace cpu_topo = idroid::cpu_topo;
namespace start_order = idroid::start_order;
using start_order::Part;

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

static cpu_set_t cpus(std::initializer_list<int> list) {
  cpu_set_t s;
  CPU_ZERO(&s);
  for (int c : list) CPU_SET(c, &s);
  return s;
}

// A thread's affinity as Linux keeps it: what was asked for, within what the cpuset allows.
static cpu_set_t g_cpuset, g_mask;
static int g_sets;
static int g_gone = -1;  // a CPU that goes away once a thread is confined

static int fake_get(pid_t, size_t, cpu_set_t* out) {
  *out = g_mask;
  return 0;
}
static int fake_set(pid_t, size_t, const cpu_set_t* want) {
  cpu_set_t both;
  if (g_gone >= 0 && CPU_COUNT(want) == 2) CPU_CLR(g_gone, &g_cpuset);
  CPU_AND(&both, want, &g_cpuset);
  if (CPU_COUNT(&both) == 0) {
    errno = EINVAL;
    return -1;
  }
  g_mask = both;
  ++g_sets;
  return 0;
}
static constexpr start_order::Affinity kFake{fake_get, fake_set};

static cpu_topo::Info phone() {  // four efficiency, four performance CPUs and a prime
  cpu_topo::Info t{};
  t.total = 9;
  t.heterogeneous = true;
  t.e_mask = cpus({0, 1, 2, 3});
  t.p_mask = cpus({4, 5, 6, 7, 8});
  t.all_mask = cpus({0, 1, 2, 3, 4, 5, 6, 7, 8});
  return t;
}

static bool mask_is(std::initializer_list<int> want) {
  const cpu_set_t w = cpus(want);
  return CPU_EQUAL(&g_mask, &w);
}

int main() {
  check(start_order::part_of("/usr/sbin/notifyd") == Part::kFirst, "a server SpringBoard waits for goes first");
  check(start_order::part_of("/usr/libexec/localizationswitcherd") == Part::kFirst,
        "and so does one that backboardd waits for");
  check(start_order::part_of("/usr/libexec/searchd") == Part::kLater, "an indexer comes later");
  check(start_order::part_of("/System/Library/CoreServices/SpringBoard.app/SpringBoard") == Part::kUsual,
        "SpringBoard is as usual");
  check(start_order::part_of("/usr/libexec/geod") == Part::kUsual, "one that a server the Home Screen needs waits for stays");
  check(start_order::part_of("/usr/libexec/searchd2") == Part::kUsual &&
            start_order::part_of("/searchd/x") == Part::kUsual,
        "only the whole name counts");
  check(start_order::part_of("") == Part::kUsual && start_order::part_of("searchd") == Part::kUsual &&
            start_order::part_of("/") == Part::kUsual,
        "no path, no name");

  check(start_order::left_ms(1000, 1000) == start_order::kStartMs, "the start begins");
  check(start_order::left_ms(1000, 1000 + start_order::kStartMs - 1) == 1, "the start's last moment");
  check(start_order::left_ms(1000, 1000 + start_order::kStartMs) == 0, "the start is over");
  check(start_order::left_ms(1000, 1000 + start_order::kStartMs, start_order::kLateMs) ==
            start_order::kLateMs - start_order::kStartMs &&
            start_order::left_ms(1000, 1000 + start_order::kLateMs, start_order::kLateMs) == 0,
        "a daemon can still come last for a while after it");
  check(start_order::left_ms(2000, 1000) == 0, "a time before it");
  check(start_order::left_ms() == 0, "no start noted, none to wait for");

  const cpu_topo::Info topo = phone();
  cpu_set_t few;
  g_cpuset = g_mask = topo.all_mask;
  check(start_order::confine(topo, &few, kFake) && mask_is({0, 1}), "confined to two efficiency CPUs");
  check(start_order::release_thread(topo, few, 0, kFake) && mask_is({0, 1, 2, 3, 4, 5, 6, 7, 8}), "given every CPU again");
  g_sets = 0;
  check(!start_order::release_thread(topo, few, 0, kFake) && g_sets == 0, "one that is not confined is let be");

  check(start_order::confine(topo, &few, kFake) && start_order::move_thread(few, topo.e_mask, 0, kFake) &&
            mask_is({0, 1, 2, 3}), "every efficiency CPU after the first minute");
  check(!start_order::move_thread(few, topo.e_mask, 0, kFake) && start_order::release_thread(topo, topo.e_mask, 0, kFake) &&
            CPU_COUNT(&g_mask) == 9, "and every CPU from those");
  check(start_order::quiet(99, start_order::kLookMs) && !start_order::quiet(100, start_order::kLookMs), "quiet under 2% of a CPU");

  g_mask = topo.p_mask;
  check(!start_order::confine(topo, &few, kFake) && mask_is({4, 5, 6, 7, 8}), "CPUs chosen for it stay (--p-cores)");
  g_mask = topo.e_mask;
  check(!start_order::confine(topo, &few, kFake) && mask_is({0, 1, 2, 3}), "CPUs chosen for it stay (--e-cores)");

  g_cpuset = g_mask = cpus({0, 1, 2, 3, 4, 5});
  check(start_order::confine(topo, &few, kFake) && mask_is({0, 1}), "confined within Android's cpuset");
  check(start_order::release_thread(topo, few, 0, kFake) && mask_is({0, 1, 2, 3, 4, 5}), "released within it");

  g_cpuset = g_mask = cpus({1, 2, 3, 4, 5, 6, 7, 8});
  check(start_order::confine(topo, &few, kFake) && mask_is({1, 2}), "two that Android allows, not one of the first two");
  check(start_order::release_thread(topo, few, 0, kFake) && mask_is({1, 2, 3, 4, 5, 6, 7, 8}), "released from those");
  g_cpuset = g_mask = cpus({3, 4, 5, 6, 7, 8});
  check(!start_order::confine(topo, &few, kFake) && mask_is({3, 4, 5, 6, 7, 8}), "only one of them allowed: nothing changes");
  g_cpuset = g_mask = topo.all_mask;
  g_gone = 1;
  check(!start_order::confine(topo, &few, kFake) && CPU_COUNT(&g_mask) == 8, "one taken away meanwhile: undone");
  g_gone = -1;

  g_cpuset = topo.all_mask;
  g_mask = cpus({1});
  few = cpus({0, 1});
  check(start_order::release_thread(topo, few, 0, kFake) && CPU_COUNT(&g_mask) == 9, "released with one of the two off");

  cpu_topo::Info same = phone();
  same.heterogeneous = false;
  g_mask = topo.all_mask;
  check(!start_order::confine(same, &few, kFake) && CPU_COUNT(&g_mask) == 9, "CPUs all alike: nothing changes");
  cpu_topo::Info one = phone();
  one.e_mask = cpus({0});
  check(!start_order::confine(one, &few, kFake) && CPU_COUNT(&g_mask) == 9, "a single efficiency CPU: nothing changes");

  printf(failures ? "%d failed\n" : "all ok\n", failures);
  return failures != 0;
}
