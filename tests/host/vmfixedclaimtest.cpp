// SPDX-License-Identifier: GPL-3.0-or-later

// Fixed non-overwrite reservations (vm::map_anon without VM_FLAGS_ANYWHERE / VM_FLAGS_OVERWRITE,
// used by memobj::remap and Mono AOT's vm_allocate -> vm_deallocate(page1) -> vm_remap(page1, FIXED)
// sequence) must claim their guest pages atomically under vm's allocator lock before running
// memobj::on_unmap / mmap(MAP_FIXED). Checking vm::is_free and marking later lets a concurrent
// vm::allocate or fixed map_anon steal the exact same address, causing double-ownership and
// SIGSEGV (SEGV_ACCERR).
//   scripts/test-host.sh
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_set>

#include "../../kernel/commpage.h"
#include "../../kernel/identity.h"
#include "../../kernel/log.h"
#include "../../kernel/memobj.h"
#include "../../kernel/signals.h"
#include "../../kernel/vm.h"

static thread_local sigjmp_buf g_fault_jmp;
static thread_local volatile sig_atomic_t g_fault_armed = 0;

static void reclaim_fault_handler(int sig) {
  if (g_fault_armed) {
    g_fault_armed = 0;
    siglongjmp(g_fault_jmp, 1);
  }
  signal(sig, SIG_DFL);
  raise(sig);
}

extern "C" int idroid_guest_write(void* dst, const void* src, size_t n) {
  if (sigsetjmp(g_fault_jmp, 1) != 0) return -1;
  g_fault_armed = 1;
  std::atomic_signal_fence(std::memory_order_seq_cst);
  auto* d = static_cast<volatile uint8_t*>(dst);
  auto* s = static_cast<const volatile uint8_t*>(src);
  for (size_t i = 0; i < n; ++i) d[i] = s[i];
  std::atomic_signal_fence(std::memory_order_seq_cst);
  g_fault_armed = 0;
  return 0;
}

extern "C" int idroid_guest_load_acq(const void* addr, uint64_t* out, unsigned size) {
  if (size != 8) return -1;
  if (sigsetjmp(g_fault_jmp, 1) != 0) return -1;
  g_fault_armed = 1;
  std::atomic_signal_fence(std::memory_order_seq_cst);
  uint64_t v = __atomic_load_n(static_cast<const uint64_t*>(addr), __ATOMIC_ACQUIRE);
  std::atomic_signal_fence(std::memory_order_seq_cst);
  g_fault_armed = 0;
  *out = v;
  return 0;
}

extern "C" int idroid_guest_store_rel(void* addr, uint64_t val, unsigned size) {
  if (size != 8) return -1;
  if (sigsetjmp(g_fault_jmp, 1) != 0) return -1;
  g_fault_armed = 1;
  std::atomic_signal_fence(std::memory_order_seq_cst);
  __atomic_store_n(static_cast<uint64_t*>(addr), val, __ATOMIC_RELEASE);
  std::atomic_signal_fence(std::memory_order_seq_cst);
  g_fault_armed = 0;
  return 0;
}

static std::atomic<uint64_t> g_hook_target{0};
static std::atomic<uint64_t> g_hook_stolen{0};

namespace idroid {

uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}

namespace commpage {
uint64_t absolute_time() { return 12345; }
}  // namespace commpage

namespace identity {
static bool use_mac;
bool mac() { return use_mac; }
}  // namespace identity

namespace memobj {
bool prepare_write(uint64_t, uint64_t) { return false; }
void forget_region(uint64_t, uint64_t) {}
void note_fresh(uint64_t, uint64_t) {}
void on_unmap(uint64_t addr, uint64_t len) {
  // Deterministic TOCTOU probe: while vm::map_anon(VM_FLAGS_FIXED) is between its free check
  // and mmap(MAP_FIXED), simulate another thread calling vm::allocate() after g_alloc_cur was
  // rewound to `addr`. With atomic claiming, `addr` is already marked used and cannot be handed out.
  uint64_t want = g_hook_target.load(std::memory_order_acquire);
  if (want && addr == want && len == vm::kPage) {
    g_hook_target.store(0, std::memory_order_release);
    uint64_t got = vm::allocate(vm::kPage, vm::kAllocHint);
    if (got) {
      if (got == want) g_hook_stolen.store(got, std::memory_order_release);
      vm::mark(got, vm::kPage, false);
    }
  }
}
void on_protect(uint64_t, uint64_t, int) {}
void reset_local() {}
bool region(uint64_t, Region*) { return false; }
}  // namespace memobj

}  // namespace idroid

