// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of cpufreq list parsing and big.LITTLE perflevel classification.
//   scripts/test-host.sh
#include <cstdio>
#include <initializer_list>
#include <thread>

#include "../../kernel/cpu_topo.h"
#include "../../kernel/home_cores.h"
#include "../../kernel/launch_boost.h"
#include "../../kernel/start_boost.h"

namespace idroid {
void logf(const char*, ...) {}
namespace commpage { uint64_t host_frequency() { return 26000000; } }  // an Exynos 2100, whose CNTFRQ_EL0 differs
}  // namespace idroid

namespace cpu_topo = idroid::cpu_topo;
namespace home_cores = idroid::home_cores;
namespace launch_boost = idroid::launch_boost;

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

static void test_start_boost() {
  namespace sb = idroid::start_boost;
  static int64_t now;
  static int calls;
  static uint32_t clamp;
  static long answer;
  now = 1000, calls = 0, clamp = 0, answer = 0;
  check(sb::sys_ticks(sb::kForkNs) == 1300000, "start boost: a window is in ticks of the measured rate");
  sb::g_now = [] { return now; };
  sb::g_ticks = [](int64_t ns) { return ns; };
  sb::g_clamped = [] { return static_cast<long>(clamp); };
  sb::g_clamp = [](uint32_t v) { ++calls; if (!answer) clamp = v; return answer; };
  sb::begin(100);
  sb::begin(50);
  check(sb::active() && clamp == 1024 && calls == 1, "start boost: a second begin asks nothing more");
  now += 99;
  sb::tick();
  check(sb::active(), "start boost: and does not shorten the window");
  {
    sb::ThreadGuard guard;
    check(clamp == 0, "start boost: a new thread inherits no clamp");
  }
  check(clamp == 1024, "start boost: its creator has it back");
  ++now;
  sb::tick();
  check(!sb::active() && clamp == 0, "start boost: the window ends");
  sb::begin(100);
  now += 100;
  for (int i = 0; i < 4; ++i) sb::on_trap();
  check(!sb::active() && clamp == 0, "start boost: at one of the next four traps");
  calls = 0;
  sb::tick();
  { sb::ThreadGuard guard; }
  check(calls == 0, "start boost: nothing is asked outside a window");
  sb::begin(100);
  sb::begin(100, sb::kFast);
  check(sb::active() && clamp == sb::kFast, "start boost: after a fork the parent asks for less");
  { sb::ThreadGuard guard; }
  check(clamp == sb::kFast, "start boost: and still does after a new thread");
  sb::begin(100);
  check(clamp == sb::kFastest, "start boost: until it starts a program itself");
  sb::end();
  check(!clamp, "start boost: nothing of either stays");
  clamp = 300;
  sb::begin(100);
  {
    sb::ThreadGuard guard;
    check(clamp == 300, "start boost: a new thread inherits the clamp there was");
  }
  check(clamp == 1024, "start boost: over another clamp");
  sb::end();
  check(clamp == 300, "start boost: which is put back");
  sb::begin(100);
  clamp = 512;
  sb::end();
  check(!sb::active() && clamp == 512, "start boost: one set meanwhile stays");
  sb::begin(100);
  clamp = 700;
  calls = 0;
  { sb::ThreadGuard guard; }
  check(!sb::active() && clamp == 700 && !calls, "start boost: and ends the window at a new thread");
  sb::begin(100, sb::kFast);
  check(sb::active() && clamp == 700, "start boost: a stronger clamp is not lowered after a fork");
  sb::begin(100);
  check(clamp == sb::kFastest, "start boost: only raised");
  sb::begin(100, sb::kFast);
  check(clamp == 700, "start boost: and lowered to what it was");
  sb::end();
  check(clamp == 700, "start boost: which stays");
  calls = 0;
  answer = -1;
  sb::begin(100);
  sb::begin(100);
  check(!sb::active() && calls == 1, "start boost: a host that refuses is asked once");
}

static cpu_topo::Policy make_policy(long max_khz, const char* list) {
  cpu_topo::Policy p{};
  p.max_khz = max_khz;
  CPU_ZERO(&p.mask);
  p.count = 0;
  cpu_topo::parse_cpu_list(list, &p.mask, &p.count);
  return p;
}

static bool has_exact_cpus(const cpu_set_t& set, std::initializer_list<int> want) {
  if (CPU_COUNT(&set) != static_cast<int>(want.size())) return false;
  for (int c : want) {
    if (!CPU_ISSET(c, &set)) return false;
  }
  return true;
}

