// SPDX-License-Identifier: GPL-3.0-or-later

#include "vm.h"

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <mutex>
#include <new>

#include "commpage.h"
#include "identity.h"
#include "lock.h"
#include "log.h"
#include "maps_reader.h"
#include "memobj.h"
#include "shm.h"
#include "signals.h"

namespace idroid::vm {
namespace {

struct ReclaimRing {
  uint64_t addr = 0;
  uint64_t size = 0;
  uint32_t len = 0;
  uint32_t max_len = 0;
};
ReclaimRing g_reclaim;
Lock g_reclaim_lock;

// Absolute page numbers keep both halves of a run crossing 4 GiB contiguous
// and keep the read-only cache bits stable when exec changes the image floor.
constexpr uint64_t kMaxPages = kGuestHiMax / kPage;
uint64_t g_bits[kMaxPages / 64];  // 1 = used
// Upper bound on used addresses outside the permanent commpage nesting
// reservation. Updated under the allocator lock, inherited at fork. Lower
// it only on exec, when the surviving ranges are completely known.
uint64_t g_clear_end = kGuestLo;
Lock g_lock;
uint64_t g_alloc_cur = 0;  // next-fit page cursor for kAllocHint
uint64_t g_heap_cur = 0;   // next-fit page cursor for kHeapRangeLo
std::atomic<uint64_t> g_used_pages{0};  // total 1-bits in g_bits (includes nesting range)

constexpr int kMaxRoRanges = 256;
Range g_ro_ranges[kMaxRoRanges];
int g_nro_ranges = 0;
uint64_t g_ro_lo = 0, g_ro_hi = 0;
std::atomic<bool> g_ro_dirty{false};

constexpr int kMaxCacheData = 256;
Range g_cache_data[kMaxCacheData];
std::atomic<bool> g_cache_data_plain[kMaxCacheData];
int g_ncache_data = 0;
uint64_t g_cache_data_lo = UINT64_MAX, g_cache_data_hi = 0;

bool overlaps_ro_cache(uint64_t addr, uint64_t len) {
  int n = g_nro_ranges;
  if (!n || !len) return false;
  uint64_t end = addr + len;
  if (end <= g_ro_lo || addr >= g_ro_hi) return false;
  int lo = 0, hi = n;
  while (lo < hi) {
    int mid = (lo + hi) >> 1;
    if (g_ro_ranges[mid].hi <= addr) lo = mid + 1;
    else hi = mid;
  }
  return lo < n && g_ro_ranges[lo].lo < end;
}

bool any_used(uint64_t lo_addr, uint64_t hi_addr) {
  if (hi_addr <= lo_addr) return false;
  uint64_t p = lo_addr / kPage;
  uint64_t end = hi_addr / kPage;
  uint64_t w = p >> 6, w_end = end >> 6;
  if (w == w_end) {
    uint64_t mask = ((1ull << (end - p)) - 1) << (p & 63);
    return (g_bits[w] & mask) != 0;
  }
  if (p & 63) {
    if (g_bits[w] & (~0ull << (p & 63))) return true;
    ++w;
  }
  for (; w < w_end; ++w)
    if (g_bits[w]) return true;
  if (end & 63) {
    if (g_bits[w_end] & ((1ull << (end & 63)) - 1)) return true;
  }
  return false;
}

struct Guard {
  Hold h{g_lock};
};

// Returns the first used page index in [p, p + n), or UINT64_MAX if all n pages are free.
uint64_t first_used_in_range(uint64_t p, uint64_t n) {
  uint64_t end = p + n;
  uint64_t w = p >> 6, w_end = end >> 6;
  if (w == w_end) {
    uint64_t mask = ((1ull << n) - 1) << (p & 63);
    uint64_t v = g_bits[w] & mask;
    return v ? (w << 6) + static_cast<uint64_t>(__builtin_ctzll(v)) : UINT64_MAX;
  }
  if (p & 63) {
    uint64_t mask = ~0ull << (p & 63);
    uint64_t v = g_bits[w] & mask;
    if (v) return (w << 6) + static_cast<uint64_t>(__builtin_ctzll(v));
    ++w;
  }
  for (; w < w_end; ++w) {
    if (g_bits[w]) return (w << 6) + static_cast<uint64_t>(__builtin_ctzll(g_bits[w]));
  }
  if (end & 63) {
    uint64_t mask = (1ull << (end & 63)) - 1;
    uint64_t v = g_bits[w_end] & mask;
    if (v) return (w_end << 6) + static_cast<uint64_t>(__builtin_ctzll(v));
  }
  return UINT64_MAX;
}

// Returns the last used page index in [p, p + n), or UINT64_MAX if all n pages are free.
uint64_t last_used_in_range(uint64_t p, uint64_t n) {
  if (!n) return UINT64_MAX;
  uint64_t last = p + n - 1;
  uint64_t w_lo = p >> 6, w_hi = last >> 6;
  if (w_lo == w_hi) {
    uint64_t mask = (n == 64 ? ~0ull : ((1ull << n) - 1)) << (p & 63);
    uint64_t v = g_bits[w_hi] & mask;
    return v ? (w_hi << 6) + (63u - static_cast<uint64_t>(__builtin_clzll(v))) : UINT64_MAX;
  }
  uint64_t hi_cnt = (last & 63) + 1;
  uint64_t hi_mask = hi_cnt == 64 ? ~0ull : ((1ull << hi_cnt) - 1);
  if (uint64_t v = g_bits[w_hi] & hi_mask)
    return (w_hi << 6) + (63u - static_cast<uint64_t>(__builtin_clzll(v)));
  for (uint64_t w = w_hi; w-- > w_lo + 1;) {
    if (g_bits[w]) return (w << 6) + (63u - static_cast<uint64_t>(__builtin_clzll(g_bits[w])));
  }
  uint64_t lo_mask = ~0ull << (p & 63);
  if (uint64_t v = g_bits[w_lo] & lo_mask)
    return (w_lo << 6) + (63u - static_cast<uint64_t>(__builtin_clzll(v)));
  return UINT64_MAX;
}

// Under the lock; each word stored whole (atomically), for page_free_unlocked.
void set_range_bits(uint64_t p, uint64_t n, bool v) {
  if (!n) return;
  uint64_t end = p + n;
  uint64_t w = p >> 6, w_end = end >> 6;
  uint64_t delta = 0;
  auto apply = [&](uint64_t idx, uint64_t mask) {
    uint64_t old = g_bits[idx];
    if (v) {
      uint64_t added = mask & ~old;
      if (added) {
        __atomic_store_n(&g_bits[idx], old | mask, __ATOMIC_RELAXED);
        delta += static_cast<uint64_t>(__builtin_popcountll(added));
      }
    } else {
      uint64_t removed = mask & old;
      if (removed) {
        __atomic_store_n(&g_bits[idx], old & ~mask, __ATOMIC_RELAXED);
        delta += static_cast<uint64_t>(__builtin_popcountll(removed));
      }
    }
  };
  if (w == w_end) {
    apply(w, ((1ull << (end - p)) - 1) << (p & 63));
  } else {
    if (p & 63) {
      apply(w, ~0ull << (p & 63));
      ++w;
    }
    const uint64_t fill = v ? ~0ull : 0ull;
    for (; w < w_end; ++w) {
      uint64_t old = g_bits[w];
      if (old != fill) {
        __atomic_store_n(&g_bits[w], fill, __ATOMIC_RELAXED);
        delta += static_cast<uint64_t>(__builtin_popcountll(v ? ~old : old));
      }
    }
    if (end & 63) apply(w_end, (1ull << (end & 63)) - 1);
  }
  if (delta) {
    if (v) g_used_pages.fetch_add(delta, std::memory_order_relaxed);
    else g_used_pages.fetch_sub(delta, std::memory_order_relaxed);
  }
}

void set_range(uint64_t p, uint64_t n, bool v) {
  if (v && n) {
    const uint64_t end = (p + n) * kPage;
    if (end > g_clear_end && (end > kNestingEnd || p * kPage < kNestingStart))
      g_clear_end = end;
  }
  set_range_bits(p, n, v);
}

// Clears allocator bits in [lo, hi) while leaving [kNestingStart, kNestingEnd) marked used,
// keeping the nesting range's bitmap pages untouched and shared across forks.
void clear_outside_nesting(uint64_t lo, uint64_t hi) {
  if (hi > g_clear_end) hi = g_clear_end;
  if (lo >= hi) return;
  if (lo < kNestingStart) {
    uint64_t end = hi < kNestingStart ? hi : kNestingStart;
    set_range(lo / kPage, (end - lo) / kPage, false);
  }
  if (hi > kNestingEnd) {
    uint64_t start = lo > kNestingEnd ? lo : kNestingEnd;
    set_range(start / kPage, (hi - start) / kPage, false);
  }
}

bool reserve_exact(uint64_t lo, uint64_t hi) {
  void* at = reinterpret_cast<void*>(lo);
  void* r = mmap(at, hi - lo, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
  if (r == at) return true;
  // A host that did not recognize MAP_FIXED_NOREPLACE may have taken a hint.
  if (r != MAP_FAILED) {
    munmap(r, hi - lo);
    errno = EEXIST;
  }
  return false;
}

// Also reset untracked protection changes in the low range on a cache-preserving exec.
void reset_low() {
  if (guest_lo() == kGuestLo) return;
  if (mmap(reinterpret_cast<void*>(guest_lo()), kGuestLo - guest_lo(), PROT_NONE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED)
    fatal("cannot restore low guest reservation: %s", strerror(errno));
  clear_outside_nesting(guest_lo(), kGuestLo);
  g_guest_lo = kGuestLo;
}

}  // namespace

void set_pagezero(uint64_t size) {
  if (size && size < kGuestLo && size == round_down(size))
    g_guest_lo = size < reserved_lo() ? reserved_lo() : size;
}

void reserve_all() {
  bool ok = false;
  if (identity::mac()) {
    for (uint64_t hi : {kGuestHiMac, kGuestHiMacFallback, kGuestHiMacLegacy}) {
      g_guest_hi = hi;
      if ((ok = reserve_exact(kGuestLo, hi))) break;
    }
    if (ok && reserve_exact(kMacLowBase, kGuestLo)) g_reserved_lo = kMacLowBase;
  } else {
    ok = reserve_exact(kGuestLo, g_guest_hi);
  }
  if (!ok)
    fatal("cannot reserve the guest range %#llx..%#llx: %s", (unsigned long long)kGuestLo,
          (unsigned long long)g_guest_hi, strerror(errno));
  // Keep the commpage nesting area out of the allocator.
  set_range(kNestingStart / kPage, (kNestingEnd - kNestingStart) / kPage, true);
  memobj::bump_maps_gen();
}

void reset() {
  memobj::reset_local();
  reset_low();
  g_ncache_data = 0;
  mmap(reinterpret_cast<void*>(kGuestLo), g_guest_hi - kGuestLo, PROT_NONE,
       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  // (Not memset: untouched pages of the map stay shared with the parent.)
  clear_outside_nesting(kGuestLo, g_guest_hi);
  g_clear_end = kGuestLo;
  set_range(kNestingStart / kPage, (kNestingEnd - kNestingStart) / kPage, true);
  g_alloc_cur = 0;
  g_heap_cur = 0;
  new (&g_lock) Lock();
  g_reclaim = {};
  new (&g_reclaim_lock) Lock();
  memobj::bump_maps_gen();
}

void reset_keeping(const Range* kept, int nkept) {
  memobj::reset_local();
  reset_low();
  g_ncache_data = 0;
  uint64_t cur = kGuestLo;
  for (int i = 0; i < nkept; ++i) {
    if (kept[i].lo > cur) {
      if (any_used(cur, kept[i].lo)) {
        mmap(reinterpret_cast<void*>(cur), kept[i].lo - cur, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
      }
      clear_outside_nesting(cur, kept[i].lo);
    }
    if (kept[i].hi > cur) cur = kept[i].hi;
  }
  if (cur < g_guest_hi) {
    if (any_used(cur, g_guest_hi)) {
      mmap(reinterpret_cast<void*>(cur), g_guest_hi - cur, PROT_NONE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    }
    clear_outside_nesting(cur, g_guest_hi);
  }
  g_clear_end = kGuestLo;
  g_alloc_cur = 0;
  g_heap_cur = 0;
  new (&g_lock) Lock();
  g_reclaim = {};
  new (&g_reclaim_lock) Lock();
  set_range(kNestingStart / kPage, (kNestingEnd - kNestingStart) / kPage, true);
  for (int i = 0; i < nkept; ++i)
    set_range(kept[i].lo / kPage, (kept[i].hi - kept[i].lo) / kPage, true);
  memobj::bump_maps_gen();
}

void set_ro_cache_ranges(const Range* ranges, int nranges) {
  g_nro_ranges = nranges > kMaxRoRanges ? 0 : nranges;
  for (int i = 0; i < g_nro_ranges; ++i) g_ro_ranges[i] = ranges[i];
  g_ro_lo = g_nro_ranges ? g_ro_ranges[0].lo : 0;
  g_ro_hi = g_nro_ranges ? g_ro_ranges[g_nro_ranges - 1].hi : 0;
  g_ro_dirty.store(false, std::memory_order_relaxed);
}

void set_cache_data(const Range* ranges, int nranges) {
  g_ncache_data = nranges < kMaxCacheData ? nranges : kMaxCacheData;
  g_cache_data_lo = UINT64_MAX;
  g_cache_data_hi = 0;
  for (int i = 0; i < g_ncache_data; ++i) {
    g_cache_data[i] = ranges[i];
    g_cache_data_plain[i].store(true, std::memory_order_relaxed);
    g_cache_data_lo = std::min(g_cache_data_lo, ranges[i].lo);
    g_cache_data_hi = std::max(g_cache_data_hi, ranges[i].hi);
  }
}

void note_cache_data_change(uint64_t addr, uint64_t len) {
  if (!len || addr >= g_cache_data_hi || addr + len <= g_cache_data_lo) return;
  for (int i = 0; i < g_ncache_data; ++i)
    if (addr < g_cache_data[i].hi && addr + len > g_cache_data[i].lo)
      g_cache_data_plain[i].store(false, std::memory_order_relaxed);
}

bool cache_data_plain(int index) {
  return index < g_ncache_data && g_cache_data_plain[index].load(std::memory_order_relaxed);
}

bool cache_data_protect(uint64_t addr, uint64_t len, int prot) {
  if (prot != PROT_READ && prot != (PROT_READ | PROT_WRITE)) return false;
  if (!len || addr < g_cache_data_lo || addr >= g_cache_data_hi) return false;
  for (int i = 0; i < g_ncache_data; ++i)
    if (addr >= g_cache_data[i].lo && addr < g_cache_data[i].hi)
      return len <= g_cache_data[i].hi - addr && g_cache_data_plain[i].load(std::memory_order_relaxed);
  return false;
}

void note_ro_cache_write(uint64_t addr, uint64_t len) {
  note_cache_data_change(addr, len);
  if (overlaps_ro_cache(addr, len) && !g_ro_dirty.exchange(true, std::memory_order_relaxed))
    ILOG(kLoad, "shared cache written on at %#llx+%#llx", (unsigned long long)addr, (unsigned long long)len);
}

bool ro_cache_dirty() { return g_ro_dirty.load(std::memory_order_relaxed); }
void clear_ro_cache_dirty() { g_ro_dirty.store(false, std::memory_order_relaxed); }

void mark(uint64_t addr, uint64_t len, bool v) {
  Guard g;
  uint64_t p = addr / kPage, n = round_up(len) / kPage;
  set_range(p, n, v);
  if (!v) {
    if (g_alloc_cur == p + n) g_alloc_cur = p;
    if (g_heap_cur == p + n) g_heap_cur = p;
  }
}

bool is_free(uint64_t addr, uint64_t len) {
  if (!range_in_guest(addr, len)) return false;
  Guard g;
  uint64_t p = addr / kPage, n = round_up(len) / kPage;
  return n == 0 || first_used_in_range(p, n) == UINT64_MAX;
}

bool page_free_unlocked(uint64_t addr) {
  if (!in_guest(addr)) return false;
  uint64_t p = addr / kPage;
  return (__atomic_load_n(&g_bits[p >> 6], __ATOMIC_RELAXED) & (1ull << (p & 63))) == 0;
}

bool fault_is_protection(int si_code, uint64_t addr) {
  return si_code > 0 && in_guest(addr) && !page_free_unlocked(addr);
}

bool claim_if_free(uint64_t addr, uint64_t len) {
  if ((addr & (kPage - 1)) || len > UINT64_MAX - (kPage - 1)) return false;
  uint64_t rlen = round_up(len);
  if (!range_in_guest(addr, rlen)) return false;
  Guard g;
  uint64_t p = addr / kPage, n = rlen / kPage;
  if (n == 0) return true;
  if (first_used_in_range(p, n) != UINT64_MAX) return false;
  set_range(p, n, true);
  return true;
}

uint64_t mapped_bytes() {
  constexpr uint64_t kNestingPages = (kNestingEnd - kNestingStart) / kPage;
  uint64_t used = g_used_pages.load(std::memory_order_relaxed);
  return (used > kNestingPages ? used - kNestingPages : 0) * kPage;
}

uint64_t find_free_run_locked(uint64_t from, uint64_t to, uint64_t n, uint64_t step,
                              bool claim = true) {
  auto align_up = [step](uint64_t x) -> uint64_t {
    if (step == 1) return x;
    uint64_t rem = x & (step - 1);
    return rem ? x + (step - rem) : x;
  };
  uint64_t p = align_up(from);
  while (p <= to && n <= to - p) {
    uint64_t w = p >> 6;
    uint64_t bit = p & 63;
    uint64_t rem = g_bits[w] >> bit;
    if (rem == (~0ull >> bit)) {
      uint64_t next_p = (w + 1) << 6;
      while (next_p <= to && n <= to - next_p && g_bits[next_p >> 6] == ~0ull) next_p += 64;
      p = align_up(next_p);
      continue;
    }
    if (rem & 1) {
      uint64_t next_p = p + static_cast<uint64_t>(__builtin_ctzll(~rem));
      p = align_up(next_p);
      continue;
    }
    uint64_t hit = first_used_in_range(p, n);
    if (hit == UINT64_MAX) {
      if (claim) set_range(p, n, true);
      return p * kPage;
    }
    uint64_t next_p = hit + 1;
    p = align_up(next_p);
  }
  return UINT64_MAX;
}

uint64_t find_free_run_high_locked(uint64_t from, uint64_t to, uint64_t n, uint64_t step) {
  if (to <= from || n == 0 || n > to - from) return UINT64_MAX;
  auto align_down = [step](uint64_t x) -> uint64_t {
    if (step == 1) return x;
    uint64_t rem = x & (step - 1);
    return rem ? x - rem : x;
  };
  uint64_t cand = to - n;
  uint64_t p = align_down(cand);
  while (p >= from) {
    uint64_t hit = last_used_in_range(p, n);
    if (hit == UINT64_MAX) {
      set_range(p, n, true);
      return p * kPage;
    }
    uint64_t top_used = hit;
    uint64_t w = hit >> 6;
    if (g_bits[w] == ~0ull) {
      uint64_t from_w = from >> 6;
      while (w > from_w && g_bits[w] == ~0ull) --w;
      if (g_bits[w] == ~0ull) return UINT64_MAX;
      top_used = (w + 1) << 6;
    }
    if (top_used < n) return UINT64_MAX;
    uint64_t next_cand = top_used - n;
    if (next_cand < from) return UINT64_MAX;
    p = align_down(next_cand);
  }
  return UINT64_MAX;
}

uint64_t allocate(uint64_t len, uint64_t hint, uint64_t align, bool heap) {
  if (len == 0 || len > UINT64_MAX - (kPage - 1)) return 0;
  uint64_t n = round_up(len) / kPage;
  uint64_t top = g_guest_hi / kPage;
  if (n == 0 || n > top) return 0;
  if (align < kPage) align = kPage;
  if ((align & (align - 1)) != 0 || align >= g_guest_hi) return 0;
  uint64_t step = align / kPage;
  Guard g;
  auto search_any = [&](uint64_t from, uint64_t to) -> uint64_t {
    return find_free_run_locked(from, to, n, step);
  };
  // The heap range is the heap-tagged allocations' (map_anon gives them no other): anything
  // else goes there last, once no other free range will do. Electron's V8 asks for 16 GiB
  // and more with a hint outside the guest range; placed in the heap range, it left no room
  // for malloc, and every later heap-tagged vm_allocate failed (KERN_NO_SPACE). Whether a
  // request is a heap one is the caller's to say: a heap-tagged request may come with any
  // hint inside the heap range (map_anon keeps the caller's).
  const bool avoid_heap = !heap;
  constexpr uint64_t kHeapLoPage = kHeapRangeLo / kPage;
  constexpr uint64_t kHeapHiPage = kHeapRangeHi / kPage;
  auto search = [&](uint64_t from, uint64_t to) -> uint64_t {
    if (!avoid_heap) return search_any(from, to);
    uint64_t r = UINT64_MAX;
    if (from < kHeapLoPage) r = search_any(from, to < kHeapLoPage ? to : kHeapLoPage);
    if (r == UINT64_MAX && to > kHeapHiPage) r = search_any(from > kHeapHiPage ? from : kHeapHiPage, to);
    return r;
  };
  // Unconstrained allocation stays above 4 GiB even for small-guard images.
  constexpr uint64_t bottom = kGuestLo / kPage;
  uint64_t h = hint < kGuestLo ? bottom : hint / kPage;
  if (h > top) h = top;
  uint64_t* cur = hint == kAllocHint ? &g_alloc_cur : (hint == kHeapRangeLo ? &g_heap_cur : nullptr);
  // Keep default-range allocations in [kAllocHint, kDefaultRangeEnd) before spilling above,
  // and heap-range allocations in [kHeapRangeLo, kHeapRangeHi) before spilling.
  uint64_t pref_hi = hint == kAllocHint ? kDefaultRangeEnd / kPage
                   : (hint == kHeapRangeLo ? kHeapRangeHi / kPage : top);
  uint64_t r = UINT64_MAX;
  if (cur && *cur >= h && *cur < pref_hi) {
    r = search(*cur, pref_hi);
    if (r == UINT64_MAX && *cur > h) {
      uint64_t wrap_hi = *cur + n < pref_hi ? *cur + n : pref_hi;
      r = search(h, wrap_hi);
    }
  } else {
    r = search(h, pref_hi);
  }
  // For default-range requests (hint == kAllocHint), search [kGuestLo, kAllocHint) before
  // spilling above kDefaultRangeEnd: [kGuestLo, kAllocHint) lies inside [kGuestLo, kDefaultRangeEnd)
  // and keeps map_anon() from failing with KERN_NO_SPACE (or do_mmap() from invading
  // vm.malloc_ranges / memobj remote slots at 0x400000000..0x500000000) once [kAllocHint,
  // kDefaultRangeEnd) fragments in large apps.
  if (r == UINT64_MAX && hint == kAllocHint && h > bottom) {
    uint64_t lo_hi = h + n < pref_hi ? h + n : pref_hi;
    r = search(bottom, lo_hi);
  }
  if (r == UINT64_MAX && pref_hi < top) r = search(pref_hi, top);
  if (r == UINT64_MAX && h > bottom) r = search(bottom, h + n < top ? h + n : top);
  if (r == UINT64_MAX && avoid_heap) r = search_any(bottom, top);
  if (r == UINT64_MAX) return 0;
  if (cur) {
    uint64_t end_p = r / kPage + n;
    if (end_p >= h && end_p <= pref_hi) *cur = end_p;
  }
  return r;
}

void release(uint64_t addr, uint64_t len) {
  len = round_up(len);
  memobj::on_unmap(addr, len);
  note_ro_cache_write(addr, len);
  ILOG(kVm, "release %#llx+%#llx", (unsigned long long)addr, (unsigned long long)len);
  mmap(reinterpret_cast<void*>(addr), len, PROT_NONE,
       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  mark(addr, len, false);
  memobj::bump_maps_gen(addr, addr + len);
}

bool is_heap_tag(uint32_t tag) {
  switch (tag) {
    case 2: case 3: case 4: case 7: case 9: case 12: case 13: case 42: case 43: case 45:
    case 51: case 53: case 70: case 88: case 89: case 100:
      return true;
    default:
      return false;
  }
}

namespace {

// Searches strictly within [r1_lo, r1_hi) (wrapping around within that subrange) and optionally
// within [r2_lo, r2_hi), without transiently marking pages outside the allowed bounds.
uint64_t allocate_in_ranges(uint64_t len, uint64_t align, uint64_t r1_lo, uint64_t r1_hi,
                            uint64_t r1_hint, uint64_t* r1_cur, uint64_t r2_lo, uint64_t r2_hi,
                            uint64_t r2_hint, bool r1_high_to_low = false) {
  if (len == 0 || len > UINT64_MAX - (kPage - 1)) return 0;
  uint64_t n = round_up(len) / kPage;
  uint64_t top = g_guest_hi / kPage;
  if (n == 0 || n > top) return 0;
  if (align < kPage) align = kPage;
  if ((align & (align - 1)) != 0 || align >= g_guest_hi) return 0;
  uint64_t step = align / kPage;
  Guard g;
  auto search = [&](uint64_t from, uint64_t to) -> uint64_t {
    return find_free_run_locked(from, to, n, step);
  };
  auto search_subrange = [&](uint64_t rlo, uint64_t rhi, uint64_t hint, uint64_t* cur,
                             bool high_to_low) -> uint64_t {
    uint64_t lo_p = rlo <= kGuestLo ? kGuestLo / kPage : round_up(rlo) / kPage;
    uint64_t hi_p = rhi >= g_guest_hi ? top : rhi / kPage;
    if (hi_p <= lo_p || n > hi_p - lo_p) return UINT64_MAX;
    if (high_to_low) return find_free_run_high_locked(lo_p, hi_p, n, step);
    uint64_t h = hint <= rlo ? lo_p : hint / kPage;
    if (h < lo_p || h > hi_p) h = lo_p;
    uint64_t r = UINT64_MAX;
    if (cur && *cur >= h && *cur < hi_p) {
      r = search(*cur, hi_p);
      if (r == UINT64_MAX && *cur > h) {
        uint64_t wrap_hi = *cur + n < hi_p ? *cur + n : hi_p;
        r = search(h, wrap_hi);
      }
    } else {
      r = search(h, hi_p);
    }
    if (r == UINT64_MAX && h > lo_p) {
      uint64_t wrap_hi = h + n < hi_p ? h + n : hi_p;
      r = search(lo_p, wrap_hi);
    }
    if (r != UINT64_MAX && cur) {
      uint64_t end_p = r / kPage + n;
      if (end_p >= h && end_p <= hi_p) *cur = end_p;
    }
    return r;
  };
  uint64_t r = search_subrange(r1_lo, r1_hi, r1_hint, r1_cur, r1_high_to_low);
  if (r == UINT64_MAX && r2_hi > r2_lo) r = search_subrange(r2_lo, r2_hi, r2_hint, nullptr, false);
  return r == UINT64_MAX ? 0 : r;
}

// Places a macOS non-heap reservation hinted above g_guest_hi without splitting an available
// contiguous 128 GiB V8 sandbox run. While a 128 GiB (4 GiB-aligned) run exists, fold hints
// into [sb + 128 GiB, g_guest_hi) first, then pack into [kHeapRangeHi, sb) before touching
// the sandbox run itself.
uint64_t allocate_folded_mac(uint64_t len, uint64_t align, uint64_t raw_hint,
                             bool can_fit_default) {
  if (len == 0 || len > UINT64_MAX - (kPage - 1)) return 0;
  uint64_t n = round_up(len) / kPage;
  uint64_t top = g_guest_hi / kPage;
  if (n == 0 || n > top) return 0;
  if (align < kPage) align = kPage;
  if ((align & (align - 1)) != 0 || align >= g_guest_hi) return 0;
  uint64_t step = align / kPage;
  Guard g;
  auto search_subrange = [&](uint64_t rlo, uint64_t rhi, uint64_t hint) -> uint64_t {
    uint64_t lo_p = rlo <= kGuestLo ? kGuestLo / kPage : round_up(rlo) / kPage;
    uint64_t hi_p = rhi >= g_guest_hi ? top : rhi / kPage;
    if (hi_p <= lo_p || n > hi_p - lo_p) return UINT64_MAX;
    uint64_t h = hint <= rlo ? lo_p : hint / kPage;
    if (h < lo_p || h > hi_p) h = lo_p;
    uint64_t r = find_free_run_locked(h, hi_p, n, step);
    if (r == UINT64_MAX && h > lo_p) {
      uint64_t wrap_hi = h + n < hi_p ? h + n : hi_p;
      r = find_free_run_locked(lo_p, wrap_hi, n, step);
    }
    return r;
  };
  auto fold = [&](uint64_t rlo, uint64_t rhi) -> uint64_t {
    uint64_t pages = (rhi - rlo) / kPage;
    uint64_t off_p = ((raw_hint / kPage) * 0x9e3779b97f4a7c15ull) % pages;
    return rlo + off_p * kPage;
  };
  constexpr uint64_t kSandboxLen = 128ull << 30;
  constexpr uint64_t kSandboxAlign = 4ull << 30;
  uint64_t heap_hi_p = kHeapRangeHi / kPage;
  uint64_t sb = find_free_run_locked(heap_hi_p, top, kSandboxLen / kPage, kSandboxAlign / kPage,
                                     /*claim=*/false);
  uint64_t r = UINT64_MAX;
  if (sb != UINT64_MAX) {
    const uint64_t sb_end = sb + kSandboxLen;
    if (g_guest_hi > sb_end && g_guest_hi - sb_end >= len)
      r = search_subrange(sb_end, g_guest_hi, fold(sb_end, g_guest_hi));
    if (r == UINT64_MAX && sb > kHeapRangeHi && sb - kHeapRangeHi >= len) {
      uint64_t lo_hint = (sb - kHeapRangeHi >= (64ull << 30)) ? fold(kHeapRangeHi, sb) : kHeapRangeHi;
      r = search_subrange(kHeapRangeHi, sb, lo_hint);
    }
    if (r == UINT64_MAX && can_fit_default)
      r = search_subrange(kGuestLo, kDefaultRangeEnd, kAllocHint);
    if (r == UINT64_MAX) r = search_subrange(sb, sb_end, sb);
  } else {
    r = search_subrange(kHeapRangeHi, g_guest_hi, fold(kHeapRangeHi, g_guest_hi));
    if (r == UINT64_MAX && can_fit_default)
      r = search_subrange(kGuestLo, kDefaultRangeEnd, kAllocHint);
  }
  return r == UINT64_MAX ? 0 : r;
}

}  // namespace

static int map_region(uint64_t* addr_io, uint64_t size, uint64_t mask, uint32_t flags, int prot,
                      void* staged, PrepareMapping prepare = nullptr, void* context = nullptr) {
  if (size == 0 || size > UINT64_MAX - (kPage - 1)) return 4;  // KERN_INVALID_ARGUMENT
  uint64_t len = round_up(size);
  if (!len) return 4;
  uint64_t addr = *addr_io;
  uint64_t align = kPage;
  if ((flags & 1) && mask >= kPage) {  // only the allocator needs an alignment
    const uint64_t addr_bits = (1ull << (64 - __builtin_clzll(g_guest_hi - 1))) - 1;
    const uint64_t eff_mask = mask & addr_bits;
    if (eff_mask >= kPage) {
      align = 1ull << (64 - __builtin_clzll(eff_mask));
      if (align >= g_guest_hi) return 3;  // KERN_NO_SPACE
    }
  }
  bool claimed = false;
  if (flags & 1) {  // VM_FLAGS_ANYWHERE
    const bool heap = is_heap_tag(flags >> 24);
    if (heap) {
      if (identity::mac() && !heap_fits_range(len, align)) {
        // On macOS, heap-tagged reservations whose size or alignment can never fit in
        // [kHeapRangeLo, kHeapRangeHi) (e.g. Bun's 32 GiB-aligned MarkedBlockCage with
        // VM_MEMORY_TCMALLOC) search [kHeapRangeHi, g_guest_hi). Requests that can fit
        // keep strict heap-range confinement.
        uint64_t hint = (addr >= kHeapRangeHi && addr < g_guest_hi) ? addr : kHeapRangeHi;
        addr = allocate_in_ranges(len, align, kHeapRangeHi, g_guest_hi, hint, nullptr, 0, 0, 0);
      } else {
        uint64_t hint = (addr >= kHeapRangeLo && addr < kHeapRangeHi) ? addr : kHeapRangeLo;
        addr = allocate_in_ranges(len, align, kHeapRangeLo, kHeapRangeHi, hint,
                                  hint == kHeapRangeLo ? &g_heap_cur : nullptr, 0, 0, 0);
      }
    } else if (!identity::mac()) {
      uint64_t hint = (addr >= kGuestLo && addr < kDefaultRangeEnd) ? addr : kAllocHint;
      addr = allocate_in_ranges(len, align, kGuestLo, kDefaultRangeEnd, hint,
                                hint == kAllocHint ? &g_alloc_cur : nullptr, 0, 0, 0);
    } else {
      // On macOS (320 GiB VA, 256 GiB fallback), large non-heap reservations (e.g.
      // PartitionAlloc / V8 / Oilpan cages) overflow [kGuestLo, kDefaultRangeEnd). Let
      // non-heap allocations use [kHeapRangeHi, g_guest_hi) while keeping [kDefaultRangeEnd,
      // kHeapRangeHi) reserved for remote slots and heap-tagged allocations. Place huge
      // reservations low so V8's 128 GiB sandbox leaves headroom above it, and serve non-huge
      // hints above g_guest_hi top-down from g_guest_hi so follow-up mappings (e.g. WebGPU
      // transfer buffers) stay out of the sandbox's path.
      constexpr uint64_t kHugeReservation = 4ull << 30;
      const bool huge = len >= kHugeReservation || align >= kHugeReservation;
      const bool high_hint = addr >= g_guest_hi && !huge;
      const bool prefer_above_heap = (addr >= kHeapRangeHi) ||
                                     (len > kDefaultRangeEnd - kGuestLo) ||
                                     (align > kDefaultRangeEnd - kGuestLo);
      if (prefer_above_heap) {
        const bool can_fit_default =
            len <= kDefaultRangeEnd - kGuestLo && align <= kDefaultRangeEnd - kGuestLo;
        if (high_hint) {
          if (g_guest_hi <= kGuestHiMacLegacy && can_fit_default) {
            // On the 192 GiB legacy fallback, [64 GiB, 192 GiB) is the only 128 GiB run.
            // Keep small out-of-range hints in the default range first, falling back low-to-high
            // above kHeapRangeHi so they do not chip away at the top of the sandbox run.
            addr = allocate_in_ranges(len, align, kGuestLo, kDefaultRangeEnd, kAllocHint,
                                      &g_alloc_cur, kHeapRangeHi, g_guest_hi, kHeapRangeHi);
          } else {
            addr = allocate_in_ranges(len, align, kHeapRangeHi, g_guest_hi, g_guest_hi, nullptr,
                                      can_fit_default ? kGuestLo : 0,
                                      can_fit_default ? kDefaultRangeEnd : 0, kAllocHint,
                                      /*r1_high_to_low=*/true);
          }
        } else if (addr >= g_guest_hi && len < (64ull << 30)) {
          addr = allocate_folded_mac(len, align, addr, can_fit_default);
        } else {
          uint64_t h1 = (len < (64ull << 30) && addr >= kHeapRangeHi && addr < g_guest_hi)
                            ? addr
                            : kHeapRangeHi;
          addr = allocate_in_ranges(len, align, kHeapRangeHi, g_guest_hi, h1, nullptr,
                                    can_fit_default ? kGuestLo : 0,
                                    can_fit_default ? kDefaultRangeEnd : 0, kAllocHint);
        }
      } else {
        uint64_t h1 = (addr >= kGuestLo && addr < kDefaultRangeEnd) ? addr : kAllocHint;
        addr = allocate_in_ranges(len, align, kGuestLo, kDefaultRangeEnd, h1,
                                  h1 == kAllocHint ? &g_alloc_cur : nullptr,
                                  kHeapRangeHi, g_guest_hi, kHeapRangeHi);
      }
    }
    if (!addr) return 3;  // KERN_NO_SPACE
    claimed = true;
  } else if (addr < guest_lo() || (addr & (kPage - 1)) || (addr & mask)) {
    return 1;  // KERN_INVALID_ADDRESS
  } else if (!range_in_guest(addr, len)) {
    return 3;  // KERN_NO_SPACE (e.g. macOS libmalloc 40-bit fixed pointer-range probe)
  } else if (!(flags & 0x4000)) {
    if (!claim_if_free(addr, len)) return 3;
    claimed = true;
  }
  if (prepare) {
    if (int kr = prepare(context, &staged)) {
      if (claimed) mark(addr, len, false);
      return kr;
    }
  }
  if (!(flags & 1)) note_ro_cache_write(addr, len);
  memobj::on_unmap(addr, len);
  int lflags = MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED;
  if (len >= (256ull << 20)) lflags |= MAP_NORESERVE;
  void* at = reinterpret_cast<void*>(addr);
  void* mapped = staged ? mremap(staged, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, at)
                        : mmap(at, len, prot, lflags, -1, 0);
  if (mapped == MAP_FAILED) {
    if (prepare) munmap(staged, len);
    if (claimed) mark(addr, len, false);
    return 3;
  }
  if (!claimed) mark(addr, len, true);
  memobj::bump_maps_gen(addr, addr + len);
  *addr_io = addr;
  ILOG(kVm, "vm_map %s %#llx+%#llx flags %#x prot %d", staged ? "staged" : "anon", (unsigned long long)addr,
       (unsigned long long)len, flags, prot);
  return 0;
}

int map_anon(uint64_t* addr, uint64_t size, uint64_t mask, uint32_t flags, int prot) {
  const int kr = map_region(addr, size, mask, flags, prot, nullptr);
  if (kr == 0 && prot == (PROT_READ | PROT_WRITE)) memobj::note_fresh(*addr, size);
  return kr;
}

int map_staged(uint64_t* addr, uint64_t len, uint64_t mask, uint32_t flags, int prot, void* staged) {
  return map_region(addr, len, mask, flags, prot, staged);
}

int map_prepared(uint64_t* addr, uint64_t len, uint64_t mask, uint32_t flags, int prot,
                 PrepareMapping prepare, void* context) {
  return map_region(addr, len, mask, flags, prot, nullptr, prepare, context);
}

namespace {

// Promotes a private file-backed [addr, addr + len) range into an anonymous private mapping
// with `target_prot` in one atomic mremap step so concurrent threads executing in the same
// 16 KiB page never fault and Android SELinux FILE__EXECMOD denials on dirtied app_data_file
// pages are avoided. Never used on MAP_SHARED mappings so shared alias coherence is preserved.
bool promote_private_exec_anon(void* at, uint64_t addr, uint64_t len, int target_prot) {
  void* copy = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (copy == MAP_FAILED) return false;
  memcpy(copy, at, len);
  if (mprotect(copy, len, target_prot) != 0 ||
      mremap(copy, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, at) == MAP_FAILED) {
    munmap(copy, len);
    return false;
  }
  __builtin___clear_cache(reinterpret_cast<char*>(addr), reinterpret_cast<char*>(addr + len));
  return true;
}

}  // namespace

int protect(uint64_t a, uint64_t size, int prot) {
  if (size == 0) return 0;
  uint64_t end;
  if (__builtin_add_overflow(a, size, &end) || end > UINT64_MAX - (kPage - 1)) return 1;
  uint64_t addr = round_down(a), len = round_up(end) - addr;
  if (!len) return 0;
  if (!range_in_guest(addr, len)) return 1;
  if (cache_data_protect(addr, len, prot)) return 0;
  const bool ro_hit = overlaps_ro_cache(addr, len);
  if (prot & PROT_WRITE) note_ro_cache_write(addr, len);
  const bool check_exec_ro = ro_hit && (prot & PROT_WRITE) && !(prot & PROT_EXEC) && len <= (4ull << 20);
  memobj::Region cur_reg{};
  const bool was_exec_ro = check_exec_ro && memobj::region(addr, &cur_reg) && cur_reg.lo <= addr &&
                           addr + len <= cur_reg.hi && !cur_reg.shared && (cur_reg.prot & PROT_EXEC);
  memobj::on_protect(addr, len, prot);
  struct BumpOnExit {
    ~BumpOnExit() { memobj::bump_maps_gen(); }
  } bump;
  void* at = reinterpret_cast<void*>(addr);
  if (was_exec_ro) {
    // Keep PROT_EXEC intact while a live private dyld_shared_cache code page is made writable
    // so concurrent threads executing in the same 16 KiB page do not fault.
    int rwx = prot | PROT_EXEC;
    if (mprotect(at, len, rwx) == 0 || promote_private_exec_anon(at, addr, len, rwx)) return 0;
  }
  if (mprotect(at, len, prot) == 0) return 0;
  // Recover from Android SELinux EACCES (FILE__EXECMOD) when restoring PROT_EXEC on a dirtied
  // private file-backed mapping. Query /proc/self/maps lazily only on actual EACCES failure.
  if (errno == EACCES && (prot & PROT_EXEC) && len <= (16ull << 20) &&
      memobj::region(addr, &cur_reg) && cur_reg.lo <= addr && addr + len <= cur_reg.hi &&
      !cur_reg.shared) {
    if (cur_reg.prot & PROT_READ) {
      if (promote_private_exec_anon(at, addr, len, prot)) return 0;
    } else if (mprotect(at, len, PROT_READ) == 0) {
      if (promote_private_exec_anon(at, addr, len, prot)) return 0;
      mprotect(at, len, cur_reg.prot);
    }
  }
  return 2;  // KERN_PROTECTION_FAILURE
}

int deallocate(uint64_t a, uint64_t size) {
  if (size == 0) return 0;
  uint64_t end;
  if (__builtin_add_overflow(a, size, &end) || end > UINT64_MAX - (kPage - 1)) return 0;
  uint64_t addr = round_down(a), len = round_up(end) - addr;
  if (len && range_in_guest(addr, len)) release(addr, len);
  return 0;
}

bool write_code(uint64_t addr, const void* bytes, size_t n, bool cache_kept) {
  uint64_t page = round_down(addr), len = round_up(addr + n) - page;
  memobj::prepare_write(page, len);
  if (!cache_kept) note_ro_cache_write(page, len);
  void* at = reinterpret_cast<void*>(page);
  if (mprotect(at, len, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
    memcpy(reinterpret_cast<void*>(addr), bytes, n);
    mprotect(at, len, PROT_READ | PROT_EXEC);
  } else {
    void* copy = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (copy == MAP_FAILED) return false;
    memcpy(copy, at, len);
    memcpy(static_cast<char*>(copy) + (addr - page), bytes, n);
    if (mprotect(copy, len, PROT_READ | PROT_EXEC) != 0 ||
        mremap(copy, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, at) == MAP_FAILED) {
      munmap(copy, len);
      return false;
    }
  }
  __builtin___clear_cache(reinterpret_cast<char*>(addr), reinterpret_cast<char*>(addr + n));
  memobj::bump_maps_gen();
  return true;
}

// ---- memory mapped twice -------------------------------------------------------------------------

namespace {

// The range whose writers make_shareable holds, and when it let them go: a write fault
// taken while it held may reach its handler after.
std::mutex g_share_lock;  // one make_shareable at a time
std::atomic<uint64_t> g_held_lo{0}, g_held_hi{0};
std::atomic<uint32_t> g_holding{0};  // 1 while the range is held
std::atomic<int64_t> g_released_ns{0};

int64_t monotonic_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

bool pwrite_all(int fd, const uint8_t* buf, size_t len, uint64_t off) {
  size_t done = 0;
  while (done < len) {
    ssize_t n = pwrite(fd, buf + done, len - done, static_cast<off_t>(off + done));
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    done += static_cast<size_t>(n);
  }
  return true;
}

enum class ShareSource { kAlreadyShared, kPrivateAnon, kOther };

// Inspects /proc/self/maps under g_share_lock to verify what backs [addr, addr + len) right now:
// another concurrent remap may already have turned the range into a shared memfd mapping (whose
// fresh PTEs are not faulted in yet, so skipping absent PTEs would lose data), or part of the
// range may be file-backed.
ShareSource classify_share_source(uint64_t addr, uint64_t len) {
  int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return ShareSource::kOther;
  const uint64_t end = addr + len;
  uint64_t covered = addr;
  bool all_private_anon = true;
  bool already_shared = false;
  auto check_vma = [&](uint64_t lo, uint64_t hi, uint64_t, int prot, bool shared, const char* p) -> bool {
    if (hi <= covered) return true;
    if (lo > covered) {
      all_private_anon = false;
      return false;
    }
    if (lo <= addr && end <= hi && shared && (prot & PROT_READ)) {
      already_shared = true;
      return false;
    }
    while (*p == ' ' || *p == '\t') ++p;
    const bool anon = (*p == '\0' || *p == '[');
    if (shared || !(prot & PROT_READ) || !anon) {
      all_private_anon = false;
      return false;
    }
    covered = hi < end ? hi : end;
    return covered < end;
  };
  memobj::scan_maps_fd(fd, addr, check_vma);
  close(fd);
  if (already_shared) return ShareSource::kAlreadyShared;
  return (all_private_anon && covered >= end) ? ShareSource::kPrivateAnon : ShareSource::kOther;
}

// For private anonymous memory, copy only present or swapped pages so untouched
// pages stay sparse. An unavailable pagemap calls for a full copy. A failed
// write must abort the replacement, even if the file already has the right size.
bool copy_share_source(int fd, uint64_t addr, uint64_t len, ShareSource kind) {
  auto copy_all = [&] { return pwrite_all(fd, reinterpret_cast<const uint8_t*>(addr), len, 0); };
  const long hpage_raw = sysconf(_SC_PAGESIZE);
  const uint64_t hpage = hpage_raw > 0 ? static_cast<uint64_t>(hpage_raw) : 4096ull;
  if (kind != ShareSource::kPrivateAnon || len < 4 * kPage || ((addr | len) & (hpage - 1)) != 0)
    return copy_all();
  int pm = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
  if (pm < 0) return copy_all();

  constexpr size_t kBatch = 2048;
  constexpr uint64_t kPresentOrSwap = (1ull << 63) | (1ull << 62);
  uint64_t entries[kBatch];
  const uint64_t total_pages = len / hpage;

  for (uint64_t base = 0; base < total_pages;) {
    const size_t batch = static_cast<size_t>(total_pages - base < kBatch ? total_pages - base : kBatch);
    const size_t want_bytes = batch * sizeof(uint64_t);
    const uint64_t pm_off = ((addr / hpage) + base) * sizeof(uint64_t);
    size_t got_bytes = 0;
    while (got_bytes < want_bytes) {
      ssize_t r = pread(pm, reinterpret_cast<uint8_t*>(entries) + got_bytes, want_bytes - got_bytes,
                        static_cast<off_t>(pm_off + got_bytes));
      if (r < 0 && errno == EINTR) continue;
      if (r <= 0) {
        close(pm);
        return copy_all();
      }
      got_bytes += static_cast<size_t>(r);
    }

    size_t i = 0;
    while (i < batch) {
      if ((entries[i] & kPresentOrSwap) == 0) {
        ++i;
        continue;
      }
      size_t j = i + 1;
      while (j < batch && (entries[j] & kPresentOrSwap) != 0) ++j;
      const uint64_t off = (base + i) * hpage;
      const size_t chunk = (j - i) * static_cast<size_t>(hpage);
      if (!pwrite_all(fd, reinterpret_cast<const uint8_t*>(addr + off), chunk, off)) {
        close(pm);
        return false;
      }
      i = j;
    }
    base += batch;
  }
  close(pm);
  return true;
}

}  // namespace

bool make_shareable(uint64_t addr, uint64_t len, int prot, int backing_fd) {
  memobj::prepare_write(addr, len);
  memobj::forget_region(addr, len);
  note_ro_cache_write(addr, len);
  std::lock_guard<std::mutex> hold(g_share_lock);
  const ShareSource kind = classify_share_source(addr, len);
  if (kind == ShareSource::kAlreadyShared) return true;
  int fd = backing_fd;
  if (fd >= 0) {
    // ftruncate alone leaves holes: a first store through either alias could
    // SIGBUS on a full filesystem. Reserve blocks before publishing the file.
    // A local memfd needs no disk reservation and can stay sparse.
    if (fallocate(fd, 0, 0, static_cast<off_t>(len)) != 0) return false;
  } else {
    fd = static_cast<int>(syscall(SYS_memfd_create, "ikernel-twice", 1 /*MFD_CLOEXEC*/));
    if (fd < 0) return false;
    if (ftruncate(fd, static_cast<off_t>(len)) != 0) {
      close(fd);
      return false;
    }
  }
  void* at = reinterpret_cast<void*>(addr);
  g_held_lo = addr;
  g_held_hi = addr + len;
  g_holding = 1;
  // Read-only while its bytes move, so they are the same in the file as in the memory it
  // replaces.
  const bool ok = mprotect(at, len, PROT_READ) == 0 && copy_share_source(fd, addr, len, kind) &&
                  mmap(at, len, prot, MAP_SHARED | MAP_FIXED, fd, 0) != MAP_FAILED;
  const int err = errno;
  if (!ok) mprotect(at, len, prot);
  memobj::bump_maps_gen();
  if (backing_fd < 0) close(fd);
  g_released_ns = monotonic_ns();
  g_holding = 0;
  syscall(SYS_futex, &g_holding, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
  if (!ok) errno = err;
  return ok;
}

bool share_at(uint64_t src, uint64_t len, uint64_t dst) {
  memobj::on_unmap(dst, len);
  note_ro_cache_write(dst, len);
  // An old size of 0 maps a shared mapping's pages again and leaves the mapping where it is.
  bool ok = mremap(reinterpret_cast<void*>(src), 0, len, MREMAP_MAYMOVE | MREMAP_FIXED,
                   reinterpret_cast<void*>(dst)) != MAP_FAILED;
  memobj::bump_maps_gen();
  return ok;
}

bool write_held(uint64_t addr) {
  if (addr < g_held_lo.load() || addr >= g_held_hi.load()) return false;
  while (g_holding.load() == 1) shm::wait_raw(&g_holding, 1, 100 * 1000000ll);
  // One taken while the range was held; a fault there long after it is another matter. A thread
  // has one such fault at most: the next was taken since, and is the guest's own, or a CoW copy's
  // where the address is used again.
  const int64_t released = g_released_ns.load();
  static thread_local int64_t retried = 0;
  if (retried == released || monotonic_ns() - released >= 2 * 1000000000ll) return false;
  retried = released;
  return true;
}

namespace {

struct ReclaimGuard {
  Hold h{g_reclaim_lock};
};

bool all_used(uint64_t addr, uint64_t len) {
  if (!range_in_guest(addr, len) || !len) return false;
  Guard g;
  uint64_t p = addr / kPage, n = round_up(len) / kPage;
  for (uint64_t i = p; i < p + n; ++i) {
    if (!(g_bits[i >> 6] & (1ull << (i & 63)))) return false;
  }
  return true;
}

// Shared ring layout in iOS / macOS 27.2.1 libsystem_kernel (LP64):
//   offset  16 (0x10): uint32_t len, uint32_t max_len
//   offset  56 (0x38): atomic uint64_t last_sample_time
//   offset  64 (0x40): atomic uint64_t kernel_accounting_ts
//   offset  72 (0x48): atomic uint64_t bytes_reclaimable
//   offset  80 (0x50): atomic uint64_t min_bytes
//   offset  88 (0x58): atomic uint64_t head
//   offset  96 (0x60): atomic uint64_t busy
//   offset 104 (0x68): atomic uint64_t tail
//   offset 128 (0x80): entries[] (16 bytes each: address, size, behavior, pad[3])
constexpr uint64_t kReclaimMaxBufferSize = 128ull << 20;
constexpr uint64_t kReclaimHeaderSize = 128;
constexpr uint64_t kReclaimEntrySize = 16;
constexpr uint64_t kReclaimHeadOff = 88;
constexpr uint64_t kReclaimBusyOff = 96;
constexpr uint64_t kReclaimTailOff = 104;
constexpr uint8_t kReclaimActionFree = 1;
constexpr uint8_t kReclaimActionDeallocate = 2;
constexpr int kReclaimResourceShortage = static_cast<int>((0x8u << 26) | (1u << 14) | 6u);

struct ReclaimEntry {
  uint64_t address;
  uint32_t size;
  uint8_t behavior;
  uint8_t pad[3];
};
static_assert(sizeof(ReclaimEntry) == kReclaimEntrySize);

int reclaim_flush_locked(uint32_t max_entries, uint64_t* bytes_reclaimed_out) {
  *bytes_reclaimed_out = 0;
  if (!g_reclaim.addr || !g_reclaim.len) return 4;  // KERN_INVALID_ARGUMENT
  if (!all_used(g_reclaim.addr, g_reclaim.size)) return 1;  // KERN_INVALID_ADDRESS
  auto* base = reinterpret_cast<uint8_t*>(g_reclaim.addr);
  auto* head_p = base + kReclaimHeadOff;
  auto* busy_p = base + kReclaimBusyOff;
  auto* tail_p = base + kReclaimTailOff;
  auto* entries = reinterpret_cast<ReclaimEntry*>(base + kReclaimHeaderSize);

  uint64_t total_bytes = 0;
  uint32_t done = 0;
  int retries = 0;
  while (done < max_entries) {
    uint64_t head = 0, tail = 0;
    if (idroid_guest_load_acq(head_p, &head, sizeof head) != 0 ||
        idroid_guest_load_acq(tail_p, &tail, sizeof tail) != 0) {
      *bytes_reclaimed_out = total_bytes;
      return 1;  // KERN_INVALID_ADDRESS
    }
    if (head >= tail) break;
    if (tail - head > g_reclaim.len) {
      *bytes_reclaimed_out = total_bytes;
      return 4;  // corrupted ring indices
    }
    uint64_t want = tail - head;
    if (want > max_entries - done) want = max_entries - done;
    if (want > 64) want = 64;
    uint64_t target = head + want;

    // Dekker handshake with userspace mach_vm_reclaim_try_cancel / try_enter.
    if (idroid_guest_store_rel(busy_p, target, sizeof target) != 0) {
      *bytes_reclaimed_out = total_bytes;
      return 1;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    uint64_t tail2 = 0;
    if (idroid_guest_load_acq(tail_p, &tail2, sizeof tail2) != 0) {
      (void)idroid_guest_store_rel(busy_p, head, sizeof head);
      *bytes_reclaimed_out = total_bytes;
      return 1;
    }
    if (tail2 < target) {
      if (tail2 <= head) {
        if (idroid_guest_store_rel(busy_p, head, sizeof head) != 0) {
          *bytes_reclaimed_out = total_bytes;
          return 1;
        }
        if (++retries >= 4) break;
        continue;
      }
      target = tail2;
      if (idroid_guest_store_rel(busy_p, target, sizeof target) != 0) {
        *bytes_reclaimed_out = total_bytes;
        return 1;
      }
      std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    retries = 0;

    static constexpr ReclaimEntry kZeroEntry{};
    for (uint64_t id = head; id < target; ++id) {
      ReclaimEntry* slot = entries + (id % g_reclaim.len);
      ReclaimEntry entry{};
      if (idroid_guest_write(&entry, slot, sizeof entry) != 0 ||
          idroid_guest_write(slot, &kZeroEntry, sizeof kZeroEntry) != 0) {
        if (id > head) (void)idroid_guest_store_rel(head_p, id, sizeof id);
        (void)idroid_guest_store_rel(busy_p, id, sizeof id);
        *bytes_reclaimed_out = total_bytes;
        return 1;  // KERN_INVALID_ADDRESS
      }
      uint64_t addr = entry.address;
      uint32_t sz = entry.size;
      uint8_t act = entry.behavior;
      if (!addr || !sz) continue;
      if (!range_in_guest(addr, sz)) continue;
      // Never reclaim the ring buffer itself or the commpage/nesting region.
      if (addr < g_reclaim.addr + g_reclaim.size && addr + sz > g_reclaim.addr) continue;
      if (addr < kNestingEnd && addr + sz > kNestingStart) continue;
      if (act == kReclaimActionFree) {
        uint64_t lo = round_up(addr), hi = round_down(addr + sz);
        if (hi > lo && !overlaps_ro_cache(lo, hi - lo) &&
            madvise(reinterpret_cast<void*>(lo), hi - lo, MADV_DONTNEED) == 0) {
          total_bytes += hi - lo;
        }
      } else if (act == kReclaimActionDeallocate) {
        uint64_t lo = round_down(addr), hi = round_up(addr + sz);
        if (hi > lo && !overlaps_ro_cache(lo, hi - lo) && deallocate(addr, sz) == 0) {
          total_bytes += hi - lo;
        }
      }
    }
    if (idroid_guest_store_rel(head_p, target, sizeof target) != 0) {
      *bytes_reclaimed_out = total_bytes;
      return 1;
    }
    done += static_cast<uint32_t>(target - head);
  }
  *bytes_reclaimed_out = total_bytes;
  return 0;
}

}  // namespace

int reclaim_allocate(uint32_t len, uint32_t max_len, uint64_t* addr_out,
                     uint64_t* timestamp_out) {
  if (!len || !max_len || max_len < len) return 4;  // KERN_INVALID_ARGUMENT
  constexpr uint64_t kMaxCap = (kReclaimMaxBufferSize - kReclaimHeaderSize) / kReclaimEntrySize;
  if (max_len > kMaxCap) return 3;  // KERN_NO_SPACE
  uint64_t bytes = round_up(kReclaimHeaderSize + static_cast<uint64_t>(max_len) * kReclaimEntrySize);
  if (!bytes || bytes > kReclaimMaxBufferSize) return 3;  // KERN_NO_SPACE
  ReclaimGuard g;
  if (g_reclaim.addr) return kReclaimResourceShortage;
  uint64_t addr = 0;
  int kr = map_anon(&addr, bytes, 0, 1 /*VM_FLAGS_ANYWHERE*/, PROT_READ | PROT_WRITE);
  if (kr) return kr;
  g_reclaim = {addr, bytes, len, max_len};
  *addr_out = addr;
  *timestamp_out = commpage::absolute_time();
  return 0;
}

int reclaim_flush(uint32_t max_entries, uint64_t* bytes_reclaimed_out,
                  uint64_t* timestamp_out) {
  ReclaimGuard g;
  int kr = reclaim_flush_locked(max_entries, bytes_reclaimed_out);
  if (!kr && timestamp_out) *timestamp_out = commpage::absolute_time();
  return kr;
}

int reclaim_resize(uint32_t new_len, uint64_t* bytes_reclaimed_out,
                   uint64_t* timestamp_out) {
  *bytes_reclaimed_out = 0;
  if (timestamp_out) *timestamp_out = 0;
  if (!new_len) return 4;  // KERN_INVALID_ARGUMENT
  ReclaimGuard g;
  if (!g_reclaim.addr) return 16;  // KERN_INVALID_TASK
  if (new_len > g_reclaim.max_len) return 3;  // KERN_NO_SPACE
  uint64_t new_size = round_up(kReclaimHeaderSize + static_cast<uint64_t>(new_len) * kReclaimEntrySize);
  if (!new_size || new_size > g_reclaim.size) return 3;  // KERN_NO_SPACE
  int kr = reclaim_flush_locked(UINT32_MAX, bytes_reclaimed_out);
  if (kr) return kr;
  g_reclaim.len = new_len;
  if (timestamp_out) *timestamp_out = commpage::absolute_time();
  return 0;
}

int reclaim_query(uint64_t* addr_out, uint64_t* size_out) {
  ReclaimGuard g;
  *addr_out = g_reclaim.addr;
  *size_out = g_reclaim.size;
  return 0;
}

// Accounting updates currently report 0 reclaimed bytes; actual reclamation is driven
// synchronously by explicit flush and resize calls.
int reclaim_update_accounting(uint64_t* bytes_reclaimed_out, uint64_t* timestamp_out) {
  ReclaimGuard g;
  if (!g_reclaim.addr) return 56;  // KERN_NOT_FOUND
  *bytes_reclaimed_out = 0;
  if (timestamp_out) *timestamp_out = commpage::absolute_time();
  return 0;
}

void before_fork() { g_lock.lock(); }

void after_fork() { g_lock.unlock(); }

void reset_reclaim_lock_after_fork() { new (&g_reclaim_lock) Lock(); }

void share_before_fork() { g_share_lock.lock(); }

void share_after_fork() { g_share_lock.unlock(); }

}  // namespace idroid::vm