using namespace idroid;

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

// Run each host layout in a fresh address space before the regular iOS tests.
static void test_mac_low_mapping(bool occupied) {
  const pid_t pid = fork();
  if (pid != 0) {
    int status;
    check(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status),
          occupied ? "low reservation collision" : "Mac fixed mapping with a small PAGEZERO");
    return;
  }
  identity::use_mac = true;
  constexpr uint64_t low = 0x7ffe0000;
  auto* word = reinterpret_cast<volatile uint32_t*>(low);
  // fork inherits the host layout. Probe the full optional range independently,
  // or keep one writable page in it for the deliberate collision.
  void* want = reinterpret_cast<void*>(occupied ? low : vm::kMacLowBase);
  const size_t len = occupied ? vm::kPage : vm::kGuestLo - vm::kMacLowBase;
  void* p = mmap(want, len, occupied ? PROT_READ | PROT_WRITE : PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
  if (p == MAP_FAILED && errno != EEXIST) {
    perror("probe low reservation");
    _exit(1);
  }
  // Older hosts may treat NOREPLACE as a hint and map elsewhere.
  const bool inherited = p != want;
  if (occupied && !inherited) *word = 99;
  else if (p != MAP_FAILED && munmap(p, len)) _exit(1);
  vm::reserve_all();
  uint64_t at = low;
  check(vm::map_anon(&at, vm::kPage, 0, 0, PROT_NONE) == 1, "default guard excludes low addresses");
  vm::set_pagezero(0x10000);
  if (occupied || inherited) {
    check(vm::reserved_lo() == vm::kGuestLo && vm::guest_lo() == vm::kGuestLo &&
              vm::map_anon(&at, vm::kPage, 0, 0x4000, PROT_NONE) == 1 && (inherited || *word == 99),
          "a host collision keeps the 4 GiB floor and rejects overwrite");
    if (inherited && !failures) puts("skip low mapping: inherited host mapping in the requested range");
    _exit(failures != 0);
  }
  check(vm::guest_lo() == vm::kMacLowBase && !vm::in_guest(vm::kMacLowBase - 1),
        "a small PAGEZERO never exposes host addresses");
  if (vm::map_anon(&at, vm::kPage, 0, 0, PROT_READ | PROT_WRITE) || at != low) _exit(1);
  *word = 42;
  check(vm::map_anon(&at, vm::kPage, 0, 0, PROT_NONE) == 3 && *word == 42 &&
            vm::mapped_bytes() == vm::kPage && !vm::page_free_unlocked(low),
        "fixed Mach mappings respect low page ownership");
  constexpr uint64_t crossing = vm::kGuestLo - vm::kPage;
  check(vm::claim_if_free(crossing, 2 * vm::kPage) && !vm::is_free(vm::kGuestLo, vm::kPage) &&
            !vm::is_free(crossing, vm::kPage), "a claim can straddle 4 GiB");
  check(vm::allocate(vm::kPage, 0) >= vm::kGuestLo, "ordinary allocations stay high");
  vm::reset_keeping(nullptr, 0);
  check(vm::guest_lo() == vm::kGuestLo && !vm::mapped_bytes(), "cache-preserving exec restores the floor");
  signal(SIGSEGV, reclaim_fault_handler);
  uint64_t stale = 0;
  check(idroid_guest_load_acq(reinterpret_cast<void*>(low), &stale, 8) != 0,
        "the previous image's low page is inaccessible after exec");
  vm::set_pagezero(0x80000000);
  check(!vm::in_guest(low) && vm::in_guest(0x80000000), "honor a larger declared guard");
  check(vm::claim_if_free(crossing, 2 * vm::kPage), "the cross-boundary claim was released");
  vm::reset();
  check(vm::guest_lo() == vm::kGuestLo && !vm::mapped_bytes(), "full exec restores the default floor");
  vm::set_pagezero(0x10000);
  check(vm::map_anon(&at, vm::kPage, 0, 0, PROT_READ) == 0 && *word == 0,
        "a later low mapping is fresh");
  _exit(failures != 0);
}

