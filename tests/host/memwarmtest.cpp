// SPDX-License-Identifier: GPL-3.0-or-later

// Unit tests for kernel/swap_warm.h and gpu/host/mem_warm.hpp.
#include "../../gpu/host/mem_warm.hpp"
#include "../../kernel/swap_warm.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/memfd.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <tuple>
#include <vector>

namespace {

int failures = 0;

void check(bool ok, const char* msg) {
  if (!ok) {
    fprintf(stderr, "FAIL: %s\n", msg);
    ++failures;
  }
}

void silent_say(const char*, ...) {}

const char* kSampleSmaps =
    "7935400000-7975400000 rw-s 00000000 00:01 4377905 /memfd:idroid-surfaces (deleted)\n"
    "Size:            1048576 kB\n"
    "Rss:               47292 kB\n"
    "Swap:              38624 kB\n"
    "78df442000-78e5b1e000 rw-s 00000000 00:13 1820 /dev/kgsl-3d0\n"
    "Size:             105328 kB\n"
    "Rss:               26332 kB\n"
    "Swap:              12000 kB\n"
    "7a1e004000-7a1f504000 rw-p 00000000 00:00 0 [anon:scudo:primary]\n"
    "Size:              21504 kB\n"
    "Rss:                1340 kB\n"
    "Swap:              19348 kB\n"
    "7b6e006000-7b6e9c6000 rw-p 00000000 00:00 0 [anon:scudo:primary]\n"
    "Size:               9984 kB\n"
    "Rss:                 980 kB\n"
    "Swap:               3036 kB\n"
    "7c10eb3000-7c12195000 r-xp 003db000 fe:38 2048632 /data/app/dev.idroid.panel/lib/arm64/libreims_vgpu.so\n"
    "Size:              19336 kB\n"
    "Rss:               15544 kB\n"
    "Swap:                512 kB\n"
    "7f00000000-7f00004000 ---p 00000000 00:00 0 [anon:guard]\n"
    "Size:                 16 kB\n"
    "Rss:                   0 kB\n"
    "Swap:                 16 kB\n"
    "7fff000000-7fff002000 r--p 00000000 00:00 0 [vvar]\n"
    "Size:                  8 kB\n"
    "Rss:                   8 kB\n"
    "Swap:                128 kB\n"
    "7a90000000-7a90010000 rw-p 00000000 00:00 0 [anon:tiny]\n"
    "Size:                 64 kB\n"
    "Rss:                  32 kB\n"
    "Swap:                 32 kB\n";

void test_parse_smaps() {
  const auto vmas = idroid::swap_warm::parse_smaps(kSampleSmaps, 64);
  check(vmas.size() == 3,
        "parse_smaps keeps 3 valid private swapped VMAs (excludes MAP_SHARED memfd, /dev, guard, [vvar], <64kB)");
  if (vmas.size() == 3) {
    check(vmas[0].lo == 0x7a1e004000ULL && vmas[0].swap_kb == 19348 && !vmas[0].shared && !vmas[0].file_backed,
          "largest private VMA (dense scudo primary) sorted first");
    check(vmas[1].lo == 0x7b6e006000ULL && vmas[1].swap_kb == 3036 && !vmas[1].shared,
          "second private VMA (sparse scudo primary) sorted second");
    check(vmas[2].lo == 0x7c10eb3000ULL && vmas[2].swap_kb == 512 && !vmas[2].shared && vmas[2].file_backed,
          "private file-backed shared library VMA included as file_backed");
  }

  const char* extra_smaps =
      "7e00000000-7e00020000 rw-p 00000000 00:01 100 /memfd:private-sparse (deleted)\n"
      "Size:              128 kB\n"
      "Rss:                64 kB\n"
      "Swap:               64 kB\n"
      "7f00010000-7f00011000 r-xp 00000000 00:00 0 [uprobes]\n"
      "Size:                4 kB\n"
      "Rss:                 4 kB\n"
      "Swap:               64 kB\n";
  const auto extra = idroid::swap_warm::parse_smaps(extra_smaps, 64);
  check(extra.size() == 1, "parse_smaps excludes exact [uprobes] and keeps private /memfd: for pagemap");
  if (extra.size() == 1) {
    check(extra[0].memfd && !extra[0].shared && !extra[0].file_backed,
          "private /memfd: VMA is tagged memfd=true");
    idroid::swap_warm::Config cfg{};
    check(!idroid::swap_warm::fallback_eligible(extra[0], cfg),
          "private /memfd: VMA is rejected by fallback_eligible");
  }
}

void test_collect_swap_runs() {
  using namespace idroid::swap_warm;
  const uint64_t entries[] = {
      0,                // hole
      kPmPresent,       // resident
      kPmSwap,          // swapped page 2
      kPmSwap,          // swapped page 3
      kPmSwap,          // swapped page 4 (split at 8 KiB chunk)
      kPmSwap | kPmPresent,  // present (must not be treated as swapped)
      0,                // hole
      kPmSwap,          // swapped page 7
  };
  std::vector<std::pair<uint64_t, uint64_t>> runs;
  collect_swap_runs(0x10000, entries, 8, 4096, 8192, &runs);
  check(runs.size() == 3, "collect_swap_runs produces 3 coalesced/split runs");
  if (runs.size() == 3) {
    check(runs[0].first == 0x12000 && runs[0].second == 0x14000, "first run spans pages 2-3 (8 KiB cap)");
    check(runs[1].first == 0x14000 && runs[1].second == 0x15000, "second run is page 4 after chunk split");
    check(runs[2].first == 0x17000 && runs[2].second == 0x18000, "third run is page 7");
  }
}

struct MockWarmCtx {
  std::string smaps;
  bool allow_pagemap = true;
  bool einval_populate = false;
  int advise_calls = 0;
  bool fail_read_fallback = false;
  std::vector<std::tuple<uint64_t, uint64_t, int>> advised;
  std::vector<std::pair<uint64_t, uint64_t>> read_populated;
};

void test_pagemap_and_fallback() {
  using namespace idroid::swap_warm;
  // 1. Pagemap path:
  //    - Large MAP_PRIVATE file-backed mapping (16 MiB) with only 2 swapped private CoW pages:
  //      must inspect pagemap and populate ONLY those 8 KiB via MADV_POPULATE_READ (not
  //      MADV_WILLNEED over all 16 MiB, which wouldn't swap in CoW pages and would burn budget).
  //    - MAP_SHARED memfd reporting Swap with cleared/missing PTEs (all zeros in pagemap):
  //      must be excluded so sparse holes are never zero-filled.
  //    - Private anonymous mapping with 2 swapped pages: populates ONLY those 8 KiB.
  MockWarmCtx ctx;
  ctx.smaps =
      "100000-108000 rw-s 00000000 00:01 1 /memfd:idroid-surfaces (deleted)\n"
      "Size: 32 kB\nRss: 4 kB\nSwap: 16 kB\n"
      "200000-1200000 rw-p 00000000 fe:01 2 /System/Library/Caches/dyld_shared_cache_arm64e\n"
      "Size: 16384 kB\nRss: 4096 kB\nSwap: 8 kB\n"
      "2000000-2008000 rw-p 00000000 00:00 0 [anon:scudo:primary]\n"
      "Size: 32 kB\nRss: 4 kB\nSwap: 8 kB\n";

  static MockWarmCtx* active = nullptr;
  active = &ctx;

  Seams seams{};
  seams.ctx = &ctx;
  seams.read_smaps = []() -> std::string { return active->smaps; };
  seams.read_pagemap = [](uint64_t va, uint64_t* out, size_t count, size_t page_size, void* raw) -> ssize_t {
    auto* c = static_cast<MockWarmCtx*>(raw);
    if (!c->allow_pagemap) {
      errno = EACCES;
      return -1;
    }
    for (size_t i = 0; i < count; ++i) {
      const uint64_t p = va + i * page_size;
      // Shared memfd (0x100000..0x108000) has cleared PTEs (0) even though smaps reports Swap.
      // Large private file mapping has only two swapped CoW pages at 0x204000..0x206000.
      // Private anon mapping has two swapped pages at 0x2002000..0x2004000.
      if (p == 0x204000 || p == 0x205000 || p == 0x2002000 || p == 0x2003000) out[i] = kPmSwap;
      else if (p == 0x200000 || p == 0x2000000) out[i] = kPmPresent;
      else out[i] = 0;
    }
    return static_cast<ssize_t>(count);
  };
  seams.advise = [](uint64_t lo, uint64_t len, int advice, void* raw) -> int {
    auto* c = static_cast<MockWarmCtx*>(raw);
    ++c->advise_calls;
    if (advice == kMadvPopulateRead && c->einval_populate) {
      errno = EINVAL;
      return -1;
    }
    c->advised.emplace_back(lo, len, advice);
    return 0;
  };
  seams.yield_fn = [](void*) {};

  Config cfg{};
  cfg.min_vma_swap_kb = 4;
  cfg.max_warm_bytes = 64ULL << 10;  // far smaller than the 16 MiB private file mapping
  std::atomic<bool> cancel{false};
  const Stats st = warm_swapped_pages(cfg, &cancel, seams);
  check(st.used_pagemap && !st.cancelled && !st.unsupported, "pagemap path succeeds cleanly");
  check(st.bytes_advised == 16384 && ctx.advised.size() == 2,
        "pagemap warms exact swapped runs in both large private file and private anon, skipping shared memfd");
  if (ctx.advised.size() == 2) {
    check(ctx.advised[0] == std::make_tuple(0x204000ULL, 8192ULL, kMadvPopulateRead),
          "large MAP_PRIVATE file populates ONLY exact CoW swapped pages [0x204000, +8KiB) via MADV_POPULATE_READ");
    check(ctx.advised[1] == std::make_tuple(0x2002000ULL, 8192ULL, kMadvPopulateRead),
          "private anon populates ONLY exact swapped pages [0x2002000, +8KiB), skipping holes");
  }

  // 2. Fallback path (pagemap EACCES): skips shared memfd, low-density anon, and private file,
  //    warming only bounded dense private anonymous VMA.
  ctx.advised.clear();
  ctx.allow_pagemap = false;
  ctx.smaps = kSampleSmaps;
  cfg.min_vma_swap_kb = 64;
  cfg.max_warm_bytes = 256ULL << 20;
  cfg.max_chunk_bytes = 64ULL << 20;
  const Stats fb = warm_swapped_pages(cfg, &cancel, seams);
  check(!fb.used_pagemap, "fallback detects unreadable pagemap");
  check(ctx.advised.size() == 1,
        "fallback skips shared memfd, 40%-dense anon, and file VMA, warming only dense private anon");
  if (ctx.advised.size() == 1) {
    check(std::get<0>(ctx.advised[0]) == 0x7a1e004000ULL &&
              std::get<2>(ctx.advised[0]) == kMadvPopulateRead,
          "fallback warms dense scudo primary with MADV_POPULATE_READ");
  }

  // 3. EINVAL on older Linux (< 5.14) without a read fallback stops cleanly.
  ctx.advised.clear();
  ctx.einval_populate = true;
  const Stats old = warm_swapped_pages(cfg, &cancel, seams);
  check(old.unsupported && ctx.advised.empty(), "EINVAL on MADV_POPULATE_READ aborts cleanly");

  // 3b. EINVAL on Linux < 5.14 latches onto the safe read-only fallback after the first probe.
  {
    ctx.advised.clear();
    ctx.read_populated.clear();
    ctx.advise_calls = 0;
    ctx.allow_pagemap = true;
    ctx.smaps =
        "200000-1200000 rw-p 00000000 fe:01 2 /System/Library/Caches/dyld_shared_cache_arm64e\n"
        "Size: 16384 kB\nRss: 4096 kB\nSwap: 8 kB\n"
        "2000000-2008000 rw-p 00000000 00:00 0 [anon:scudo:primary]\n"
        "Size: 32 kB\nRss: 4 kB\nSwap: 8 kB\n";
    Seams fb_seams = seams;
    fb_seams.populate_read = [](uint64_t lo, uint64_t len, size_t, void* raw) -> int64_t {
      auto* c = static_cast<MockWarmCtx*>(raw);
      if (c->fail_read_fallback) {
        errno = EPERM;
        return -1;
      }
      c->read_populated.emplace_back(lo, len);
      return static_cast<int64_t>(len);
    };
    Config fb_cfg{};
    fb_cfg.min_vma_swap_kb = 4;
    fb_cfg.max_warm_bytes = 64ULL << 10;
    const Stats st_fb = warm_swapped_pages(fb_cfg, &cancel, fb_seams);
    check(!st_fb.unsupported && !st_fb.cancelled && st_fb.bytes_advised == 16384 &&
              st_fb.ranges_advised == 2 && ctx.advise_calls == 1 && ctx.read_populated.size() == 2,
          "EINVAL switches to populate_read fallback on first probe and latches for later ranges");

    // If the fallback itself is disallowed (e.g. seccomp), report unsupported cleanly.
    ctx.read_populated.clear();
    ctx.fail_read_fallback = true;
    const Stats st_denied = warm_swapped_pages(fb_cfg, &cancel, fb_seams);
    check(st_denied.unsupported && st_denied.bytes_advised == 0,
          "denied populate_read fallback reports unsupported cleanly");
    ctx.fail_read_fallback = false;
  }

  // 3c. Live kernel test of sys_populate_read_impl: reads valid mapped pages and skips an unmapped
  //     guard page without raising SIGSEGV.
  {
    const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE) > 0 ? sysconf(_SC_PAGESIZE) : 4096);
    void* region = mmap(nullptr, 4 * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (region != MAP_FAILED) {
      auto* bytes = static_cast<volatile uint8_t*>(region);
      bytes[0] = 0x11;
      bytes[2 * ps] = 0x22;
      bytes[3 * ps] = 0x33;
      // Leave page 1 unmapped (hole) between page 0 and pages 2..3.
      munmap(static_cast<uint8_t*>(region) + ps, ps);
      SysPopulateState st{};
      const int64_t got = sys_populate_read_impl(reinterpret_cast<uint64_t>(region), 4 * ps, ps,
                                                 &st, -1, 0);
      check(got == static_cast<int64_t>(3 * ps),
            "sys_populate_read_impl populates readable pages around an unmapped hole without SIGSEGV");
      // Also exercise the /proc/self/mem secondary fallback directly.
      SysPopulateState proc_st{};
      proc_st.vm_readv_blocked = true;
      const int64_t got_proc = sys_populate_read_impl(reinterpret_cast<uint64_t>(region), 4 * ps,
                                                      ps, &proc_st, -1, 0);
      check(got_proc == static_cast<int64_t>(3 * ps),
            "sys_populate_read_impl /proc/self/mem fallback skips unmapped hole without SIGSEGV");
      munmap(region, ps);
      munmap(static_cast<uint8_t*>(region) + 2 * ps, 2 * ps);
    }
  }