int main() {
  test_start_boost();
  {
    check(!home_cores::before_clone().owns_lock(), "no placement lock without a watcher");
    home_cores::Placement state;
    home_cores::owner = &state;
    check(!home_cores::needs_watcher(false) && !state.enabled, "exec of a different image disables placement");
    check(!home_cores::needs_watcher(true) && state.enabled, "reuse the watcher on exec");
    check(home_cores::before_clone().owns_lock(), "serialize main thread creation with placement");
    home_cores::owner = nullptr;
  }
  // 1. parse_cpu_list: spaces, ranges, commas, duplicates, empty/whitespace
  {
    cpu_set_t s;
    CPU_ZERO(&s);
    int count = 0;
    cpu_topo::parse_cpu_list("  ", &s, &count);
    check(count == 0 && CPU_COUNT(&s) == 0, "parse_cpu_list empty");

    cpu_topo::parse_cpu_list("0 2-4,3, 6-7\n", &s, &count);
    check(count == 6 && has_exact_cpus(s, {0, 2, 3, 4, 6, 7}),
          "parse_cpu_list ranges spaces duplicates");
  }

  // 2. Exact 10% inclusive separation threshold (2,000,000 vs 2,200,000 kHz)
  {
    const cpu_topo::Policy p[] = {
        make_policy(2000000, "0-3"),
        make_policy(2200000, "4-7"),
    };
    const cpu_topo::Info r = cpu_topo::classify(8, p, 2);
    check(r.total == 8 && r.heterogeneous && r.p_cpus == 4 && r.e_cpus == 4,
          "exact 10% separation -> 2 levels");
    check(has_exact_cpus(r.e_mask, {0, 1, 2, 3}) && has_exact_cpus(r.p_mask, {4, 5, 6, 7}),
          "exact 10% masks");
  }

  // 3. Just below 10% separation (2,000,000 vs 2,199,999 kHz) -> single perflevel
  {
    const cpu_topo::Policy p[] = {
        make_policy(2000000, "0-3"),
        make_policy(2199999, "4-7"),
    };
    const cpu_topo::Info r = cpu_topo::classify(8, p, 2);
    check(r.total == 8 && !r.heterogeneous && r.p_cpus == 8 && r.e_cpus == 0,
          "below 10% separation -> 1 level");
    check(CPU_COUNT(&r.p_mask) == 0 && CPU_COUNT(&r.e_mask) == 0 &&
              has_exact_cpus(r.all_mask, {0, 1, 2, 3, 4, 5, 6, 7}),
          "below 10% fallback masks");
  }

  // 4. Exact 5% E-cluster tolerance (1,000,000 and 1,050,000 grouped together as E)
  {
    const cpu_topo::Policy p[] = {
        make_policy(1000000, "0-1"),
        make_policy(1050000, "2-3"),
        make_policy(2000000, "4-7"),
    };
    const cpu_topo::Info r = cpu_topo::classify(8, p, 3);
    check(r.heterogeneous && r.e_cpus == 4 && r.p_cpus == 4 &&
              has_exact_cpus(r.e_mask, {0, 1, 2, 3}) && has_exact_cpus(r.p_mask, {4, 5, 6, 7}),
          "exact 5% tolerance groups both E clusters");
  }

  // 5. Just above 5% (1,000,000 vs 1,050,001) -> 1,050,001 treated as Performance
  {
    const cpu_topo::Policy p[] = {
        make_policy(1000000, "0-1"),
        make_policy(1050001, "2-3"),
        make_policy(2000000, "4-7"),
    };
    const cpu_topo::Info r = cpu_topo::classify(8, p, 3);
    check(r.heterogeneous && r.e_cpus == 2 && r.p_cpus == 6 &&
              has_exact_cpus(r.e_mask, {0, 1}) && has_exact_cpus(r.p_mask, {2, 3, 4, 5, 6, 7}),
          "above 5% splits middle cluster to P");
  }

  // 6. Exynos 2400e 4-cluster 10-core layout (SM-S731N)
  {
    const cpu_topo::Policy p[] = {
        make_policy(1959000, "0 1 2 3"),
        make_policy(2592000, "4 5 6"),
        make_policy(2900000, "7 8"),
        make_policy(3207000, "9"),
    };
    const cpu_topo::Info r = cpu_topo::classify(10, p, 4);
    check(r.total == 10 && r.heterogeneous && r.p_cpus == 6 && r.e_cpus == 4,
          "Exynos 2400e 4-cluster -> 6 P / 4 E");
    check(has_exact_cpus(r.e_mask, {0, 1, 2, 3}) &&
              has_exact_cpus(r.p_mask, {4, 5, 6, 7, 8, 9}),
          "Exynos 2400e exact E/P masks");
  }

  // 7. Fallbacks: 0 policies, 1 policy, incomplete partition, overlapping policies
  {
    const cpu_topo::Info r0 = cpu_topo::classify(8, nullptr, 0);
    check(r0.total == 8 && !r0.heterogeneous && r0.p_cpus == 8 && r0.e_cpus == 0,
          "0 policies -> homogeneous fallback");

    const cpu_topo::Policy p1[] = {make_policy(2400000, "0-7")};
    const cpu_topo::Info r1 = cpu_topo::classify(8, p1, 1);
    check(r1.total == 8 && !r1.heterogeneous && r1.p_cpus == 8 && r1.e_cpus == 0,
          "1 policy -> homogeneous fallback");

    const cpu_topo::Policy pinc[] = {
        make_policy(1800000, "0-3"),
        make_policy(2600000, "4-5"),
    };
    const cpu_topo::Info rinc = cpu_topo::classify(8, pinc, 2);
    check(rinc.total == 8 && !rinc.heterogeneous && rinc.p_cpus == 8 && rinc.e_cpus == 0 &&
              CPU_COUNT(&rinc.p_mask) == 0 && CPU_COUNT(&rinc.e_mask) == 0,
          "incomplete partition -> homogeneous fallback");

    const cpu_topo::Policy pov[] = {
        make_policy(1800000, "0-3"),
        make_policy(2600000, "3-7"),
    };
    const cpu_topo::Info rov = cpu_topo::classify(8, pov, 2);
    check(rov.total == 8 && !rov.heterogeneous && rov.p_cpus == 8 && rov.e_cpus == 0 &&
              CPU_COUNT(&rov.p_mask) == 0 && CPU_COUNT(&rov.e_mask) == 0,
          "overlapping partition -> homogeneous fallback");
  }

  // 8. Live host/device init() invariants
  {
    const cpu_topo::Info& live = cpu_topo::info();
    check(live.total >= 1 && live.p_cpus + live.e_cpus == live.total,
          "live p_cpus + e_cpus == total");
    check(CPU_COUNT(&live.all_mask) == live.total, "live all_mask count == total");
    if (live.heterogeneous) {
      check(live.p_cpus > 0 && live.e_cpus > 0 &&
                CPU_COUNT(&live.p_mask) == live.p_cpus &&
                CPU_COUNT(&live.e_mask) == live.e_cpus,
            "live heterogeneous counts match masks");
    } else {
      check(live.p_cpus == live.total && live.e_cpus == 0 &&
                CPU_COUNT(&live.p_mask) == 0 && CPU_COUNT(&live.e_mask) == 0,
            "live homogeneous fallback invariants");
    }
    printf("cputopotest: live total=%d heterogeneous=%d p=%d e=%d\n", live.total,
           live.heterogeneous ? 1 : 0, live.p_cpus, live.e_cpus);
  }

  // 9. qos_max_parallelism (BSDTHREAD_CTL_QOS_MAX_PARALLELISM)
  {
    const cpu_topo::Policy p26[] = {
        make_policy(3628800, "0-5"),
        make_policy(4608000, "6-7"),
    };
    const cpu_topo::Info het = cpu_topo::classify(8, p26, 2);
    cpu_set_t fast{}, allowed = het.all_mask;
    check(home_cores::choose(het, allowed, &fast) && has_exact_cpus(fast, {6, 7}),
          "Home first frame uses both allowed faster cores");
    CPU_CLR(6, &allowed);
    check(!home_cores::choose(het, allowed, &fast), "never pin the Home thread to a single CPU");
    check(!home_cores::choose(het, het.p_mask, &fast), "no affinity change when already confined");
    check(!home_cores::remaining(0, UINT32_MAX) && !home_cores::remaining(4, 5) &&
              !home_cores::remaining(5, 5) && home_cores::remaining(5, UINT32_MAX) == 6,
          "Home placement deadline handles cancellation, expiration and wrap");
    check(cpu_topo::qos_max_parallelism(het, 0, 0x3) == 2,
          "het 2P+6E realtime returns p_cpus");
    check(cpu_topo::qos_max_parallelism(het, 0, 0x2) == 2,
          "het 2P+6E realtime physical returns p_cpus");
    check(cpu_topo::qos_max_parallelism(het, 0, 0x6) == -2 &&
              cpu_topo::qos_max_parallelism(het, 0, 0x7) == -2,
          "het 2P+6E realtime cluster-shared returns ENOTSUP (-2)");
    check(cpu_topo::qos_max_parallelism(het, 1, 0x1) == 6 &&
              cpu_topo::qos_max_parallelism(het, 2, 0x1) == 6,
          "het 2P+6E maintenance/background return e_cpus");
    check(cpu_topo::qos_max_parallelism(het, 3, 0x1) == 8 &&
              cpu_topo::qos_max_parallelism(het, 4, 0x1) == 8 &&
              cpu_topo::qos_max_parallelism(het, 5, 0x1) == 8 &&
              cpu_topo::qos_max_parallelism(het, 6, 0x1) == 8,
          "het 2P+6E utility..user_interactive return total");
    check(cpu_topo::qos_max_parallelism(het, 2, 0x5) == -2 &&
              cpu_topo::qos_max_parallelism(het, 3, 0x5) == -2 &&
              cpu_topo::qos_max_parallelism(het, 6, 0x4) == -2,
          "het 2P+6E cluster-shared returns ENOTSUP (-2)");

    const cpu_topo::Info hom = cpu_topo::classify(8, nullptr, 0);
    cpu_set_t target{};
    check(!home_cores::choose(hom, hom.all_mask, &target), "no Home affinity on a homogeneous CPU");
    check(cpu_topo::qos_max_parallelism(hom, 0, 0x3) == 8 &&
              cpu_topo::qos_max_parallelism(hom, 1, 0x1) == 8 &&
              cpu_topo::qos_max_parallelism(hom, 6, 0x1) == 8 &&
              cpu_topo::qos_max_parallelism(hom, 6, 0x5) == -2,
          "hom 8-core returns total and cluster-shared ENOTSUP (-2)");

    check(cpu_topo::qos_max_parallelism(het, 0, 0x8) == -1 &&
              cpu_topo::qos_max_parallelism(het, 1, 0x2) == -1 &&
              cpu_topo::qos_max_parallelism(het, 0, 0x1) == -1 &&
              cpu_topo::qos_max_parallelism(het, 7, 0x1) == -1,
          "invalid flags or qos return -1");
  }

  // 10. Real 8-core layouts (3-cluster 4+3+1, 2+6, 1+3+2+2) and hotplugged-offline cores
  {
    auto make_mask = [](const char* list) {
      cpu_set_t s;
      CPU_ZERO(&s);
      int n = 0;
      cpu_topo::parse_cpu_list(list, &s, &n);
      return s;
    };

    // 3-cluster 4E + 3M + 1P (typical Snapdragon 8 Gen 1 / 8+ Gen 1)
    const cpu_topo::Policy p431[] = {
        make_policy(1804800, "0-3"),
        make_policy(2496000, "4-6"),
        make_policy(3000000, "7"),
    };
    const cpu_topo::Info r431 = cpu_topo::classify(8, p431, 3);
    check(r431.total == 8 && r431.heterogeneous && r431.p_cpus == 4 && r431.e_cpus == 4 &&
              has_exact_cpus(r431.e_mask, {0, 1, 2, 3}) &&
              has_exact_cpus(r431.p_mask, {4, 5, 6, 7}),
          "3-cluster 4+3+1 -> 4 P / 4 E");

    // 3-cluster with hotplugged-offline prime core (policy7 vanished, online 0-6)
    const cpu_set_t online_0_6 = make_mask("0-6");
    const cpu_topo::Info r431_off = cpu_topo::classify(8, p431, 2, &online_0_6);
    check(r431_off.total == 8 && r431_off.heterogeneous && r431_off.p_cpus == 4 &&
              r431_off.e_cpus == 4 && has_exact_cpus(r431_off.e_mask, {0, 1, 2, 3}) &&
              has_exact_cpus(r431_off.p_mask, {4, 5, 6, 7}) &&
              has_exact_cpus(r431_off.all_mask, {0, 1, 2, 3, 4, 5, 6, 7}),
          "3-cluster with offline prime CPU 7 preserves 4 P / 4 E and full masks");

    // 2P + 6E layout (Snapdragon 8 Elite / Oryon) with one P-core offline
    const cpu_topo::Policy p26_off[] = {
        make_policy(3532800, "0-5"),
        make_policy(4320000, "6"),
    };
    const cpu_topo::Info r26_off = cpu_topo::classify(8, p26_off, 2, &online_0_6);
    check(r26_off.total == 8 && r26_off.heterogeneous && r26_off.p_cpus == 2 &&
              r26_off.e_cpus == 6 && has_exact_cpus(r26_off.e_mask, {0, 1, 2, 3, 4, 5}) &&
              has_exact_cpus(r26_off.p_mask, {6, 7}),
          "2+6 with offline CPU 7 preserves 2 P / 6 E");

    // 1+3+2+2 layout (Snapdragon 8 Gen 3 / SM8650: 2 E + 2 M + 3 B + 1 Prime)
    const cpu_topo::Policy p1322[] = {
        make_policy(2265600, "0-1"),
        make_policy(2956800, "2-3"),
        make_policy(3148800, "4-6"),
        make_policy(3302400, "7"),
    };
    const cpu_topo::Info r1322 = cpu_topo::classify(8, p1322, 4);
    check(r1322.total == 8 && r1322.heterogeneous && r1322.p_cpus == 6 && r1322.e_cpus == 2 &&
              has_exact_cpus(r1322.e_mask, {0, 1}) &&
              has_exact_cpus(r1322.p_mask, {2, 3, 4, 5, 6, 7}),
          "1+3+2+2 -> 6 P / 2 E");

    // 1+3+2+2 with offline prime CPU 7
    const cpu_topo::Info r1322_off = cpu_topo::classify(8, p1322, 3, &online_0_6);
    check(r1322_off.total == 8 && r1322_off.heterogeneous && r1322_off.p_cpus == 6 &&
              r1322_off.e_cpus == 2 && has_exact_cpus(r1322_off.e_mask, {0, 1}) &&
              has_exact_cpus(r1322_off.p_mask, {2, 3, 4, 5, 6, 7}),
          "1+3+2+2 with offline CPU 7 preserves 6 P / 2 E");

    // Missing an ONLINE CPU still falls back to homogeneous even when online mask is passed
    const cpu_set_t online_all = make_mask("0-7");
    const cpu_topo::Info r_miss_online = cpu_topo::classify(8, p431, 2, &online_all);
    check(!r_miss_online.heterogeneous && r_miss_online.p_cpus == 8 && r_miss_online.e_cpus == 0 &&
              CPU_COUNT(&r_miss_online.p_mask) == 0 && CPU_COUNT(&r_miss_online.e_mask) == 0,
          "missing online CPU -> homogeneous fallback");

    // Offline E-core via affected_cpus fallback stays out of e_mask
    const cpu_set_t online_no_3 = make_mask("0-2,4-7");
    const cpu_topo::Policy p_aff[] = {
        make_policy(1800000, "0-2"),
        make_policy(2600000, "4-7"),
    };
    const cpu_topo::Info r_aff = cpu_topo::classify(8, p_aff, 2, &online_no_3);
    check(r_aff.total == 8 && r_aff.heterogeneous && r_aff.e_cpus == 3 && r_aff.p_cpus == 5 &&
              has_exact_cpus(r_aff.e_mask, {0, 1, 2}) &&
              has_exact_cpus(r_aff.p_mask, {3, 4, 5, 6, 7}),
          "offline E-core uncovered by affected_cpus stays out of e_mask");
  }

  // 11. Out-of-range policies (>= ncpu) are ignored and freq sources are never mixed
  {
    // Policy with CPUs all >= ncpu must not skew min_khz/max_khz.
    const cpu_topo::Policy p_oor_lo[] = {
        make_policy(1800000, "0-3"),
        make_policy(2800000, "4-7"),
        make_policy(500000, "8-9"),
    };
    const cpu_topo::Info r_oor_lo = cpu_topo::classify(8, p_oor_lo, 3);
    check(r_oor_lo.heterogeneous && r_oor_lo.e_cpus == 4 && r_oor_lo.p_cpus == 4 &&
              has_exact_cpus(r_oor_lo.e_mask, {0, 1, 2, 3}) &&
              has_exact_cpus(r_oor_lo.p_mask, {4, 5, 6, 7}),
          "out-of-range low-freq policy (>= ncpu) ignored in min_khz/max_khz");

    const cpu_topo::Policy p_oor_hom[] = {
        make_policy(2000000, "0-3"),
        make_policy(3500000, "4-7"),
    };
    const cpu_topo::Info r_oor_hom = cpu_topo::classify(4, p_oor_hom, 2);
    check(!r_oor_hom.heterogeneous && r_oor_hom.p_cpus == 4 && r_oor_hom.e_cpus == 0,
          "out-of-range high-freq policy (>= ncpu) does not trigger false heterogeneous split");

    auto make_raw = [](long ci_khz, long sc_khz, const char* list) {
      cpu_topo::RawPolicy rp{};
      rp.cpuinfo_khz = ci_khz;
      rp.scaling_khz = sc_khz;
      CPU_ZERO(&rp.mask);
      rp.count = 0;
      cpu_topo::parse_cpu_list(list, &rp.mask, &rp.count);
      return rp;
    };

    // Uniform cpuinfo_max_freq preferred over throttled scaling_max_freq.
    const cpu_topo::RawPolicy raw_ci[] = {
        make_raw(1800000, 1200000, "0-3"),
        make_raw(2800000, 1300000, "4-7"),
    };
    cpu_topo::Policy resolved[16]{};
    int n = cpu_topo::resolve_policy_freqs(8, raw_ci, 2, resolved, 16);
    check(n == 2 && resolved[0].max_khz == 1800000 && resolved[1].max_khz == 2800000,
          "resolve_policy_freqs uses cpuinfo_max_freq uniformly when available");

    // Partial cpuinfo_max_freq falls back uniformly to scaling_max_freq (no mixing).
    const cpu_topo::RawPolicy raw_partial[] = {
        make_raw(1800000, 1500000, "0-3"),
        make_raw(0, 2400000, "4-7"),
    };
    n = cpu_topo::resolve_policy_freqs(8, raw_partial, 2, resolved, 16);
    check(n == 2 && resolved[0].max_khz == 1500000 && resolved[1].max_khz == 2400000,
          "resolve_policy_freqs falls back uniformly to scaling_max_freq without mixing");

    // All cpuinfo_max_freq missing -> uniform scaling_max_freq.
    const cpu_topo::RawPolicy raw_sc[] = {
        make_raw(0, 1800000, "0-3"),
        make_raw(0, 2800000, "4-7"),
    };
    n = cpu_topo::resolve_policy_freqs(8, raw_sc, 2, resolved, 16);
    check(n == 2 && resolved[0].max_khz == 1800000 && resolved[1].max_khz == 2800000,
          "resolve_policy_freqs uses scaling_max_freq when cpuinfo_max_freq unavailable");

    // Disjoint sources (one only cpuinfo, one only scaling) must never be mixed.
    const cpu_topo::RawPolicy raw_disjoint[] = {
        make_raw(1800000, 0, "0-3"),
        make_raw(0, 2800000, "4-7"),
    };
    n = cpu_topo::resolve_policy_freqs(8, raw_disjoint, 2, resolved, 16);
    const cpu_topo::Info r_disjoint = cpu_topo::classify(8, resolved, n);
    check(n == 1 && !r_disjoint.heterogeneous,
          "resolve_policy_freqs never mixes disjoint cpuinfo/scaling sources");

    // Out-of-range scaling-only policy (CPUs 8-9 on an 8-CPU host) must be excluded
    // before voting so throttled scaling_max_freq does not override cpuinfo_max_freq.
    const cpu_topo::RawPolicy raw_oor_sc[] = {
        make_raw(1800000, 1200000, "0-3"),
        make_raw(2800000, 1200000, "4-7"),
        make_raw(0, 3200000, "8-9"),
    };
    n = cpu_topo::resolve_policy_freqs(8, raw_oor_sc, 3, resolved, 16);
    const cpu_topo::Info r_oor_sc = cpu_topo::classify(8, resolved, n);
    check(n == 2 && resolved[0].max_khz == 1800000 && resolved[1].max_khz == 2800000 &&
              r_oor_sc.heterogeneous && r_oor_sc.e_cpus == 4 && r_oor_sc.p_cpus == 4 &&
              has_exact_cpus(r_oor_sc.e_mask, {0, 1, 2, 3}) &&
              has_exact_cpus(r_oor_sc.p_mask, {4, 5, 6, 7}),
          "out-of-range scaling-only policy does not tip freq source away from cpuinfo");

    // Partially out-of-range policy has bits >= ncpu stripped.
    const cpu_topo::RawPolicy raw_span[] = {
        make_raw(1800000, 1200000, "0-3"),
        make_raw(2800000, 1200000, "4-9"),
    };
    n = cpu_topo::resolve_policy_freqs(8, raw_span, 2, resolved, 16);
    const cpu_topo::Info r_span = cpu_topo::classify(8, resolved, n);
    check(n == 2 && resolved[1].count == 4 && has_exact_cpus(resolved[1].mask, {4, 5, 6, 7}) &&
              r_span.heterogeneous && r_span.e_cpus == 4 && r_span.p_cpus == 4,
          "partially out-of-range policy strips CPU bits >= ncpu");
  }

  // 12. Commpage cluster count and CPU-to-cluster map consistency
  {
    const cpu_topo::Policy p_het[] = {
        make_policy(1800000, "0-3"),
        make_policy(2800000, "4-7"),
    };
    const cpu_topo::Info het = cpu_topo::classify(8, p_het, 2);
    uint8_t map[256];
    memset(map, 0xFF, sizeof map);
    cpu_topo::fill_cpu_to_cluster(het, map, sizeof map);
    bool het_ok = cpu_topo::cluster_count(het) == 2;
    for (int c = 0; c < 256; ++c) {
      const uint8_t want = (c >= 4 && c < 8) ? 1 : 0;
      if (map[c] != want) het_ok = false;
    }
    check(het_ok, "heterogeneous 4E+4P cluster map assigns E=0, P=1, tail=0");

    // Non-default ordering (P-cores first) still separates clusters cleanly.
    const cpu_topo::Policy p_rev[] = {
        make_policy(3200000, "0-1"),
        make_policy(1800000, "2-7"),
    };
    const cpu_topo::Info rev = cpu_topo::classify(8, p_rev, 2);
    memset(map, 0xFF, sizeof map);
    cpu_topo::fill_cpu_to_cluster(rev, map, sizeof map);
    bool rev_ok = cpu_topo::cluster_count(rev) == 2;
    for (int c = 0; c < 256; ++c) {
      const uint8_t want = (c < 2) ? 1 : 0;
      if (map[c] != want) rev_ok = false;
    }
    check(rev_ok, "heterogeneous P-first cluster map assigns P=1, E=0, tail=0");

    // Homogeneous host reports 1 cluster and zeros the entire table.
    const cpu_topo::Info hom = cpu_topo::classify(8, nullptr, 0);
    memset(map, 0xFF, sizeof map);
    cpu_topo::fill_cpu_to_cluster(hom, map, sizeof map);
    bool hom_ok = cpu_topo::cluster_count(hom) == 1;
    for (int c = 0; c < 256; ++c) {
      if (map[c] != 0) hom_ok = false;
    }
    check(hom_ok, "homogeneous cluster map reports 1 cluster and all zeros");

    // Truncated table length clamps safely without writing past len.
    uint8_t small_buf[6];
    memset(small_buf, 0xAA, sizeof small_buf);
    cpu_topo::fill_cpu_to_cluster(het, small_buf, 5);
    check(small_buf[0] == 0 && small_buf[3] == 0 && small_buf[4] == 1 && small_buf[5] == 0xAA,
          "fill_cpu_to_cluster respects buffer length");

    // What the guest reads as TPIDR_EL0: the CPU's number, its cluster from bit 12.
    check(cpu_topo::cpu_register(het, 0) == 0 && cpu_topo::cpu_register(het, 3) == 3 &&
              cpu_topo::cpu_register(het, 4) == 0x1004 && cpu_topo::cpu_register(het, 7) == 0x1007 &&
              cpu_topo::cpu_register(rev, 1) == 0x1001 && cpu_topo::cpu_register(hom, 7) == 7,
          "cpu_register packs the CPU and its cluster");
    // Threads started one after the other alternate between the clusters, whichever is the
    // larger, and in each go through all its CPUs.
    auto alternates = [](const cpu_topo::Info& t) {
      uint32_t cpus = 0;
      for (uint32_t n = 0; n < 16; ++n) {
        const uint32_t cpu = cpu_topo::thread_cpu(t, n);
        if (cpu >= 8 || !CPU_ISSET(cpu, n % 2 == 0 ? &t.p_mask : &t.e_mask)) return false;
        cpus |= 1u << cpu;
      }
      return cpus == 0xFF;
    };
    check(alternates(het) && alternates(rev), "consecutive threads alternate between the clusters");
    uint32_t cpus = 0;
    for (uint32_t n = 13; n < 21; ++n) cpus |= 1u << cpu_topo::thread_cpu(hom, n);
    check(cpus == 0xFF && cpu_topo::thread_cpu(het, UINT32_MAX) < 8, "one cluster: every CPU in turn");
  }

  // 10. Cold-launch main-thread fast-core placement (launch_boost.h)
  {
    check(launch_boost::should_boost("/Applications/Preferences.app/Preferences", true),
          "launch_boost accepts system UI app");
    check(launch_boost::should_boost("/var/containers/Bundle/Application/1234/Demo.app/Demo", true),
          "launch_boost accepts user-installed app");
    check(!launch_boost::should_boost("/Applications/Preferences.app/Preferences", false),
          "launch_boost rejects non-app process type");
    check(!launch_boost::should_boost("/System/Library/CoreServices/SpringBoard.app/SpringBoard", true),
          "launch_boost excludes SpringBoard / CoreServices");
    check(!launch_boost::should_boost("/Applications/PosterBoard.app/PosterBoard", true) &&
              !launch_boost::should_boost("/Applications/Spotlight.app/Spotlight", true) &&
              !launch_boost::should_boost("/Applications/InputUI.app/InputUI", true) &&
              !launch_boost::should_boost(
                  "/Applications/WidgetRenderer_Default.app/WidgetRenderer_Default", true) &&
              !launch_boost::should_boost("/Applications/MomentsUIService.app/MomentsUIService", true) &&
              !launch_boost::should_boost("/Applications/AAUIViewService.app/AAUIViewService", true) &&
              !launch_boost::should_boost(
                  "/Applications/SystemVoiceAssistant.app/SystemVoiceAssistant", true) &&
              !launch_boost::should_boost(
                  "/System/Library/PrivateFrameworks/Foo.framework/Helper.app/Helper", true),
          "launch_boost excludes persistent shells, widget renderers, and background UI services");
    check(!launch_boost::should_boost(
              "/System/Library/ExtensionKit/Extensions/Widget.appex/Widget", true) &&
              !launch_boost::should_boost(
                  "/Applications/Maps.app/PlugIns/GeneralMapsWidget.appex/GeneralMapsWidget", true),
          "launch_boost excludes .appex extensions");
    check(!launch_boost::should_boost(nullptr, true) && !launch_boost::should_boost("", true),
          "launch_boost rejects null or empty paths");

    struct FakeAff {
      int64_t now = 1000000000LL;
      cpu_set_t mask{};      // kernel task->cpus_mask
      cpu_set_t online{};    // kernel cpu_active_mask / /sys/devices/system/cpu/online
      cpu_set_t fallback{};  // cpuset fallback if all CPUs in mask go offline
      bool online_ok = true;
      bool p_faster = true;
      bool fail_next_set = false;
      int set_calls = 0;
      void (*on_set)(FakeAff&) = nullptr;        // runs at start of next setaffinity()
      void (*on_after_set)(FakeAff&) = nullptr;  // runs right after next setaffinity()

      cpu_set_t effective() const {
        cpu_set_t eff{};
        CPU_AND(&eff, &mask, &online);
        return eff;
      }

      void set_online(const cpu_set_t& next_online) {
        online = next_online;
        cpu_set_t eff = effective();
        if (CPU_COUNT(&eff) == 0) mask = fallback;
      }
    };
    static FakeAff fake;
    auto set_mask = [](std::initializer_list<int> cpus) {
      cpu_set_t s{};
      CPU_ZERO(&s);
      for (int c : cpus) CPU_SET(c, &s);
      return s;
    };
    fake.fallback = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.online = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    const launch_boost::Seams saved_seams = launch_boost::seams();
    launch_boost::seams().now_ns = []() { return fake.now; };
    launch_boost::seams().getaffinity = [](pid_t, size_t, cpu_set_t* m) {
      *m = fake.effective();
      return 0;
    };
    launch_boost::seams().setaffinity = [](pid_t, size_t, const cpu_set_t* m) {
      if (fake.on_set) {
        auto hook = fake.on_set;
        fake.on_set = nullptr;
        hook(fake);
      }
      if (fake.fail_next_set) {
        fake.fail_next_set = false;
        errno = EPERM;
        return -1;
      }
      cpu_set_t eff{};
      CPU_AND(&eff, m, &fake.online);
      if (CPU_COUNT(&eff) == 0) {
        errno = EINVAL;
        return -1;
      }
      fake.mask = *m;
      ++fake.set_calls;
      if (fake.on_after_set) {
        auto hook = fake.on_after_set;
        fake.on_after_set = nullptr;
        hook(fake);
      }
      return 0;
    };
    launch_boost::seams().read_online = [](cpu_set_t* m) {
      if (!fake.online_ok) return false;
      *m = fake.online;
      return true;
    };
    launch_boost::seams().p_faster_now = [](const cpu_set_t&, const cpu_set_t&) {
      return fake.p_faster;
    };

    const cpu_topo::Policy sm8850_p[] = {
        make_policy(3628800, "0-5"),
        make_policy(4608000, "6-7"),
    };
    const cpu_topo::Info sm8850 = cpu_topo::classify(8, sm8850_p, 2);
    const cpu_topo::Info hom = cpu_topo::classify(8, nullptr, 0);

    // Homogeneous or already-restricted affinity is a no-op (respects --p-cores / --e-cores).
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.set_calls = 0;
    check(!launch_boost::begin_with(hom) && !launch_boost::active() && fake.set_calls == 0,
          "launch_boost no-op on homogeneous topology");
    fake.mask = set_mask({0, 1, 2, 3, 4, 5});  // --e-cores
    check(!launch_boost::begin_with(sm8850) && !launch_boost::active() && fake.set_calls == 0,
          "launch_boost respects --e-cores restriction");
    fake.mask = set_mask({6, 7});  // --p-cores
    check(!launch_boost::begin_with(sm8850) && !launch_boost::active() && fake.set_calls == 0,
          "launch_boost respects --p-cores restriction");

    // Active placement pins to P-cores, CloneGuard temporarily restores for children and
    // re-applies on parent, fork child stays unboosted, and tick() expires at deadline.
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.now = 1000000000LL;
    check(launch_boost::begin_with(sm8850) && launch_boost::active() &&
              has_exact_cpus(fake.mask, {6, 7}),
          "launch_boost pins launching main thread to fast P-cores");

    {
      launch_boost::CloneGuard guard;
      check(has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 5, 6, 7}),
            "CloneGuard restores full affinity while cloning thread or process");
    }
    check(launch_boost::active() && has_exact_cpus(fake.mask, {6, 7}),
          "CloneGuard re-applies fast-core placement on parent before deadline");

    fake.now += launch_boost::kLimitNs - 1;
    launch_boost::tick();
    check(launch_boost::active() && has_exact_cpus(fake.mask, {6, 7}),
          "launch_boost stays active until deadline");
    fake.now += 1;
    launch_boost::tick();
    check(!launch_boost::active() && has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 5, 6, 7}),
          "launch_boost restores original affinity on deadline expiry");

    // CloneGuard expiring mid-clone leaves parent on saved mask.
    fake.now = 5000000000LL;
    check(launch_boost::begin_with(sm8850) && has_exact_cpus(fake.mask, {6, 7}),
          "launch_boost re-arms cleanly");
    {
      launch_boost::CloneGuard guard;
      fake.now += launch_boost::kLimitNs;
    }
    check(!launch_boost::active() && has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 5, 6, 7}),
          "CloneGuard does not re-apply placement after deadline passed");

    // fork() child calls after_fork(true) and does not inherit boost.
    fake.now = 9000000000LL;
    check(launch_boost::begin_with(sm8850) && has_exact_cpus(fake.mask, {6, 7}),
          "launch_boost active before fork");
    {
      launch_boost::CloneGuard guard;
      guard.after_fork(true);
    }
    check(!launch_boost::active() && has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 5, 6, 7}),
          "fork child clears launch_boost state and keeps full affinity");

    // Intervening external cpuset change is preserved by both CloneGuard and end().
    fake.now = 12000000000LL;
    check(launch_boost::begin_with(sm8850) && has_exact_cpus(fake.mask, {6, 7}),
          "launch_boost active before external cpuset change");
    fake.mask = set_mask({0, 1, 2, 3});  // external Android background cpuset change
    const int sets_before = fake.set_calls;
    launch_boost::end();
    check(!launch_boost::active() && fake.set_calls == sets_before &&
              has_exact_cpus(fake.mask, {0, 1, 2, 3}),
          "launch_boost::end preserves intervening external affinity change");

    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    check(launch_boost::begin_with(sm8850), "launch_boost re-armed for CloneGuard external test");
    fake.mask = set_mask({0, 1, 2, 3});
    const int sets_before_clone = fake.set_calls;
    {
      launch_boost::CloneGuard guard;
    }
    check(!launch_boost::active() && fake.set_calls == sets_before_clone &&
              has_exact_cpus(fake.mask, {0, 1, 2, 3}),
          "CloneGuard preserves intervening external affinity change and ends cleanly");

    // Thermal hotplug modeling with Linux effective affinity semantics (getaffinity = mask & online):
    const cpu_topo::Policy p44[] = {
        make_policy(1800000, "0-3"),
        make_policy(3000000, "4-7"),
    };
    const cpu_topo::Info het44 = cpu_topo::classify(8, p44, 2);

    // 1) Pre-existing offline P-core before begin_with(): getaffinity() already omits cpu7.
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.set_online(set_mask({0, 1, 2, 3, 4, 5, 6}));
    const int sets_before_offline = fake.set_calls;
    check(!launch_boost::begin_with(sm8850) && !launch_boost::active() &&
              fake.set_calls == sets_before_offline,
          "launch_boost skips pinning when only 1 P-core is online before begin_with");
    check(launch_boost::begin_with(het44) && launch_boost::active() &&
              has_exact_cpus(fake.effective(), {4, 5, 6}),
          "launch_boost pins to 3 online P-cores on 4P+4E when cpu7 is already offline");
    launch_boost::end();
    check(!launch_boost::active() && has_exact_cpus(fake.effective(), {0, 1, 2, 3, 4, 5, 6}),
          "launch_boost restores original effective mask on 4P+4E");

    // 2) TOCTOU hotplug race during begin_with(): cpu7 goes offline between initial
    // getaffinity() and setaffinity(), so post-set getaffinity() sees only 1 P-core on 2P+6E
    // and immediately restores the saved mask and aborts boost.
    fake.online = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.on_set = [](FakeAff& f) {
      cpu_set_t s{};
      CPU_ZERO(&s);
      for (int c = 0; c <= 6; ++c) CPU_SET(c, &s);
      f.set_online(s);
    };
    check(!launch_boost::begin_with(sm8850) && !launch_boost::active() &&
              has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 5, 6, 7}) &&
              has_exact_cpus(fake.effective(), {0, 1, 2, 3, 4, 5, 6}),
          "begin_with aborts and restores saved mask when P-core offlines during setaffinity");

    // Both P-cores offline during begin_with(): setaffinity fails with EINVAL, mask untouched.
    fake.online = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.on_set = [](FakeAff& f) {
      cpu_set_t s{};
      CPU_ZERO(&s);
      for (int c = 0; c <= 5; ++c) CPU_SET(c, &s);
      f.set_online(s);
    };
    check(!launch_boost::begin_with(sm8850) && !launch_boost::active() &&
              has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 5, 6, 7}) &&
              has_exact_cpus(fake.effective(), {0, 1, 2, 3, 4, 5}),
          "begin_with fails cleanly when all P-cores offline during setaffinity");

    // 4P+4E TOCTOU race: cpu7 offlines during setaffinity -> tightens to {4,5,6}, stays
    // active, and still restores full {0..7} even after cpu7 comes back online.
    fake.online = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.on_set = [](FakeAff& f) {
      cpu_set_t s{};
      CPU_ZERO(&s);
      for (int c = 0; c <= 6; ++c) CPU_SET(c, &s);
      f.set_online(s);
    };
    check(launch_boost::begin_with(het44) && launch_boost::active() &&
              has_exact_cpus(fake.mask, {4, 5, 6}) && has_exact_cpus(fake.effective(), {4, 5, 6}),
          "begin_with tightens to remaining >= 2 online P-cores on 4P+4E hotplug race");
    fake.set_online(set_mask({0, 1, 2, 3, 4, 5, 6, 7}));  // cpu7 comes back online
    launch_boost::end();
    check(!launch_boost::active() && has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 5, 6, 7}),
          "end restores full saved mask after tightened 4P+4E boost and cpu7 returning online");

    // External affinity change right between setaffinity and post-set getaffinity is preserved:
    // outside requested set, single-core subset, and multi-core subset with all CPUs online.
    fake.online = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.on_after_set = [](FakeAff& f) {
      cpu_set_t s{};
      CPU_ZERO(&s);
      for (int c = 0; c <= 3; ++c) CPU_SET(c, &s);
      f.mask = s;
    };
    check(!launch_boost::begin_with(sm8850) && !launch_boost::active() &&
              has_exact_cpus(fake.mask, {0, 1, 2, 3}),
          "begin_with preserves intervening external affinity change during post-set check");

    fake.online = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.on_after_set = [](FakeAff& f) {
      cpu_set_t s{};
      CPU_ZERO(&s);
      CPU_SET(6, &s);
      f.mask = s;
    };
    const int sets_ext_single = fake.set_calls;
    check(!launch_boost::begin_with(sm8850) && !launch_boost::active() &&
              fake.set_calls == sets_ext_single + 1 && has_exact_cpus(fake.mask, {6}),
          "begin_with preserves external single-core subset when all CPUs remain online");

    fake.online = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.on_after_set = [](FakeAff& f) {
      cpu_set_t s{};
      CPU_ZERO(&s);
      for (int c = 4; c <= 6; ++c) CPU_SET(c, &s);
      f.mask = s;
    };
    const int sets_ext_multi = fake.set_calls;
    check(!launch_boost::begin_with(het44) && !launch_boost::active() &&
              fake.set_calls == sets_ext_multi + 1 && has_exact_cpus(fake.mask, {4, 5, 6}),
          "begin_with preserves external multi-core subset when all CPUs remain online");

    // 4P+4E tightening retry failure: first setaffinity succeeds ({4,5,6,7} -> effective {4,5,6}),
    // second setaffinity({4,5,6}) fails -> recovers saved mask instead of leaving thread pinned.
    fake.online = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.on_set = [](FakeAff& f) {
      cpu_set_t s{};
      CPU_ZERO(&s);
      for (int c = 0; c <= 6; ++c) CPU_SET(c, &s);
      f.set_online(s);
    };
    fake.on_after_set = [](FakeAff& f) { f.fail_next_set = true; };
    check(!launch_boost::begin_with(het44) && !launch_boost::active() &&
              has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 5, 6, 7}) &&
              has_exact_cpus(fake.effective(), {0, 1, 2, 3, 4, 5, 6}),
          "begin_with restores saved mask if tightening retry setaffinity fails while owned");

    // Same retry failure, but an external subset change intervened before the failed retry:
    // recovery must leave the external mask untouched.
    fake.online = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.on_set = [](FakeAff& f) {
      cpu_set_t s{};
      CPU_ZERO(&s);
      for (int c = 0; c <= 6; ++c) CPU_SET(c, &s);
      f.set_online(s);
    };
    fake.on_after_set = [](FakeAff& f) {
      f.on_set = [](FakeAff& g) {
        cpu_set_t s{};
        CPU_ZERO(&s);
        CPU_SET(4, &s);
        g.mask = s;
        g.fail_next_set = true;
      };
    };
    check(!launch_boost::begin_with(het44) && !launch_boost::active() &&
              has_exact_cpus(fake.mask, {4}),
          "failed tightening retry preserves external mask if ownership was lost before retry");

    // 3) Mid-launch hotplug on 2P+6E: cpu7 goes offline after placement on {6,7}.
    // getaffinity() now returns {6}, yet end() recognizes hotplug and restores full {0..7}.
    fake.online = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    check(launch_boost::begin_with(sm8850) && has_exact_cpus(fake.effective(), {6, 7}),
          "launch_boost armed on 2P+6E before mid-launch hotplug");
    fake.set_online(set_mask({0, 1, 2, 3, 4, 5, 6}));
    check(has_exact_cpus(fake.effective(), {6}), "cpu7 offlining shrinks effective mask to {6}");
    launch_boost::end();
    check(!launch_boost::active() && has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 5, 6, 7}) &&
              has_exact_cpus(fake.effective(), {0, 1, 2, 3, 4, 5, 6}),
          "launch_boost::end restores full saved mask when cpu7 offlined mid-launch");
    fake.set_online(set_mask({0, 1, 2, 3, 4, 5, 6, 7}));
    check(has_exact_cpus(fake.effective(), {0, 1, 2, 3, 4, 5, 6, 7}),
          "restored saved mask regains cpu7 automatically when cpu7 comes back online");

    // Mid-launch hotplug before CloneGuard on 2P+6E: restores saved mask for child and
    // abandons boost rather than re-pinning parent to single core {6}.
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    check(launch_boost::begin_with(sm8850), "launch_boost armed before CloneGuard hotplug");
    fake.set_online(set_mask({0, 1, 2, 3, 4, 5, 6}));
    {
      launch_boost::CloneGuard guard;
      check(has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 5, 6, 7}) &&
                has_exact_cpus(fake.effective(), {0, 1, 2, 3, 4, 5, 6}),
            "CloneGuard restores saved mask for child after mid-launch hotplug");
    }
    check(!launch_boost::active() && has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 5, 6, 7}) &&
              has_exact_cpus(fake.effective(), {0, 1, 2, 3, 4, 5, 6}),
          "CloneGuard abandons boost instead of re-pinning to a single online P-core");

    // Hotplug occurring *while* CloneGuard is open on 2P+6E: dtor catches < 2 online P-cores.
    fake.set_online(set_mask({0, 1, 2, 3, 4, 5, 6, 7}));
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    check(launch_boost::begin_with(sm8850), "launch_boost armed before in-guard hotplug");
    {
      launch_boost::CloneGuard guard;
      fake.set_online(set_mask({0, 1, 2, 3, 4, 5, 6}));
    }
    check(!launch_boost::active() && has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 5, 6, 7}) &&
              has_exact_cpus(fake.effective(), {0, 1, 2, 3, 4, 5, 6}),
          "~CloneGuard aborts boost and keeps saved mask if cpu7 offlines mid-clone");

    // All placed P-cores go offline mid-launch: kernel fallback mask is left untouched.
    fake.set_online(set_mask({0, 1, 2, 3, 4, 5, 6, 7}));
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    check(launch_boost::begin_with(sm8850), "launch_boost armed before all-P-offline test");
    fake.set_online(set_mask({0, 1, 2, 3, 4, 5}));
    const int sets_all_offline = fake.set_calls;
    launch_boost::end();
    check(!launch_boost::active() && fake.set_calls == sets_all_offline &&
              has_exact_cpus(fake.effective(), {0, 1, 2, 3, 4, 5}),
          "end leaves kernel fallback mask intact when all placed P-cores went offline");

    // 4) Mid-launch hotplug on 4P+4E: cpu7 offlines leaving 3 P-cores -> CloneGuard restores
    // for child, re-applies and tightens to {4,5,6}, and end() restores full {0..7}.
    fake.set_online(set_mask({0, 1, 2, 3, 4, 5, 6, 7}));
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    check(launch_boost::begin_with(het44) && has_exact_cpus(fake.effective(), {4, 5, 6, 7}),
          "launch_boost armed on 4P+4E");
    fake.set_online(set_mask({0, 1, 2, 3, 4, 5, 6}));
    {
      launch_boost::CloneGuard guard;
      check(has_exact_cpus(fake.effective(), {0, 1, 2, 3, 4, 5, 6}),
            "4P+4E CloneGuard restores full mask for child after cpu7 offlines");
    }
    check(launch_boost::active() && has_exact_cpus(fake.mask, {4, 5, 6}) &&
              has_exact_cpus(fake.effective(), {4, 5, 6}),
          "4P+4E ~CloneGuard re-applies remaining 3 online P-cores");
    fake.set_online(set_mask({0, 1, 2, 3, 4, 5, 6, 7}));
    launch_boost::end();
    check(!launch_boost::active() && has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 5, 6, 7}),
          "4P+4E end restores full saved mask after cpu7 returns online");

    // 5) Genuine external subset change while cpu7 stays online MUST be preserved (not
    // mistaken for hotplug offlining).
    fake.set_online(set_mask({0, 1, 2, 3, 4, 5, 6, 7}));
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    check(launch_boost::begin_with(sm8850), "launch_boost armed before external subset test");
    fake.mask = set_mask({6});  // external narrowing to {6} while cpu7 is still online
    const int sets_ext_sub_end = fake.set_calls;
    launch_boost::end();
    check(!launch_boost::active() && fake.set_calls == sets_ext_sub_end &&
              has_exact_cpus(fake.mask, {6}),
          "end preserves external single-core affinity when cpu7 is still online");

    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    check(launch_boost::begin_with(sm8850), "launch_boost re-armed for CloneGuard subset test");
    fake.mask = set_mask({6});
    const int sets_ext_sub_clone = fake.set_calls;
    {
      launch_boost::CloneGuard guard;
    }
    check(!launch_boost::active() && fake.set_calls == sets_ext_sub_clone &&
              has_exact_cpus(fake.mask, {6}),
          "CloneGuard preserves external single-core affinity when cpu7 is still online");

    // External affinity change while CloneGuard is open is preserved by ~CloneGuard().
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    check(launch_boost::begin_with(sm8850), "launch_boost armed before in-guard external test");
    int sets_mid_clone = 0;
    {
      launch_boost::CloneGuard guard;
      fake.mask = set_mask({0, 1, 2, 3});
      sets_mid_clone = fake.set_calls;
    }
    check(!launch_boost::active() && fake.set_calls == sets_mid_clone &&
              has_exact_cpus(fake.mask, {0, 1, 2, 3}),
          "~CloneGuard preserves external affinity change that happened during clone");

    // 6) Unreadable /sys/devices/system/cpu/online: normal placement and TOCTOU post-set
    // validation still work (no sysfs needed); mid-launch mismatch stays conservative.
    fake.online_ok = false;
    fake.set_online(set_mask({0, 1, 2, 3, 4, 5, 6, 7}));
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    check(launch_boost::begin_with(sm8850) && has_exact_cpus(fake.effective(), {6, 7}),
          "launch_boost works normally when /sys/devices/system/cpu/online is unreadable");
    launch_boost::end();
    check(!launch_boost::active() && has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 5, 6, 7}),
          "launch_boost restores cleanly on unchanged mask when sysfs online is unreadable");

    fake.on_set = [](FakeAff& f) {
      cpu_set_t s{};
      CPU_ZERO(&s);
      for (int c = 0; c <= 6; ++c) CPU_SET(c, &s);
      f.set_online(s);
    };
    check(!launch_boost::begin_with(sm8850) && !launch_boost::active() &&
              has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 5, 6, 7}),
          "begin_with still rejects 1-P-core TOCTOU race when sysfs online is unreadable");

    fake.online_ok = true;
    fake.set_online(set_mask({0, 1, 2, 3, 4, 5, 6, 7}));

    // 7) Live frequency guard: skip narrowing when vendor thermal/power caps hold P <= other.
    fake.mask = set_mask({0, 1, 2, 3, 4, 5, 6, 7});
    fake.p_faster = false;
    const int sets_before_throttled = fake.set_calls;
    check(!launch_boost::begin_with(sm8850) && !launch_boost::active() &&
              fake.set_calls == sets_before_throttled &&
              has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 5, 6, 7}),
          "begin_with skips pinning when live scaling_max_freq caps P cluster <= other CPUs");
    fake.p_faster = true;
    check(launch_boost::begin_with(sm8850) && launch_boost::active() &&
              has_exact_cpus(fake.effective(), {6, 7}),
          "begin_with activates again once P cluster live frequency exceeds other CPUs");
    launch_boost::end();

    // Home uses the same effective/stored distinction. A successful write
    // may also drop an unavailable CPU from the task's *stored* affinity.
    {
      home_cores::Placement home;
      home.watcher = -1;  // separate, unplaced thread
      home_cores::Affinity sys{
          [](pid_t tid, size_t, cpu_set_t* m) {
            *m = tid == -1 ? fake.online : fake.effective();
            return 0;
          },
          launch_boost::seams().setaffinity,
          [](cpu_set_t* m) {
            *m = fake.mask;
            return true;
          }};
      const auto full = het44.all_mask;
      const auto reduced = set_mask({0, 1, 2, 3, 4, 5, 6});
      fake.mask = fake.online = full;
      home.start(het44, sys);
      fake.set_online(reduced);
      home.restore(sys);
      check(!home.placed && !home.partial && CPU_EQUAL(&fake.mask, &full),
            "Home restores the original mask when hotplug only hides a CPU");

      auto clip = [](FakeAff& f) { f.mask = f.effective(); };
      home.start(het44, sys);  // CPU 7 was already inactive before the touch.
      fake.on_after_set = clip;
      home.restore(sys);
      check(!home.placed && home.partial && CPU_EQUAL(&fake.mask, &reduced),
            "Home releases the fast cluster immediately on a clipped restore");
      int n = fake.set_calls;
      home.restore(sys);
      check(home.partial && fake.set_calls == n, "Home does not rewrite a still-clipped mask");
      home.start(het44, sys);
      fake.on_after_set = clip;
      home.restore(sys);
      fake.set_online(full);
      home.restore(sys);
      check(!home.partial && CPU_EQUAL(&fake.mask, &full),
            "Home preserves the full target across another touch until the CPU returns");

      home.start(het44, sys);
      fake.mask = set_mask({4, 5, 6});
      fake.set_online(reduced);
      home.restore(sys);
      check(!home.placed && !home.partial && has_exact_cpus(fake.mask, {4, 5, 6}),
            "Home leaves an externally narrowed mask alone even during hotplug");

      // CPU 7 is hidden, so the new stored mask has the same visible bits.
      fake.mask = full;
      home.start(het44, sys);
      fake.mask = het44.p_mask;
      home.restore(sys);
      check(!home.placed && CPU_EQUAL(&fake.mask, &het44.p_mask),
            "Home respects a change hidden from getaffinity");

      fake.mask = fake.online = full;
      fake.on_set = [](FakeAff& f) {
        CPU_CLR(7, &f.online);
        CPU_CLR(6, &f.online);
        CPU_CLR(5, &f.online);
      };
      fake.on_after_set = clip;
      home.start(het44, sys);
      check(!home.placed && CPU_EQUAL(&fake.mask, &full),
            "Home releases a placement clipped to one fast CPU during set");

      fake.mask = fake.online = full;
      home.start(het44, sys);
      fake.set_online(reduced);
      fake.on_after_set = clip;
      home.restore(sys);
      fake.mask = set_mask({0, 2, 4});
      fake.set_online(full);
      home.restore(sys);
      check(!home.partial && has_exact_cpus(fake.mask, {0, 2, 4}),
            "Home abandons a pending restore on an external change");

      fake.mask = fake.online = full;
      home.start(het44, sys);
      fake.set_online(reduced);
      fake.on_after_set = clip;
      home.restore(sys);
      fake.set_online(full);
      auto unreadable = sys;
      unreadable.stored = [](cpu_set_t*) { return false; };
      n = fake.set_calls;
      home.restore(unreadable);
      check(home.partial && fake.set_calls == n && CPU_EQUAL(&fake.mask, &reduced),
            "Home keeps a pending restore without writing when reading the stored mask fails");
      home.restore(sys);
      check(!home.partial && CPU_EQUAL(&fake.mask, &full),
            "Home completes the pending restore once the stored mask is readable again");

      // A CPU disappears during placement. The kernel first stores a
      // smaller mask, then brings back the exact fast request before end.
      fake.mask = set_mask({0, 1, 2, 3, 4, 6, 7});
      fake.online = full;
      fake.on_set = [](FakeAff& f) { CPU_CLR(6, &f.online); };
      fake.on_after_set = clip;
      home.start(het44, sys);
      check(home.placed && has_exact_cpus(fake.mask, {4, 7}),
            "Home observes a clipped fast request");
      fake.set_online(full);
      fake.mask = set_mask({4, 6, 7});
      home.restore(sys);
      check(!home.placed && !home.partial && has_exact_cpus(fake.mask, {0, 1, 2, 3, 4, 6, 7}),
            "Home releases the exact fast request when the kernel reinstates it");
    }
    launch_boost::seams() = saved_seams;

    // Live kernel affinity test on heterogeneous hosts (e.g. pudding SM8850).
    cpu_set_t orig{};
    cpu_set_t live_fast{};
    if (sched_getaffinity(0, sizeof orig, &orig) == 0 &&
        home_cores::choose(cpu_topo::info(), orig, &live_fast)) {
      static bool observed_p_faster = false;
      static int p_faster_calls = 0;
      observed_p_faster = false;
      p_faster_calls = 0;
      auto& live_seams = launch_boost::seams();
      live_seams.p_faster_now = [](const cpu_set_t& fast, const cpu_set_t& other) {
        ++p_faster_calls;
        observed_p_faster = launch_boost::sys_p_faster_now(fast, other);
        return observed_p_faster;
      };
      const bool boosted = launch_boost::begin("/Applications/Preferences.app/Preferences", true);
      live_seams = saved_seams;
      check(p_faster_calls == 1 && boosted == observed_p_faster,
            "live launch_boost activation matches the scaling_max_freq sample taken during begin");
      if (boosted) {
        cpu_set_t cur{};
        check(sched_getaffinity(0, sizeof cur, &cur) == 0 && CPU_EQUAL(&cur, &live_fast),
              "live main thread affinity matches p_mask");
        cpu_set_t child_mask{};
        {
          launch_boost::CloneGuard guard;
          std::thread worker([&] { sched_getaffinity(0, sizeof child_mask, &child_mask); });
          worker.join();
        }
        check(CPU_EQUAL(&child_mask, &orig), "live spawned worker thread inherits full original mask");
        check(sched_getaffinity(0, sizeof cur, &cur) == 0 && CPU_EQUAL(&cur, &live_fast),
              "live main thread resumes p_mask after worker spawn");
        launch_boost::end();
        check(!launch_boost::active() && sched_getaffinity(0, sizeof cur, &cur) == 0 &&
                  CPU_EQUAL(&cur, &orig),
              "live launch_boost::end restores exact original affinity");
      }
    }
  }

  printf("cputopotest: %s\n", failures == 0 ? "PASS" : "FAIL");
  return failures == 0 ? 0 : 1;
}