static void test_claim_if_free_unit() {
  uint64_t base = vm::allocate(3 * vm::kPage, vm::kAllocHint);
  check(base != 0, "allocate 3-page test range");
  if (!base) return;
  vm::mark(base, 3 * vm::kPage, false);

  check(!vm::claim_if_free(base + 4, vm::kPage), "claim_if_free rejects unaligned address");
  check(!vm::claim_if_free(vm::kGuestLo - vm::kPage, vm::kPage),
        "claim_if_free rejects address below guest range");
  check(!vm::claim_if_free(base, UINT64_MAX), "claim_if_free rejects overflowing length");

  check(vm::claim_if_free(base, 2 * vm::kPage), "claim_if_free claims free 2-page range");
  check(!vm::is_free(base, vm::kPage) && !vm::is_free(base + vm::kPage, vm::kPage),
        "claimed pages are marked used");
  check(vm::is_free(base + 2 * vm::kPage, vm::kPage), "adjacent third page stays free");

  check(!vm::claim_if_free(base, vm::kPage), "claim_if_free rejects already-claimed page");
  check(!vm::claim_if_free(base + vm::kPage, 2 * vm::kPage),
        "claim_if_free rejects partial overlap without modifying free tail");
  check(vm::is_free(base + 2 * vm::kPage, vm::kPage),
        "failed partial-overlap claim leaves free page unmarked");

  vm::mark(base, 2 * vm::kPage, false);
  check(vm::claim_if_free(base, 3 * vm::kPage), "claim_if_free succeeds after release");
  vm::mark(base, 3 * vm::kPage, false);
}

// 1. Deterministic TOCTOU check inside vm::map_anon(VM_FLAGS_FIXED).
static void test_deterministic_fixed_claim_toctou() {
  uint64_t pair = 0;
  int kr = vm::map_anon(&pair, 2 * vm::kPage, 0, 1 /* VM_FLAGS_ANYWHERE */, PROT_READ | PROT_WRITE);
  check(kr == 0 && pair != 0, "allocate 2-page trampoline pair");
  if (kr != 0) return;

  uint64_t page1 = pair + vm::kPage;
  vm::deallocate(page1, vm::kPage);  // rewinds g_alloc_cur back to page1

  g_hook_stolen.store(0, std::memory_order_release);
  g_hook_target.store(page1, std::memory_order_release);
  uint64_t target = page1;
  kr = vm::map_anon(&target, vm::kPage, 0, 0 /* VM_FLAGS_FIXED */, PROT_NONE);
  g_hook_target.store(0, std::memory_order_release);

  check(kr == 0 && target == page1, "fixed map_anon succeeds on deallocated page1");
  check(g_hook_stolen.load(std::memory_order_acquire) == 0,
        "concurrent vm::allocate cannot steal page1 during fixed map_anon");

  vm::deallocate(pair, 2 * vm::kPage);
}

// 2. Concurrent VM_FLAGS_FIXED racers targeting the exact same free page: exactly one must win.
struct FixedRaceCtx {
  uint64_t target = 0;
  std::atomic<int> ready{0};
  std::atomic<int> go{0};
  std::atomic<int> wins{0};
  std::atomic<int> bad_err{0};
};

static void* fixed_race_worker(void* arg) {
  auto* ctx = static_cast<FixedRaceCtx*>(arg);
  ctx->ready.fetch_add(1, std::memory_order_acq_rel);
  while (ctx->go.load(std::memory_order_acquire) == 0) {}
  uint64_t addr = ctx->target;
  int kr = vm::map_anon(&addr, vm::kPage, 0, 0 /* VM_FLAGS_FIXED */, PROT_READ | PROT_WRITE);
  if (kr == 0) {
    ctx->wins.fetch_add(1, std::memory_order_acq_rel);
  } else if (kr != 3 /* KERN_NO_SPACE */) {
    ctx->bad_err.fetch_add(1, std::memory_order_acq_rel);
  }
  return nullptr;
}