  // 4. Cancel stops immediately.
  ctx.advised.clear();
  ctx.einval_populate = false;
  cancel.store(true);
  const Stats cancelled = warm_swapped_pages(cfg, &cancel, seams);
  check(cancelled.cancelled && ctx.advised.empty(), "cancelled flag prevents any advise calls");
}

void test_warm_memfd_ranges() {
  using namespace idroid::swap_warm;
  static constexpr size_t kPages = 16;
  static constexpr uint64_t kBase = 0x50000000ULL;
  struct MockMemfd {
    // 16 pages (64 KiB) virtual memfd:
    // page 0: hole
    // page 1: resident (allocated, mincore=1)
    // page 2, 3: swapped (allocated, mincore=0)
    // page 4, 5: punched hole
    // page 6: swapped (allocated, mincore=0)
    // page 7..15: hole (outside or unallocated)
    bool allocated[kPages] = {
        false, true, true, true, false, false, true, false,
        false, false, false, false, false, false, false, false,
    };
    uint8_t resident[kPages] = {
        0, 1, 0, 0, 0, 0, 0, 0,
        0, 0, 0, 0, 0, 0, 0, 0,
    };
    bool fail_mincore = false;
    bool einval_populate = false;
    std::vector<std::tuple<uint64_t, uint64_t, int>> advised;
  } m;

  MemfdSeams seams{};
  seams.ctx = &m;
  seams.seek_data = [](int, uint64_t off, void* raw) -> int64_t {
    auto* c = static_cast<MockMemfd*>(raw);
    for (size_t p = static_cast<size_t>(off / 4096); p < kPages; ++p) {
      if (c->allocated[p]) return static_cast<int64_t>(p * 4096);
    }
    errno = ENXIO;
    return -1;
  };
  seams.seek_hole = [](int, uint64_t off, void* raw) -> int64_t {
    auto* c = static_cast<MockMemfd*>(raw);
    for (size_t p = static_cast<size_t>(off / 4096); p < kPages; ++p) {
      if (!c->allocated[p]) return static_cast<int64_t>(p * 4096);
    }
    return static_cast<int64_t>(kPages * 4096);
  };
  seams.mincore_fn = [](uint64_t addr, uint64_t len, uint8_t* vec, void* raw) -> int {
    auto* c = static_cast<MockMemfd*>(raw);
    if (c->fail_mincore) {
      errno = ENOMEM;
      return -1;
    }
    const size_t start = static_cast<size_t>((addr - kBase) / 4096);
    const size_t n = static_cast<size_t>(len / 4096);
    for (size_t i = 0; i < n; ++i) vec[i] = c->resident[start + i];
    return 0;
  };
  seams.advise = [](uint64_t lo, uint64_t len, int advice, void* raw) -> int {
    auto* c = static_cast<MockMemfd*>(raw);
    if (advice == kMadvPopulateRead && c->einval_populate) {
      errno = EINVAL;
      return -1;
    }
    c->advised.emplace_back(lo, len, advice);
    return 0;
  };
  seams.yield_fn = [](void*) {};

  Config cfg{};
  cfg.page_size = 4096;
  cfg.max_warm_bytes = 64ULL << 10;
  cfg.max_chunk_bytes = 64ULL << 10;
  std::atomic<bool> cancel{false};

  // Live surface spans pages 0..8 (32 KiB): must populate ONLY swapped pages 2..4 and 6..7,
  // skipping page 0 (hole), page 1 (resident), pages 4..6 (punched hole), and page 7 (hole).
  std::vector<MemfdRange> ranges = {{0, 8 * 4096}};
  const Stats st = warm_memfd_ranges(99, kBase, kPages * 4096, ranges, cfg, &cancel, seams);
  check(!st.cancelled && !st.unsupported && st.bytes_advised == 3 * 4096 && m.advised.size() == 2,
        "warm_memfd_ranges populates ONLY allocated non-resident pages, skipping resident and sparse/punched holes");
  if (m.advised.size() == 2) {
    check(m.advised[0] == std::make_tuple(kBase + 2 * 4096, 2 * 4096ULL, kMadvPopulateRead),
          "first memfd swap run covers pages 2-3");
    check(m.advised[1] == std::make_tuple(kBase + 6 * 4096, 1 * 4096ULL, kMadvPopulateRead),
          "second memfd swap run covers page 6 after punched hole");
  }

  // Respects max_warm_bytes cap.
  m.advised.clear();
  cfg.max_warm_bytes = 4096;
  const Stats capped = warm_memfd_ranges(99, kBase, kPages * 4096, ranges, cfg, &cancel, seams);
  check(capped.bytes_advised == 4096, "warm_memfd_ranges enforces max_warm_bytes cap");

  // mincore failure never falls back to blind populate.
  m.advised.clear();
  cfg.max_warm_bytes = 64ULL << 10;
  m.fail_mincore = true;
  const Stats mc_fail = warm_memfd_ranges(99, kBase, kPages * 4096, ranges, cfg, &cancel, seams);
  check(mc_fail.bytes_advised == 0 && m.advised.empty(), "warm_memfd_ranges skips populate when mincore fails");

  // EINVAL on MADV_POPULATE_READ latches onto populate_read fallback for memfd ranges too.
  {
    m.advised.clear();
    m.fail_mincore = false;
    m.einval_populate = true;
    struct MemfdFallbackCtx {
      MockMemfd* m;
      int advise_calls = 0;
      std::vector<std::pair<uint64_t, uint64_t>> populated;
    } fctx{&m};
    MemfdSeams fb = seams;
    fb.ctx = &fctx;
    fb.seek_data = [](int, uint64_t off, void* raw) -> int64_t {
      auto* c = static_cast<MemfdFallbackCtx*>(raw)->m;
      for (size_t p = static_cast<size_t>(off / 4096); p < kPages; ++p)
        if (c->allocated[p]) return static_cast<int64_t>(p * 4096);
      errno = ENXIO;
      return -1;
    };
    fb.seek_hole = [](int, uint64_t off, void* raw) -> int64_t {
      auto* c = static_cast<MemfdFallbackCtx*>(raw)->m;
      for (size_t p = static_cast<size_t>(off / 4096); p < kPages; ++p)
        if (!c->allocated[p]) return static_cast<int64_t>(p * 4096);
      return static_cast<int64_t>(kPages * 4096);
    };
    fb.mincore_fn = [](uint64_t addr, uint64_t len, uint8_t* vec, void* raw) -> int {
      auto* c = static_cast<MemfdFallbackCtx*>(raw)->m;
      const size_t start = static_cast<size_t>((addr - kBase) / 4096);
      const size_t n = static_cast<size_t>(len / 4096);
      for (size_t i = 0; i < n; ++i) vec[i] = c->resident[start + i];
      return 0;
    };
    fb.advise = [](uint64_t, uint64_t, int, void* raw) -> int {
      ++static_cast<MemfdFallbackCtx*>(raw)->advise_calls;
      errno = EINVAL;
      return -1;
    };
    fb.populate_read = [](int, uint64_t, uint64_t lo, uint64_t len, size_t, void* raw) -> int64_t {
      static_cast<MemfdFallbackCtx*>(raw)->populated.emplace_back(lo, len);
      return static_cast<int64_t>(len);
    };
    const Stats fb_st = warm_memfd_ranges(99, kBase, kPages * 4096, ranges, cfg, &cancel, fb);
    check(!fb_st.unsupported && fb_st.bytes_advised == 3 * 4096 && fctx.advise_calls == 1 &&
              fctx.populated.size() == 2,
          "warm_memfd_ranges latches onto populate_read fallback after EINVAL");
    m.einval_populate = false;
  }

  // Lifetime pin around each surface range:
  // 1. A surface retired before pin_range is skipped cleanly (its holes are never re-populated).
  // 2. While a live surface is pinned during SEEK_DATA/mincore/populate, concurrent retirement
  //    must wait until unpin_range runs (verified even when cancelled mid-range).
  {
    m.advised.clear();
    m.fail_mincore = false;
    struct PinState {
      MockMemfd* memfd;
      const MemfdSeams* base;
      std::mutex mu;
      std::condition_variable cv;
      bool releasing_id1 = false;
      int pins_id1 = 0;
      bool retired_id1 = false;
      bool retired_id2 = true;  // already retired before pin
      int unpin_calls = 0;
    } ps{&m, &seams};

    MemfdSeams pin_seams = seams;
    pin_seams.ctx = &ps;
    pin_seams.seek_data = [](int fd, uint64_t off, void* raw) {
      auto* p = static_cast<PinState*>(raw);
      return p->base->seek_data(fd, off, p->memfd);
    };
    pin_seams.seek_hole = [](int fd, uint64_t off, void* raw) {
      auto* p = static_cast<PinState*>(raw);
      return p->base->seek_hole(fd, off, p->memfd);
    };
    pin_seams.mincore_fn = [](uint64_t addr, uint64_t len, uint8_t* vec, void* raw) {
      auto* p = static_cast<PinState*>(raw);
      // Confirm retirement did NOT complete while pinned between SEEK_HOLE and mincore.
      std::lock_guard<std::mutex> hold(p->mu);
      if (p->retired_id1) return -1;
      return p->base->mincore_fn(addr, len, vec, p->memfd);
    };
    pin_seams.advise = [](uint64_t lo, uint64_t len, int advice, void* raw) {
      auto* p = static_cast<PinState*>(raw);
      std::lock_guard<std::mutex> hold(p->mu);
      if (p->retired_id1) {
        errno = EINVAL;
        return -1;
      }
      return p->base->advise(lo, len, advice, p->memfd);
    };
    pin_seams.pin_range = [](const MemfdRange& r, void* raw) -> bool {
      auto* p = static_cast<PinState*>(raw);
      std::lock_guard<std::mutex> hold(p->mu);
      if (r.id == 2 && p->retired_id2) return false;
      if (r.id == 1 && !p->releasing_id1 && !p->retired_id1 && r.serial == 42) {
        ++p->pins_id1;
        p->cv.notify_all();
        return true;
      }
      return false;
    };
    pin_seams.unpin_range = [](const MemfdRange& r, void* raw) {
      auto* p = static_cast<PinState*>(raw);
      std::lock_guard<std::mutex> hold(p->mu);
      ++p->unpin_calls;
      if (r.id == 1 && p->pins_id1 > 0) {
        --p->pins_id1;
        p->cv.notify_all();
      }
    };

    // Simulate a retiring thread trying to retire id=1 as soon as it is pinned.
    std::thread retiree([&] {
      std::unique_lock<std::mutex> hold(ps.mu);
      ps.cv.wait_for(hold, std::chrono::seconds(2), [&] { return ps.pins_id1 > 0; });
      ps.releasing_id1 = true;
      ps.cv.wait_for(hold, std::chrono::seconds(2), [&] { return ps.pins_id1 == 0; });
      ps.retired_id1 = true;
    });

    std::vector<MemfdRange> pin_ranges = {
        {0, 8 * 4096, 2, 10},  // already retired: pin_range returns false
        {0, 8 * 4096, 1, 42},  // live: pinned during scan, retirement deferred until unpin
    };
    const Stats pst = warm_memfd_ranges(99, kBase, kPages * 4096, pin_ranges, cfg, &cancel, pin_seams);
    retiree.join();
    check(!pst.cancelled && !pst.unsupported && pst.vmas_scanned == 1 &&
              pst.bytes_advised == 3 * 4096 && ps.unpin_calls == 1 && ps.retired_id1 && ps.pins_id1 == 0,
          "lifetime pin skips retired surfaces and defers concurrent retirement until unpin");
  }

  // Real kernel memfd smoke test: confirm sparse holes remain unallocated (st_blocks unchanged).
#ifdef SYS_memfd_create
  const int mfd = static_cast<int>(syscall(SYS_memfd_create, "memwarmtest-surfaces", MFD_CLOEXEC));
  if (mfd >= 0) {
    const size_t ps = static_cast<size_t>(sysconf(_SC_PAGESIZE) > 0 ? sysconf(_SC_PAGESIZE) : 4096);
    const uint64_t total = static_cast<uint64_t>(ps) * 64;
    if (ftruncate(mfd, static_cast<off_t>(total)) == 0) {
      void* map = mmap(nullptr, static_cast<size_t>(total), PROT_READ | PROT_WRITE,
                       MAP_SHARED | MAP_NORESERVE, mfd, 0);
      if (map != MAP_FAILED) {
        // Touch only pages 4 and 5, leaving pages 0..3 and 6..63 as sparse holes.
        static_cast<volatile uint8_t*>(map)[4 * ps] = 0x5a;
        static_cast<volatile uint8_t*>(map)[5 * ps] = 0xa5;
        struct stat st_before {};
        struct stat st_after {};
        check(fstat(mfd, &st_before) == 0, "fstat memfd before warm");
        const std::vector<MemfdRange> live_ranges = {{0, total}};
        const Stats live_st = warm_memfd_ranges(mfd, reinterpret_cast<uint64_t>(map), total, live_ranges);
        check(fstat(mfd, &st_after) == 0, "fstat memfd after warm");
        check(!live_st.cancelled && !live_st.unsupported && st_after.st_blocks == st_before.st_blocks,
              "real kernel warm_memfd_ranges never materializes sparse memfd holes");
        munmap(map, static_cast<size_t>(total));
      }
    }
    close(mfd);
  }
#endif
}