static void test_concurrent_fixed_exclusivity() {
  constexpr int kThreads = 4;
  constexpr int kRounds = 400;
  int multi_wins = 0, zero_wins = 0, bad_errs = 0;

  for (int r = 0; r < kRounds; ++r) {
    uint64_t probe = 0;
    if (vm::map_anon(&probe, vm::kPage, 0, 1, PROT_READ | PROT_WRITE) != 0) {
      ++bad_errs;
      break;
    }
    vm::deallocate(probe, vm::kPage);

    FixedRaceCtx ctx;
    ctx.target = probe;
    pthread_t th[kThreads];
    for (int i = 0; i < kThreads; ++i) pthread_create(&th[i], nullptr, fixed_race_worker, &ctx);
    while (ctx.ready.load(std::memory_order_acquire) < kThreads) {}
    ctx.go.store(1, std::memory_order_release);
    for (int i = 0; i < kThreads; ++i) pthread_join(th[i], nullptr);

    int w = ctx.wins.load();
    if (w > 1) ++multi_wins;
    if (w == 0) ++zero_wins;
    bad_errs += ctx.bad_err.load();
    vm::deallocate(probe, vm::kPage);
  }
  check(multi_wins == 0 && zero_wins == 0 && bad_errs == 0,
        "exactly one fixed map_anon racer wins per round");
}

// 3. Multithreaded Mono AOT trampoline pattern stress:
//    vm_allocate(2 pages) -> deallocate(page1) -> fixed map_anon(page1, PROT_NONE)
//    Must never hand out the same page to two threads simultaneously or clobber a peer's RW page0.
struct MonoStressCtx {
  std::mutex mu;
  std::unordered_set<uint64_t> owned_pages;
  std::atomic<int> overlaps{0};
  std::atomic<int> corruptions{0};
};

static bool track_acquire(MonoStressCtx* ctx, uint64_t p) {
  std::lock_guard<std::mutex> g(ctx->mu);
  return ctx->owned_pages.insert(p).second;
}

static void track_release(MonoStressCtx* ctx, uint64_t p) {
  std::lock_guard<std::mutex> g(ctx->mu);
  ctx->owned_pages.erase(p);
}

struct MonoWorkerArg {
  MonoStressCtx* ctx;
  uint64_t tid;
};

static void* mono_stress_worker(void* arg) {
  auto* w = static_cast<MonoWorkerArg*>(arg);
  MonoStressCtx* ctx = w->ctx;
  for (uint64_t i = 0; i < 1500; ++i) {
    uint64_t base = 0;
    if (vm::map_anon(&base, 2 * vm::kPage, 0, 1 /* VM_FLAGS_ANYWHERE */, PROT_READ | PROT_WRITE) != 0)
      continue;
    uint64_t p0 = base, p1 = base + vm::kPage;
    if (!track_acquire(ctx, p0)) ctx->overlaps.fetch_add(1, std::memory_order_relaxed);
    if (!track_acquire(ctx, p1)) ctx->overlaps.fetch_add(1, std::memory_order_relaxed);

    uint64_t cookie = (w->tid << 48) ^ (i + 1) ^ 0x5A5A5A5A5A5A5A5Aull;
    *reinterpret_cast<volatile uint64_t*>(p0) = cookie;

    track_release(ctx, p1);
    vm::deallocate(p1, vm::kPage);

    uint64_t target = p1;
    int kr = vm::map_anon(&target, vm::kPage, 0, 0 /* VM_FLAGS_FIXED */, PROT_NONE);
    if (kr == 0) {
      if (!track_acquire(ctx, p1)) ctx->overlaps.fetch_add(1, std::memory_order_relaxed);
    }

    // Verify our own RW page 0 was never clobbered into PROT_NONE or overwritten by another thread.
    if (*reinterpret_cast<volatile uint64_t*>(p0) != cookie)
      ctx->corruptions.fetch_add(1, std::memory_order_relaxed);

    if (kr == 0) {
      track_release(ctx, p1);
      vm::deallocate(p1, vm::kPage);
    }
    track_release(ctx, p0);
    vm::deallocate(p0, vm::kPage);
  }
  return nullptr;
}

static void test_mono_trampoline_stress() {
  constexpr int kThreads = 4;
  MonoStressCtx ctx;
  MonoWorkerArg args[kThreads];
  pthread_t th[kThreads];
  for (int i = 0; i < kThreads; ++i) {
    args[i] = {&ctx, static_cast<uint64_t>(i + 1)};
    pthread_create(&th[i], nullptr, mono_stress_worker, &args[i]);
  }
  for (int i = 0; i < kThreads; ++i) pthread_join(th[i], nullptr);
  check(ctx.overlaps.load() == 0 && ctx.corruptions.load() == 0,
        "multithreaded Mono allocate/deallocate/fixed-remap stress has zero overlaps");
}

// A host SIGSEGV on an allocated guest page is a protection failure whatever its code
// (Android 4.19's speculative faults say SEGV_MAPERR); a free page, an address outside the
// guest, or a signal sent by kill or sigqueue is not.
static void test_fault_classification() {
  uint64_t base = vm::allocate(2 * vm::kPage, vm::kAllocHint);
  check(base != 0, "allocate 2-page range for fault classification");
  if (!base) return;
  vm::mark(base + vm::kPage, vm::kPage, false);
  check(vm::fault_is_protection(SEGV_ACCERR, base) && vm::fault_is_protection(SEGV_MAPERR, base),
        "an allocated page's fault is a protection failure, ACCERR or MAPERR");
  check(!vm::fault_is_protection(SEGV_ACCERR, base + vm::kPage) &&
            !vm::fault_is_protection(SEGV_MAPERR, base + vm::kPage),
        "a free page's fault is not");
  check(!vm::fault_is_protection(SEGV_ACCERR, 8), "an address outside the guest is not");
  check(!vm::fault_is_protection(SI_USER, base) && !vm::fault_is_protection(SI_TKILL, base) &&
            !vm::fault_is_protection(SI_QUEUE, base),
        "a signal sent by kill or sigqueue is not");
  vm::mark(base, vm::kPage, false);
  check(!vm::fault_is_protection(SEGV_ACCERR, base), "nor a page once released");
}

// A claim above the nesting reservation, even one that is kept across
// exec, must still be visible to the next reset. Exercise both paths twice
// so a stale bound either leaving high bits set or losing counts is caught.
static void test_exec_reservations() {
  constexpr uint64_t lo = vm::kGuestLo + 65 * vm::kPage;
  const uint64_t hi = vm::guest_hi() - vm::kPage;
  const vm::Range keep{hi, hi + vm::kPage};
  for (int i = 0; i < 2; ++i) {
    check(vm::claim_if_free(lo, vm::kPage) && vm::claim_if_free(hi, vm::kPage),
          "the low and high reservations are available");
    vm::reset_keeping(&keep, 1);
    check(vm::is_free(lo, vm::kPage) && !vm::is_free(hi, vm::kPage) && vm::mapped_bytes() == vm::kPage,
          "exec keeps exactly the retained high page");
    vm::reset();
    check(vm::is_free(hi, vm::kPage) && !vm::is_free(vm::kNestingStart, vm::kPage) && !vm::mapped_bytes(),
          "full reset frees the retained page and leaves the commpage reservation");
  }
}