void write_bytes(const std::string& path, size_t n) {
  int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  check(fd >= 0, ("create " + path).c_str());
  if (fd >= 0) {
    std::string buf(n, 'x');
    check(write(fd, buf.data(), buf.size()) == static_cast<ssize_t>(n), "write test cache file");
    close(fd);
  }
}

void test_cache_warm_and_visibility() {
  char tmpl[] = "/data/local/tmp/memwarmtest-XXXXXX";
  const char* tmpdir = getenv("TMPDIR");
  std::string base = (tmpdir && *tmpdir ? std::string(tmpdir) : std::string("/tmp")) + "/memwarmtest-XXXXXX";
  std::vector<char> pathbuf(base.begin(), base.end());
  pathbuf.push_back('\0');
  char* dir = mkdtemp(pathbuf.data());
  if (!dir) dir = mkdtemp(tmpl);
  check(dir != nullptr, "mkdtemp succeeds");
  if (!dir) return;

  const std::string root(dir);
  const std::string answers = root + "/reims-vgpu-pipeline-answers";
  const std::string rt = root + "/reims-vgpu-rt";
  const std::string g1 = rt + "/g1";
  const std::string g10 = rt + "/g10";
  const std::string gbad = rt + "/gfoo";
  mkdir(answers.c_str(), 0700);
  mkdir(rt.c_str(), 0700);
  mkdir(g1.c_str(), 0700);
  mkdir((g1 + "/renders").c_str(), 0700);
  mkdir(g10.c_str(), 0700);
  mkdir((g10 + "/renders").c_str(), 0700);
  mkdir((g10 + "/translations").c_str(), 0700);
  mkdir(gbad.c_str(), 0700);

  check(MemWarm::youngest_generation(rt) == "g10", "youngest_generation picks numeric g10 over g1 and ignores gfoo");

  write_bytes(answers + "/ans1", 1024);           // left by older builds, no longer read
  write_bytes(rt + "/pipelines-abcd", 4096);
  write_bytes(rt + "/pipelines-abcd.tmp", 4096);  // skipped
  write_bytes(rt + "/state", 40);                 // skipped (not pipelines-*)
  write_bytes(g1 + "/renders/old", 512);          // skipped (old gen)
  write_bytes(g10 + "/renders/r1", 256);
  write_bytes(g10 + "/translations/t1", 2048);
  (void)symlink((g10 + "/renders/r1").c_str(), (g10 + "/renders/link").c_str());  // skipped (O_NOFOLLOW)

  MemWarm::Policy policy{};
  std::atomic<bool> cancel{false};
  const auto st = MemWarm::warm_cache_dir(root, policy, &cancel);
  check(!st.cancelled && st.files == 3 && st.bytes == 4096 + 256 + 2048,
        "warm_cache_dir warms pipelines-* and young renders/translations, skipping obsolete answers, .tmp and symlinks");

  // Respect byte cap.
  policy.max_cache_bytes = 2000;
  const auto capped = MemWarm::warm_cache_dir(root, policy, &cancel);
  check(capped.bytes == 2000, "warm_cache_dir enforces max_cache_bytes cap");

  // Running worker test: start() the real worker thread and verify start pass, mid-flight hide
  // cancellation, retry permitted after cancel (cooldown not stamped), and cooldown enforced after
  // a completed resume pass.
  struct WorkerHarness {
    std::mutex mu;
    std::condition_variable cv;
    MemWarm::Clock::time_point now = MemWarm::Clock::now();
    bool block_swap_until_cancel = false;
    bool pause_swap = false;
    bool in_swap = false;
    int swap_calls = 0;
    int surface_calls = 0;
    int cache_calls = 0;
    int done_count = 0;
    MemWarm::Reason last_reason = MemWarm::Reason::kStart;
    bool last_cancelled = false;

    bool wait_in_swap() {
      std::unique_lock<std::mutex> hold(mu);
      return cv.wait_for(hold, std::chrono::seconds(2), [&] { return in_swap; });
    }
    bool wait_done(int target) {
      std::unique_lock<std::mutex> hold(mu);
      return cv.wait_for(hold, std::chrono::seconds(2), [&] { return done_count >= target; });
    }
  } harness;

  MemWarm::Hooks hooks{};
  hooks.ctx = &harness;
  hooks.now_fn = [](void* raw) {
    auto* h = static_cast<WorkerHarness*>(raw);
    std::lock_guard<std::mutex> hold(h->mu);
    return h->now;
  };
  hooks.warm_swap = [](const std::atomic<bool>* c, void* raw) {
    auto* h = static_cast<WorkerHarness*>(raw);
    idroid::swap_warm::Stats s{};
    bool should_block = false;
    {
      std::unique_lock<std::mutex> hold(h->mu);
      ++h->swap_calls;
      should_block = h->block_swap_until_cancel;
      h->in_swap = true;
      h->cv.notify_all();
      h->cv.wait_for(hold, std::chrono::seconds(2), [&] { return !h->pause_swap; });
    }
    if (should_block) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
      while (!c->load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < deadline) {
        usleep(1000);
      }
      s.cancelled = c->load(std::memory_order_relaxed);
    } else {
      s.bytes_advised = 4096;
    }
    {
      std::lock_guard<std::mutex> hold(h->mu);
      h->in_swap = false;
    }
    return s;
  };
  hooks.warm_surfaces = [](const std::atomic<bool>* c, void* raw) {
    auto* h = static_cast<WorkerHarness*>(raw);
    idroid::swap_warm::Stats s{};
    {
      std::lock_guard<std::mutex> hold(h->mu);
      ++h->surface_calls;
    }
    if (c && c->load(std::memory_order_relaxed)) {
      s.cancelled = true;
    } else {
      s.bytes_advised = 8192;
    }
    return s;
  };
  hooks.warm_cache = [](const std::string& d, const MemWarm::Policy& p,
                        const std::atomic<bool>* c, void* raw) {
    auto* h = static_cast<WorkerHarness*>(raw);
    {
      std::lock_guard<std::mutex> hold(h->mu);
      ++h->cache_calls;
    }
    return MemWarm::warm_cache_dir(d, p, c);
  };
  hooks.on_pass_done = [](MemWarm::Reason r, bool cancelled, void* raw) {
    auto* h = static_cast<WorkerHarness*>(raw);
    {
      std::lock_guard<std::mutex> hold(h->mu);
      h->last_reason = r;
      h->last_cancelled = cancelled;
      ++h->done_count;
    }
    h->cv.notify_all();
  };

  {
    MemWarm warm(silent_say, MemWarm::Policy{}, hooks);
    warm.start(root);

    // 1. Cold-start trigger runs cache warming on worker thread (no swap warm).
    warm.trigger_start();
    check(harness.wait_done(1), "worker completed start warm pass");
    check(harness.last_reason == MemWarm::Reason::kStart && !harness.last_cancelled &&
              harness.swap_calls == 0 && harness.surface_calls == 0 && harness.cache_calls == 1,
          "start pass warms cache only and completes cleanly");

    // 2. Short hide (< 3 s) ignored.
    const auto t0 = harness.now;
    check(!warm.on_visibility(true, t0), "initial showing without prior hide does not trigger resume");
    check(!warm.on_visibility(false, t0 + std::chrono::seconds(1)), "hiding never triggers warm");
    check(!warm.on_visibility(true, t0 + std::chrono::seconds(2)), "1 s hide below 3 s threshold ignored");

    // 3. Resume pass cancelled mid-flight by hide: must cancel cleanly and NOT stamp cooldown.
    {
      std::lock_guard<std::mutex> hold(harness.mu);
      harness.block_swap_until_cancel = true;
      harness.now = t0 + std::chrono::seconds(9);
    }
    check(!warm.on_visibility(false, t0 + std::chrono::seconds(5)), "hide before cancelled resume");
    check(warm.on_visibility(true, t0 + std::chrono::seconds(9)), "4 s hide schedules resume on worker");
    check(harness.wait_in_swap(), "worker entered swap warm on resume");
    check(!warm.on_visibility(false, t0 + std::chrono::seconds(10)), "hide during resume cancels in-flight pass");
    check(harness.wait_done(2), "in-flight resume pass exited promptly on cancel");
    check(harness.last_reason == MemWarm::Reason::kResume && harness.last_cancelled &&
              harness.swap_calls == 1 && harness.surface_calls == 0 && harness.cache_calls == 1,
          "cancelled resume pass skipped surface and cache warm and reported cancelled");

    // 4. Retry immediately after next >= 3 s hide (still inside 10 s window from t0+9s):
    //    must succeed because cancelled pass did not stamp cooldown.
    {
      std::lock_guard<std::mutex> hold(harness.mu);
      harness.block_swap_until_cancel = false;
      harness.now = t0 + std::chrono::seconds(14);
    }
    check(warm.on_visibility(true, t0 + std::chrono::seconds(14)),
          "cancelled pass did not consume cooldown; retry triggers resume");
    check(harness.wait_done(3), "retry resume pass completed cleanly");
    check(harness.last_reason == MemWarm::Reason::kResume && !harness.last_cancelled &&
              harness.swap_calls == 2 && harness.surface_calls == 1 && harness.cache_calls == 2,
          "completed resume pass ran swap, live-surface, and cache warming");

    // 5. Completed pass stamped cooldown at t0 + 14 s: another >= 3 s hide/show at t0 + 20 s
    //    must be suppressed, while t0 + 25 s (after 10 s cooldown) must trigger again.
    check(!warm.on_visibility(false, t0 + std::chrono::seconds(16)), "hide inside cooldown");
    check(!warm.on_visibility(true, t0 + std::chrono::seconds(20)),
          "resume inside 10 s cooldown after completed pass suppressed");
    check(!warm.on_visibility(false, t0 + std::chrono::seconds(21)), "hide before cooldown expiry");
    {
      std::lock_guard<std::mutex> hold(harness.mu);
      harness.now = t0 + std::chrono::seconds(25);
    }
    check(warm.on_visibility(true, t0 + std::chrono::seconds(25)),
          "resume after 10 s cooldown triggers worker again");
    check(harness.wait_done(4), "post-cooldown resume pass completed");
    check(harness.swap_calls == 3 && harness.surface_calls == 2 && harness.cache_calls == 3,
          "post-cooldown resume ran full swap + surface + cache pass");

    // Hide and show again while the first pass is still inside a swap operation.
    {
      std::lock_guard<std::mutex> hold(harness.mu);
      harness.pause_swap = true;
      harness.now = t0 + std::chrono::seconds(40);
    }
    warm.on_visibility(false, t0 + std::chrono::seconds(36));
    check(warm.on_visibility(true, t0 + std::chrono::seconds(40)), "schedule slow resume");
    check(harness.wait_in_swap(), "slow resume entered swap");
    warm.on_visibility(false, t0 + std::chrono::seconds(41));
    check(warm.on_visibility(true, t0 + std::chrono::seconds(45)), "queue replacement resume");
    {
      std::lock_guard<std::mutex> hold(harness.mu);
      harness.now = t0 + std::chrono::seconds(45);
      harness.pause_swap = false;
    }
    harness.cv.notify_all();
    check(harness.wait_done(6), "both passes finished");
    warm.stop();
    check(harness.swap_calls == 5 && harness.surface_calls == 3 && harness.cache_calls == 4 &&
              !harness.last_cancelled,
          "only the replacement pass warms surfaces and cache");
  }

  // Live self smoke test against real /proc/self/smaps & /proc/self/pagemap.
  const auto live = idroid::swap_warm::warm_swapped_pages();
  check(!live.cancelled && !live.unsupported, "live warm_swapped_pages runs cleanly on this kernel");

  // Cleanup temp tree.
  unlink((g10 + "/renders/link").c_str());
  unlink((g10 + "/renders/r1").c_str());
  unlink((g10 + "/translations/t1").c_str());
  unlink((g1 + "/renders/old").c_str());
  unlink((rt + "/pipelines-abcd").c_str());
  unlink((rt + "/pipelines-abcd.tmp").c_str());
  unlink((rt + "/state").c_str());
  unlink((answers + "/ans1").c_str());
  rmdir((g10 + "/renders").c_str());
  rmdir((g10 + "/translations").c_str());
  rmdir(g10.c_str());
  rmdir((g1 + "/renders").c_str());
  rmdir(g1.c_str());
  rmdir(gbad.c_str());
  rmdir(rt.c_str());
  rmdir(answers.c_str());
  rmdir(root.c_str());
}

}  // namespace

int main() {
  test_parse_smaps();
  test_collect_swap_runs();
  test_pagemap_and_fallback();
  test_warm_memfd_ranges();
  test_cache_warm_and_visibility();
  printf("%s: %d failure(s)\n", failures ? "FAIL" : "ok", failures);
  return failures != 0;
}