// The shared cache's data: turning it read-only or writable needs no host call while it is as
// the loader mapped it, and anything else done to one range leaves only that one to the host.
static void test_cache_data() {
  constexpr uint64_t lo = vm::kGuestLo + 128 * vm::kPage, k = vm::kPage;
  const vm::Range data[] = {{lo, lo + 4 * k}, {lo + 8 * k, lo + 10 * k}};
  const auto granted = [](uint64_t at, uint64_t len, int prot) { return vm::cache_data_protect(at, len, prot); };
  vm::set_cache_data(data, 2);
  check(granted(lo, 4 * k, PROT_READ) && granted(lo + k, k, PROT_READ | PROT_WRITE) &&
            granted(lo + 8 * k, 2 * k, PROT_READ),
        "cache data grants read-only and writable");
  check(!granted(lo, k, PROT_NONE) && !granted(lo, k, PROT_READ | PROT_EXEC) &&
            !granted(lo, 5 * k, PROT_READ) && !granted(lo + 4 * k, k, PROT_READ) &&
            !granted(lo - k, 2 * k, PROT_READ) && !granted(lo + 9 * k, 2 * k, PROT_READ),
        "but no other protection, and nothing past a range's ends");
  vm::note_cache_data_change(lo + 4 * k, 4 * k);
  check(vm::cache_data_plain(0) && vm::cache_data_plain(1), "a change between two ranges is neither's");
  vm::note_ro_cache_write(lo + 3 * k, 2 * k);
  check(!vm::cache_data_plain(0) && !granted(lo, k, PROT_READ) && granted(lo + 8 * k, k, PROT_READ),
        "a changed range is the host's again, alone");
  vm::reset();
  check(!vm::cache_data_plain(1) && !granted(lo + 8 * k, k, PROT_READ), "and none is left after a reset");
}

static void test_reclaim_fault_safety() {
  struct sigaction sa{}, old_segv{}, old_bus{};
  sa.sa_handler = reclaim_fault_handler;
  sigemptyset(&sa.sa_mask);
  check(sigaction(SIGSEGV, &sa, &old_segv) == 0 && sigaction(SIGBUS, &sa, &old_bus) == 0,
        "reclaim fault test: install SIGSEGV/SIGBUS handlers");

  // 1024 entries: header (128B) + 1016 entries fill page 0 (16384B); entry 1016 starts page 1.
  uint64_t ring = 0, ts = 0;
  constexpr uint32_t kLen = 1024;
  check(vm::reclaim_allocate(kLen, kLen, &ring, &ts) == 0 && ring != 0,
        "reclaim fault test: allocate 2-page ring");
  if (!ring) {
    sigaction(SIGSEGV, &old_segv, nullptr);
    sigaction(SIGBUS, &old_bus, nullptr);
    return;
  }

  struct TestEntry {
    uint64_t address;
    uint32_t size;
    uint8_t behavior;
    uint8_t pad[3];
  };
  auto* base = reinterpret_cast<uint8_t*>(ring);
  auto* head_p = reinterpret_cast<uint64_t*>(base + 88);
  auto* busy_p = reinterpret_cast<uint64_t*>(base + 96);
  auto* tail_p = reinterpret_cast<uint64_t*>(base + 104);
  auto* entries = reinterpret_cast<TestEntry*>(base + 128);

  // 1. Happy path: flush FREE + DEALLOCATE entries.
  uint64_t p_free = 0, p_dealloc = 0;
  check(vm::map_anon(&p_free, vm::kPage, 0, 1, PROT_READ | PROT_WRITE) == 0 &&
            vm::map_anon(&p_dealloc, vm::kPage, 0, 1, PROT_READ | PROT_WRITE) == 0,
        "reclaim fault test: allocate target pages");
  entries[0] = {p_free, static_cast<uint32_t>(vm::kPage), 1 /*FREE*/, {}};
  entries[1] = {p_dealloc, static_cast<uint32_t>(vm::kPage), 2 /*DEALLOCATE*/, {}};
  *head_p = 0;
  *busy_p = 0;
  *tail_p = 2;
  uint64_t reclaimed = 0;
  check(vm::reclaim_flush(8, &reclaimed, &ts) == 0 && reclaimed == 2 * vm::kPage &&
            *head_p == 2 && *busy_p == 2 && entries[0].address == 0 && entries[1].address == 0 &&
            vm::is_free(p_dealloc, vm::kPage),
        "reclaim fault test: normal flush reclaims both entries");
  vm::deallocate(p_free, vm::kPage);

  // 2. Header page PROT_NONE returns KERN_INVALID_ADDRESS without crashing or deadlocking.
  check(mprotect(base, vm::kPage, PROT_NONE) == 0, "reclaim fault test: mprotect page 0 PROT_NONE");
  reclaimed = 99;
  check(vm::reclaim_flush(8, &reclaimed, &ts) == 1 && reclaimed == 0,
        "reclaim fault test: PROT_NONE header returns KERN_INVALID_ADDRESS");
  check(mprotect(base, vm::kPage, PROT_READ | PROT_WRITE) == 0,
        "reclaim fault test: restore page 0 RW after PROT_NONE");

  // 3. Header page PROT_READ with pending work faults on busy store and returns KERN_INVALID_ADDRESS.
  *head_p = 2;
  *busy_p = 2;
  *tail_p = 3;
  check(mprotect(base, vm::kPage, PROT_READ) == 0, "reclaim fault test: mprotect page 0 PROT_READ");
  reclaimed = 99;
  check(vm::reclaim_flush(8, &reclaimed, &ts) == 1 && reclaimed == 0,
        "reclaim fault test: PROT_READ header returns KERN_INVALID_ADDRESS on busy write");
  check(mprotect(base, vm::kPage, PROT_READ | PROT_WRITE) == 0,
        "reclaim fault test: restore page 0 RW after PROT_READ");

  // 4. Mid-batch fault crossing from RW page 0 (entry 1015) into PROT_READ page 1 (entry 1016):
  // entry 1015 is reclaimed, head/busy advance cleanly to 1016, and restoring RW finishes 1016.
  uint64_t p0 = 0, p1 = 0;
  check(vm::map_anon(&p0, vm::kPage, 0, 1, PROT_READ | PROT_WRITE) == 0 &&
            vm::map_anon(&p1, vm::kPage, 0, 1, PROT_READ | PROT_WRITE) == 0,
        "reclaim fault test: allocate cross-page target pages");
  entries[1015] = {p0, static_cast<uint32_t>(vm::kPage), 2 /*DEALLOCATE*/, {}};
  entries[1016] = {p1, static_cast<uint32_t>(vm::kPage), 2 /*DEALLOCATE*/, {}};
  *head_p = 1015;
  *busy_p = 1015;
  *tail_p = 1017;
  check(mprotect(base + vm::kPage, vm::kPage, PROT_READ) == 0,
        "reclaim fault test: mprotect page 1 PROT_READ");
  reclaimed = 0;
  check(vm::reclaim_flush(8, &reclaimed, &ts) == 1 && reclaimed == vm::kPage &&
            *head_p == 1016 && *busy_p == 1016 && vm::is_free(p0, vm::kPage) &&
            !vm::is_free(p1, vm::kPage),
        "reclaim fault test: mid-batch PROT_READ fault preserves progress and rolls back busy");

  // 5. reclaim_resize against PROT_NONE page 1 fails with KERN_INVALID_ADDRESS without shrinking len.
  check(mprotect(base + vm::kPage, vm::kPage, PROT_NONE) == 0,
        "reclaim fault test: mprotect page 1 PROT_NONE");
  reclaimed = 99;
  check(vm::reclaim_resize(512, &reclaimed, &ts) == 1 && reclaimed == 0,
        "reclaim fault test: reclaim_resize on PROT_NONE entry page returns KERN_INVALID_ADDRESS");
  check(mprotect(base + vm::kPage, vm::kPage, PROT_READ | PROT_WRITE) == 0,
        "reclaim fault test: restore page 1 RW");
  reclaimed = 0;
  check(vm::reclaim_flush(8, &reclaimed, &ts) == 0 && reclaimed == vm::kPage &&
            *head_p == 1017 && *busy_p == 1017 && vm::is_free(p1, vm::kPage),
        "reclaim fault test: restored ring finishes remaining entry cleanly");

  vm::reset();
  sigaction(SIGSEGV, &old_segv, nullptr);
  sigaction(SIGBUS, &old_bus, nullptr);
}

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  test_mac_low_mapping(true);
  test_mac_low_mapping(false);
  vm::reserve_all();
  vm::set_pagezero(0x10000);
  check(vm::guest_lo() == vm::kGuestLo, "non-Mac guests keep the default floor");
  test_reclaim_fault_safety();
  test_exec_reservations();
  test_cache_data();
  test_claim_if_free_unit();
  test_fault_classification();
  test_deterministic_fixed_claim_toctou();
  test_concurrent_fixed_exclusivity();
  test_mono_trampoline_stress();
  printf("%s\n", failures ? "FAIL" : "done");
  return failures ? 1 : 0;
}
