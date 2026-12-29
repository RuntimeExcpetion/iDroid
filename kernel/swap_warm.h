// SPDX-License-Identifier: GPL-3.0-or-later

// Self-process swapped-page warming for foreground resume: reads /proc/self/smaps to locate
// private VMAs (anonymous heaps and private file-backed CoW segments) with pages pushed to swap
// (e.g. by Android/OEM memory reclaimers such as HyperOS mimd), then uses /proc/self/pagemap
// (bit 62, PM_SWAP) to populate only the exact swapped pages via madvise(MADV_POPULATE_READ)
// (or, on Linux < 5.14 where MADV_POPULATE_READ returns EINVAL, via read-only process_vm_readv
// with /proc/self/mem fallback, neither of which delivers SIGSEGV on concurrent VMA changes),
// without faulting untouched holes in sparse arenas. MAP_SHARED mappings are excluded from the
// generic smaps/pagemap walk because Linux clears process PTEs when swapping shmem pages; for
// owned sparse memfds (such as gpu-host's /memfd:idroid-surfaces), warm_memfd_ranges() intersects
// caller-supplied live surface ranges with SEEK_DATA/SEEK_HOLE and mincore() so only allocated,
// non-resident (swapped) pages are populated without ever materializing sparse holes.
// Falls back safely to high-density private anonymous VMAs if /proc/self/pagemap is unreadable.
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <string>
#include <utility>
#include <vector>

namespace idroid::swap_warm {

// Linux 5.14+ MADV_POPULATE_READ: prefault readable pages synchronously without writing.
// Returns EINVAL on older kernels, and ENOMEM/EACCES (never SIGSEGV) if a VMA changes
// concurrently in another thread.
constexpr int kMadvPopulateRead = 22;

constexpr uint64_t kPmPresent = 1ULL << 63;
constexpr uint64_t kPmSwap = 1ULL << 62;

struct Vma {
  uint64_t lo = 0;
  uint64_t hi = 0;
  uint64_t size_kb = 0;
  uint64_t rss_kb = 0;
  uint64_t swap_kb = 0;
  bool readable = false;
  bool shared = false;
  bool file_backed = false;
  bool device = false;
  bool special = false;
  bool memfd = false;
};

struct Config {
  uint64_t min_vma_swap_kb = 64;             // ignore tiny swap residues
  uint64_t max_warm_bytes = 256ULL << 20;    // cap total swap-in per resume pass
  uint64_t max_chunk_bytes = 1ULL << 20;     // 1 MiB chunks: matches Linux bdi->io_pages WILLNEED cap and checks cancel frequently
  uint64_t fallback_max_vma_kb = 32ULL * 1024;  // never blindly populate huge sparse VMAs
  unsigned fallback_min_density_pct = 80;    // require >= 80% committed when pagemap is unavailable
  size_t page_size = 4096;
};

struct Stats {
  uint64_t vmas_scanned = 0;
  uint64_t ranges_advised = 0;
  uint64_t bytes_advised = 0;
  bool used_pagemap = false;
  bool cancelled = false;
  bool unsupported = false;
};

// Parse /proc/self/smaps text into candidate private VMAs sorted by swap_kb descending.
// Excludes unreadable mappings, MAP_SHARED mappings (including sparse /memfd:* arenas whose
// swapped shmem pages clear process PTEs so pagemap cannot distinguish them from sparse holes),
// device mappings (/dev/...), and kernel special mappings ([vvar], [vdso], [vsyscall]), as well
// as VMAs below min_vma_swap_kb.
inline std::vector<Vma> parse_smaps(const char* text, uint64_t min_vma_swap_kb = 64) {
  std::vector<Vma> out;
  if (!text) return out;
  Vma cur{};
  bool have_cur = false;

  auto flush = [&]() {
    if (!have_cur) return;
    if (cur.readable && !cur.shared && !cur.device && !cur.special && cur.hi > cur.lo &&
        cur.swap_kb >= min_vma_swap_kb) {
      out.push_back(cur);
    }
    have_cur = false;
  };

  const char* p = text;
  while (*p) {
    const char* eol = strchr(p, '\n');
    const size_t len = eol ? static_cast<size_t>(eol - p) : strlen(p);
    // VMA header lines start with hex address followed by '-'.
    bool is_header = false;
    if (len > 10 && ((p[0] >= '0' && p[0] <= '9') || (p[0] >= 'a' && p[0] <= 'f'))) {
      const char* dash = static_cast<const char*>(memchr(p, '-', std::min<size_t>(len, 20)));
      if (dash && dash > p) is_header = true;
    }
    if (is_header) {
      flush();
      cur = {};
      char* end = nullptr;
      uint64_t lo = strtoull(p, &end, 16);
      if (end && *end == '-') {
        uint64_t hi = strtoull(end + 1, &end, 16);
        while (end && *end == ' ') ++end;
        if (end && static_cast<size_t>(end - p) + 4 <= len && hi > lo) {
          cur.lo = lo;
          cur.hi = hi;
          cur.readable = (end[0] == 'r');
          cur.shared = (end[3] == 's');
          // Skip perms, offset, dev, inode to locate optional pathname.
          const char* s = end + 4;
          const char* line_end = p + len;
          for (int field = 0; field < 3 && s < line_end; ++field) {
            while (s < line_end && (*s == ' ' || *s == '\t')) ++s;
            while (s < line_end && *s != ' ' && *s != '\t') ++s;
          }
          while (s < line_end && (*s == ' ' || *s == '\t')) ++s;
          const size_t path_len = s < line_end ? static_cast<size_t>(line_end - s) : 0;
          if (path_len > 0) {
            if (path_len >= 5 && memcmp(s, "/dev/", 5) == 0) {
              cur.device = true;
            } else if (path_len >= 7 && memcmp(s, "/memfd:", 7) == 0) {
              cur.file_backed = false;  // shmem-backed; sparse, needs pagemap to avoid zero-alloc
              cur.memfd = true;
            } else if (s[0] == '/') {
              cur.file_backed = true;
            } else if ((path_len >= 6 && memcmp(s, "[vvar]", 6) == 0) ||
                       (path_len >= 6 && memcmp(s, "[vdso]", 6) == 0) ||
                       (path_len >= 10 && memcmp(s, "[vsyscall]", 10) == 0) ||
                       (path_len >= 9 && memcmp(s, "[uprobes]", 9) == 0)) {
              cur.special = true;
            }
          }
          have_cur = true;
        }
      }
    } else if (have_cur) {
      auto parse_kb = [&](const char* prefix, size_t plen, uint64_t* dst) {
        if (len > plen && memcmp(p, prefix, plen) == 0) {
          const char* q = p + plen;
          while (q < p + len && (*q == ' ' || *q == '\t')) ++q;
          *dst = strtoull(q, nullptr, 10);
        }
      };
      parse_kb("Size:", 5, &cur.size_kb);
      parse_kb("Rss:", 4, &cur.rss_kb);
      parse_kb("Swap:", 5, &cur.swap_kb);
    }
    if (!eol) break;
    p = eol + 1;
  }
  flush();

  std::sort(out.begin(), out.end(), [](const Vma& a, const Vma& b) {
    if (a.swap_kb != b.swap_kb) return a.swap_kb > b.swap_kb;
    return a.lo < b.lo;
  });
  return out;
}

// Coalesce contiguous swapped-out (PM_SWAP && !PM_PRESENT) pages from a chunk of pagemap entries
// starting at `chunk_va` into byte ranges [lo, hi), split so no single range exceeds max_chunk.
inline void collect_swap_runs(uint64_t chunk_va, const uint64_t* entries, size_t count,
                              size_t page_size, uint64_t max_chunk,
                              std::vector<std::pair<uint64_t, uint64_t>>* runs) {
  if (!entries || !count || !page_size || !runs) return;
  const uint64_t cap = max_chunk >= page_size ? max_chunk : page_size;
  uint64_t run_lo = 0;
  uint64_t run_hi = 0;
  for (size_t i = 0; i < count; ++i) {
    const uint64_t e = entries[i];
    const bool swapped = (e & kPmSwap) != 0 && (e & kPmPresent) == 0;
    const uint64_t va = chunk_va + static_cast<uint64_t>(i) * page_size;
    if (swapped) {
      if (run_hi == va && (run_hi - run_lo) + page_size <= cap) {
        run_hi = va + page_size;
      } else {
        if (run_hi > run_lo) runs->emplace_back(run_lo, run_hi);
        run_lo = va;
        run_hi = va + page_size;
      }
    } else if (run_hi > run_lo) {
      runs->emplace_back(run_lo, run_hi);
      run_lo = run_hi = 0;
    }
  }
  if (run_hi > run_lo) runs->emplace_back(run_lo, run_hi);
}

// Whether a VMA is safe to populate in the fallback path (when /proc/self/pagemap is unreadable):
// only dense private anonymous VMAs of bounded size, never sparse memfds or huge arenas.
inline bool fallback_eligible(const Vma& v, const Config& cfg) {
  if (!v.readable || v.device || v.special || v.shared || v.file_backed || v.memfd) return false;
  if (v.size_kb == 0 || v.size_kb > cfg.fallback_max_vma_kb) return false;
  if (v.swap_kb < cfg.min_vma_swap_kb) return false;
  const uint64_t used_kb = v.rss_kb + v.swap_kb;
  return used_kb * 100ULL >= v.size_kb * cfg.fallback_min_density_pct;
}

struct Seams {
  std::string (*read_smaps)() = nullptr;
  // Returns number of pagemap entries read starting at page index `va / page_size`,
  // or -1 if pagemap is unavailable (triggers safe fallback).
  ssize_t (*read_pagemap)(uint64_t va, uint64_t* out, size_t count, size_t page_size, void* ctx) = nullptr;
  int (*advise)(uint64_t lo, uint64_t len, int advice, void* ctx) = nullptr;
  // Fallback page-population seam used when MADV_POPULATE_READ returns EINVAL (Linux < 5.14).
  // Returns bytes populated (>= 0; 0 if range was concurrently unmapped), or -1 if unsupported.
  int64_t (*populate_read)(uint64_t lo, uint64_t len, size_t page_size, void* ctx) = nullptr;
  void (*yield_fn)(void* ctx) = nullptr;
  void* ctx = nullptr;
};

inline std::string sys_read_smaps() {
  int fd = open("/proc/self/smaps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return {};
  std::string out;
  char buf[16384];
  for (;;) {
    ssize_t n = read(fd, buf, sizeof buf);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n == 0) break;
    out.append(buf, static_cast<size_t>(n));
    if (out.size() > (16ULL << 20)) break;  // safety bound
  }
  close(fd);
  return out;
}

inline int sys_advise(uint64_t lo, uint64_t len, int advice, void*) {
  return madvise(reinterpret_cast<void*>(lo), static_cast<size_t>(len), advice);
}

inline void sys_yield(void*) { sched_yield(); }

struct SysPopulateState {
  int mem_fd = -1;
  bool vm_readv_blocked = false;
  bool proc_mem_blocked = false;
  ~SysPopulateState() {
    if (mem_fd >= 0) close(mem_fd);
  }
};

// Safe Linux < 5.14 read-only prefault helper using batched process_vm_readv(self) (1 byte per
// page, up to 64 pages per syscall) so swapped pages fault in without ever delivering SIGSEGV on
// concurrent munmap/mprotect. If process_vm_readv is disallowed (ENOSYS/EPERM/EACCES), falls back
// to pread on /proc/self/mem (or `backing_fd` when >= 0 for an owned memfd).
inline int64_t sys_populate_read_impl(uint64_t lo, uint64_t len, size_t page_size,
                                      SysPopulateState* state, int backing_fd, uint64_t base) {
  if (!len || !page_size || !state) return 0;
  const uint64_t end = lo + len;
  if (end < lo) return 0;

  if (!state->vm_readv_blocked) {
    constexpr size_t kIovBatch = 64;
    uint8_t scratch[kIovBatch];
    struct iovec remote[kIovBatch];
    const pid_t self = getpid();
    uint64_t populated = 0;
    uint64_t at = lo;
    while (at < end) {
      const uint64_t rem_pages = (end - at) / page_size;
      if (!rem_pages) break;
      const size_t n = static_cast<size_t>(std::min<uint64_t>(rem_pages, kIovBatch));
      for (size_t i = 0; i < n; ++i) {
        remote[i].iov_base = reinterpret_cast<void*>(at + static_cast<uint64_t>(i) * page_size);
        remote[i].iov_len = 1;
      }
      struct iovec local = {scratch, n};
      errno = 0;
      const ssize_t r = process_vm_readv(self, &local, 1, remote, static_cast<unsigned long>(n), 0);
      if (r > 0) {
        const uint64_t got = static_cast<uint64_t>(r);
        populated += got * page_size;
        if (got == n) {
          at += got * page_size;
        } else {
          // Stopped at an unreadable/unmapped page at index `got`; skip that page and continue.
          at += (got + 1) * page_size;
        }
      } else if (r == 0) {
        at += page_size;
      } else if (errno == EINTR) {
        continue;
      } else if (errno == EFAULT) {
        // First page in batch raced with munmap/mprotect; skip it safely.
        at += page_size;
      } else if (errno == ENOSYS || errno == EPERM || errno == EACCES) {
        state->vm_readv_blocked = true;
        break;
      } else {
        return static_cast<int64_t>(populated);
      }
    }
    if (!state->vm_readv_blocked) return static_cast<int64_t>(populated);
  }

  // Secondary fallback when process_vm_readv is blocked by seccomp: pread on backing_fd (memfd)
  // or /proc/self/mem (returns EIO on unmapped pages without delivering SIGSEGV).
  int read_fd = backing_fd;
  uint64_t off_base = backing_fd >= 0 ? base : 0;
  if (read_fd < 0) {
    if (state->proc_mem_blocked) {
      errno = EACCES;
      return -1;
    }
    if (state->mem_fd < 0) {
      state->mem_fd = open("/proc/self/mem", O_RDONLY | O_CLOEXEC);
      if (state->mem_fd < 0) {
        state->proc_mem_blocked = true;
        return -1;
      }
    }
    read_fd = state->mem_fd;
  }

  uint64_t populated = 0;
  for (uint64_t at = lo; at < end; at += page_size) {
    if (at < off_base) break;
    const uint64_t off = at - off_base;
    if (off > static_cast<uint64_t>(INT64_MAX)) break;
    uint8_t b = 0;
    for (;;) {
      const ssize_t n = pread(read_fd, &b, 1, static_cast<off_t>(off));
      if (n == 1) {
        populated += page_size;
        break;
      }
      if (n < 0 && errno == EINTR) continue;
      break;  // EIO/EFAULT or EOF: page concurrently unmapped/truncated, skip safely
    }
  }
  return static_cast<int64_t>(populated);
}

inline int64_t sys_populate_read(uint64_t lo, uint64_t len, size_t page_size, void* raw) {
  return sys_populate_read_impl(lo, len, page_size, static_cast<SysPopulateState*>(raw), -1, 0);
}

inline int64_t sys_populate_read_memfd(int fd, uint64_t base, uint64_t lo, uint64_t len,
                                       size_t page_size, void* raw) {
  return sys_populate_read_impl(lo, len, page_size, static_cast<SysPopulateState*>(raw), fd, base);
}

struct SysPagemap {
  int fd = -1;
  ~SysPagemap() {
    if (fd >= 0) close(fd);
  }
};

inline ssize_t sys_read_pagemap(uint64_t va, uint64_t* out, size_t count, size_t page_size,
                                void* raw) {
  auto* pm = static_cast<SysPagemap*>(raw);
  if (!pm || pm->fd < 0 || !page_size) return -1;
  const uint64_t page_idx = va / page_size;
  if (page_idx > (static_cast<uint64_t>(INT64_MAX) / sizeof(uint64_t))) return -1;
  const off_t off = static_cast<off_t>(page_idx * sizeof(uint64_t));
  const size_t want = count * sizeof(uint64_t);
  size_t done = 0;
  auto* dst = reinterpret_cast<uint8_t*>(out);
  while (done < want) {
    ssize_t n = pread(pm->fd, dst + done, want - done, off + static_cast<off_t>(done));
    if (n < 0) {
      if (errno == EINTR) continue;
      return done > 0 ? static_cast<ssize_t>(done / sizeof(uint64_t)) : -1;
    }
    if (n == 0) break;
    done += static_cast<size_t>(n);
  }
  return static_cast<ssize_t>(done / sizeof(uint64_t));
}

// Run one bounded swap-warming pass using provided seams (or system defaults).
inline Stats warm_swapped_pages(const Config& cfg, const std::atomic<bool>* cancel,
                                const Seams& seams) {
  Stats stats{};
  const size_t page_size = cfg.page_size ? cfg.page_size : 4096;
  const uint64_t max_chunk = std::max<uint64_t>(cfg.max_chunk_bytes, page_size);

  if (cancel && cancel->load(std::memory_order_relaxed)) {
    stats.cancelled = true;
    return stats;
  }

  const std::string smaps = seams.read_smaps ? seams.read_smaps() : sys_read_smaps();
  if (smaps.empty()) return stats;
  const std::vector<Vma> vmas = parse_smaps(smaps.c_str(), cfg.min_vma_swap_kb);
  if (vmas.empty()) return stats;

  auto advise_fn = seams.advise ? seams.advise : sys_advise;
  auto yield_fn = seams.yield_fn ? seams.yield_fn : sys_yield;
  SysPopulateState sys_pop;
  auto populate_fn = seams.populate_read;
  void* pop_ctx = seams.ctx;
  if (!populate_fn && !seams.advise) {
    populate_fn = sys_populate_read;
    pop_ctx = &sys_pop;
  }
  bool use_read_fallback = false;

  SysPagemap sys_pm;
  auto pm_fn = seams.read_pagemap;
  void* pm_ctx = seams.ctx;
  if (!pm_fn) {
    sys_pm.fd = open("/proc/self/pagemap", O_RDONLY | O_CLOEXEC);
    if (sys_pm.fd >= 0) {
      pm_fn = sys_read_pagemap;
      pm_ctx = &sys_pm;
    }
  }

  constexpr size_t kBatchPages = 512;  // 2 MiB per pagemap read at 4 KiB pages
  std::vector<uint64_t> entries(kBatchPages);
  std::vector<std::pair<uint64_t, uint64_t>> runs;
  bool pagemap_ok = (pm_fn != nullptr);

  auto apply_range = [&](uint64_t lo, uint64_t hi, int advice) -> bool {
    if (hi <= lo) return true;
    uint64_t len = hi - lo;
    if (stats.bytes_advised >= cfg.max_warm_bytes) return false;
    if (len > cfg.max_warm_bytes - stats.bytes_advised) {
      len = ((cfg.max_warm_bytes - stats.bytes_advised) / page_size) * page_size;
      if (!len) return false;
    }
    if (advice == kMadvPopulateRead && use_read_fallback) {
      errno = 0;
      const int64_t got = populate_fn(lo, len, page_size, pop_ctx);
      if (got < 0) {
        stats.unsupported = true;
        return false;
      }
      if (got > 0) {
        stats.bytes_advised += static_cast<uint64_t>(got);
        ++stats.ranges_advised;
      }
      if (yield_fn) yield_fn(seams.ctx);
      return stats.bytes_advised < cfg.max_warm_bytes;
    }
    errno = 0;
    const int rc = advise_fn(lo, len, advice, seams.ctx);
    if (rc == 0) {
      stats.bytes_advised += len;
      ++stats.ranges_advised;
    } else if (advice == kMadvPopulateRead && errno == EINVAL) {
      if (!populate_fn) {
        stats.unsupported = true;
        return false;
      }
      use_read_fallback = true;
      errno = 0;
      const int64_t got = populate_fn(lo, len, page_size, pop_ctx);
      if (got < 0) {
        stats.unsupported = true;
        return false;
      }
      if (got > 0) {
        stats.bytes_advised += static_cast<uint64_t>(got);
        ++stats.ranges_advised;
      }
    }
    if (yield_fn) yield_fn(seams.ctx);
    return stats.bytes_advised < cfg.max_warm_bytes;
  };

  for (const Vma& v : vmas) {
    if (cancel && cancel->load(std::memory_order_relaxed)) {
      stats.cancelled = true;
      break;
    }
    if (stats.bytes_advised >= cfg.max_warm_bytes || stats.unsupported) break;
    if (v.shared) continue;  // shared/shmem PTEs are cleared on swap; pagemap cannot locate them
    ++stats.vmas_scanned;

    // Both private anonymous mappings and MAP_PRIVATE file-backed mappings (shared cache, Mach-O,
    // .so) hold per-process swap PTEs for their swapped anonymous/CoW pages. Inspect pagemap so
    // only the actual swapped pages are populated via MADV_POPULATE_READ (Linux file readahead
    // via MADV_WILLNEED does not restore private CoW swapped pages and would spend the budget on
    // large clean file ranges).
    if (pagemap_ok) {
      bool vma_pagemap_failed = false;
      for (uint64_t at = v.lo; at < v.hi;) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
          stats.cancelled = true;
          break;
        }
        const uint64_t rem_pages = (v.hi - at) / page_size;
        const size_t want = static_cast<size_t>(std::min<uint64_t>(rem_pages, kBatchPages));
        if (!want) break;
        const ssize_t got = pm_fn(at, entries.data(), want, page_size, pm_ctx);
        if (got < 0) {
          pagemap_ok = false;
          vma_pagemap_failed = true;
          break;
        }
        stats.used_pagemap = true;
        if (got == 0) break;
        runs.clear();
        collect_swap_runs(at, entries.data(), static_cast<size_t>(got), page_size, max_chunk, &runs);
        for (const auto& [rlo, rhi] : runs) {
          if (cancel && cancel->load(std::memory_order_relaxed)) {
            stats.cancelled = true;
            break;
          }
          if (!apply_range(rlo, rhi, kMadvPopulateRead)) break;
        }
        if (stats.cancelled || stats.unsupported || stats.bytes_advised >= cfg.max_warm_bytes) break;
        at += static_cast<uint64_t>(got) * page_size;
      }
      if (!vma_pagemap_failed) continue;
    }

    // Fallback when /proc/self/pagemap is unavailable: only populate small, high-density private
    // anonymous VMAs so sparse regions (e.g. 1 GiB memfds) never get zero-filled.
    if (fallback_eligible(v, cfg)) {
      for (uint64_t at = v.lo; at < v.hi; at += max_chunk) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
          stats.cancelled = true;
          break;
        }
        const uint64_t end = std::min(v.hi, at + max_chunk);
        if (!apply_range(at, end, kMadvPopulateRead)) break;
      }
    }
  }

  return stats;
}

inline Stats warm_swapped_pages(const Config& cfg = {}, const std::atomic<bool>* cancel = nullptr) {
  Seams defaults{};
  Config c = cfg;
  const long ps = sysconf(_SC_PAGESIZE);
  if (ps > 0) c.page_size = static_cast<size_t>(ps);
  return warm_swapped_pages(c, cancel, defaults);
}

struct MemfdRange {
  uint64_t offset = 0;
  uint64_t length = 0;
  uint32_t id = 0;
  uint64_t serial = 0;
};

struct MemfdSeams {
  // Returns next allocated data offset >= off in fd, or -1 (errno == ENXIO when none).
  int64_t (*seek_data)(int fd, uint64_t off, void* ctx) = nullptr;
  // Returns next hole offset >= off in fd, or -1 on error.
  int64_t (*seek_hole)(int fd, uint64_t off, void* ctx) = nullptr;
  // Fills vec (1 byte/page, bit 0 = resident) for [addr, addr + len). Returns 0 on success.
  int (*mincore_fn)(uint64_t addr, uint64_t len, uint8_t* vec, void* ctx) = nullptr;
  int (*advise)(uint64_t lo, uint64_t len, int advice, void* ctx) = nullptr;
  // Fallback page-population seam used when MADV_POPULATE_READ returns EINVAL (Linux < 5.14).
  int64_t (*populate_read)(int fd, uint64_t base, uint64_t lo, uint64_t len, size_t page_size,
                           void* ctx) = nullptr;
  void (*yield_fn)(void* ctx) = nullptr;
  // Optional lifetime pin around each range so retirement/hole-punching waits until scanning
  // and population of that range finish. Returning false skips the already-retiring range.
  bool (*pin_range)(const MemfdRange& range, void* ctx) = nullptr;
  void (*unpin_range)(const MemfdRange& range, void* ctx) = nullptr;
  void* ctx = nullptr;
};

inline int64_t sys_seek_data(int fd, uint64_t off, void*) {
#ifdef SEEK_DATA
  if (fd < 0 || off > static_cast<uint64_t>(INT64_MAX)) {
    errno = EINVAL;
    return -1;
  }
  return static_cast<int64_t>(lseek(fd, static_cast<off_t>(off), SEEK_DATA));
#else
  (void)fd;
  (void)off;
  errno = EINVAL;
  return -1;
#endif
}

inline int64_t sys_seek_hole(int fd, uint64_t off, void*) {
#ifdef SEEK_HOLE
  if (fd < 0 || off > static_cast<uint64_t>(INT64_MAX)) {
    errno = EINVAL;
    return -1;
  }
  return static_cast<int64_t>(lseek(fd, static_cast<off_t>(off), SEEK_HOLE));
#else
  (void)fd;
  (void)off;
  errno = EINVAL;
  return -1;
#endif
}

inline int sys_mincore(uint64_t addr, uint64_t len, uint8_t* vec, void*) {
  return mincore(reinterpret_cast<void*>(addr), static_cast<size_t>(len), vec);
}

// Coalesce contiguous non-resident pages ((vec[i] & 1) == 0) starting at `chunk_va` into byte
// ranges [lo, hi), split so no single range exceeds max_chunk.
inline void collect_nonresident_runs(uint64_t chunk_va, const uint8_t* vec, size_t count,
                                     size_t page_size, uint64_t max_chunk,
                                     std::vector<std::pair<uint64_t, uint64_t>>* runs) {
  if (!vec || !count || !page_size || !runs) return;
  const uint64_t cap = max_chunk >= page_size ? max_chunk : page_size;
  uint64_t run_lo = 0;
  uint64_t run_hi = 0;
  for (size_t i = 0; i < count; ++i) {
    const bool non_resident = (vec[i] & 1u) == 0;
    const uint64_t va = chunk_va + static_cast<uint64_t>(i) * page_size;
    if (non_resident) {
      if (run_hi == va && (run_hi - run_lo) + page_size <= cap) {
        run_hi = va + page_size;
      } else {
        if (run_hi > run_lo) runs->emplace_back(run_lo, run_hi);
        run_lo = va;
        run_hi = va + page_size;
      }
    } else if (run_hi > run_lo) {
      runs->emplace_back(run_lo, run_hi);
      run_lo = run_hi = 0;
    }
  }
  if (run_hi > run_lo) runs->emplace_back(run_lo, run_hi);
}

// Warm swapped-out pages inside explicit live ranges of an owned shared memfd without
// materializing unallocated sparse holes:
// 1. SEEK_DATA / SEEK_HOLE walks the shmem xarray to find strictly allocated spans (present or
//    swapped), skipping sparse and punched holes even when process PTEs have been cleared.
// 2. mincore() filters out pages already resident in RAM, leaving only swapped-out pages.
// 3. madvise(MADV_POPULATE_READ) populates only those exact swapped-out runs in bounded chunks.
inline Stats warm_memfd_ranges(int fd, uint64_t base, uint64_t mapping_size,
                               const std::vector<MemfdRange>& ranges, const Config& cfg,
                               const std::atomic<bool>* cancel, const MemfdSeams& seams) {
  Stats stats{};
  const size_t page_size = cfg.page_size ? cfg.page_size : 4096;
  const uint64_t max_chunk = std::max<uint64_t>(cfg.max_chunk_bytes, page_size);
  if (!base || !mapping_size || ranges.empty() || cfg.max_warm_bytes == 0) return stats;
  if (cancel && cancel->load(std::memory_order_relaxed)) {
    stats.cancelled = true;
    return stats;
  }

  auto seek_data_fn = seams.seek_data ? seams.seek_data : sys_seek_data;
  auto seek_hole_fn = seams.seek_hole ? seams.seek_hole : sys_seek_hole;
  auto mincore_fn = seams.mincore_fn ? seams.mincore_fn : sys_mincore;
  auto advise_fn = seams.advise ? seams.advise : sys_advise;
  auto yield_fn = seams.yield_fn ? seams.yield_fn : sys_yield;
  SysPopulateState sys_pop;
  auto populate_fn = seams.populate_read;
  void* pop_ctx = seams.ctx;
  if (!populate_fn && !seams.advise) {
    populate_fn = sys_populate_read_memfd;
    pop_ctx = &sys_pop;
  }
  bool use_read_fallback = false;

  constexpr size_t kBatchPages = 512;  // 2 MiB per mincore batch at 4 KiB pages
  std::vector<uint8_t> vec(kBatchPages);
  std::vector<std::pair<uint64_t, uint64_t>> runs;

  for (const MemfdRange& r : ranges) {
    if (cancel && cancel->load(std::memory_order_relaxed)) {
      stats.cancelled = true;
      break;
    }
    if (stats.bytes_advised >= cfg.max_warm_bytes || stats.unsupported) break;
    if (!r.length || r.offset >= mapping_size) continue;
    const uint64_t clamped_len = std::min<uint64_t>(r.length, mapping_size - r.offset);
    const uint64_t lo = (r.offset / page_size) * page_size;
    const uint64_t raw_hi = r.offset + clamped_len;
    uint64_t hi = ((raw_hi + page_size - 1) / page_size) * page_size;
    if (hi > mapping_size) hi = (mapping_size / page_size) * page_size;
    if (hi <= lo) continue;
    if (seams.pin_range && !seams.pin_range(r, seams.ctx)) continue;
    struct UnpinGuard {
      void (*fn)(const MemfdRange&, void*);
      const MemfdRange& range;
      void* ctx;
      ~UnpinGuard() {
        if (fn) fn(range, ctx);
      }
    } unpin_guard{seams.unpin_range, r, seams.ctx};
    ++stats.vmas_scanned;

    uint64_t cursor = lo;
    while (cursor < hi) {
      if (cancel && cancel->load(std::memory_order_relaxed)) {
        stats.cancelled = true;
        break;
      }
      if (stats.bytes_advised >= cfg.max_warm_bytes || stats.unsupported) break;
      errno = 0;
      const int64_t data_at = seek_data_fn(fd, cursor, seams.ctx);
      if (data_at < 0) {
        if (errno != ENXIO) stats.unsupported = true;
        break;
      }
      uint64_t dlo = (static_cast<uint64_t>(data_at) / page_size) * page_size;
      if (dlo < cursor) dlo = cursor;
      if (dlo >= hi) break;

      errno = 0;
      const int64_t hole_at = seek_hole_fn(fd, dlo, seams.ctx);
      if (hole_at < 0) {
        stats.unsupported = true;
        break;
      }
      uint64_t dhi = std::min<uint64_t>(hi, static_cast<uint64_t>(hole_at));
      dhi = ((dhi + page_size - 1) / page_size) * page_size;
      if (dhi > hi) dhi = hi;
      if (dhi <= dlo) {
        cursor = dlo + page_size;
        continue;
      }

      for (uint64_t at = dlo; at < dhi;) {
        if (cancel && cancel->load(std::memory_order_relaxed)) {
          stats.cancelled = true;
          break;
        }
        if (stats.bytes_advised >= cfg.max_warm_bytes || stats.unsupported) break;
        const uint64_t rem_pages = (dhi - at) / page_size;
        const size_t want = static_cast<size_t>(std::min<uint64_t>(rem_pages, kBatchPages));
        if (!want) break;
        const uint64_t batch_bytes = static_cast<uint64_t>(want) * page_size;
        if (mincore_fn(base + at, batch_bytes, vec.data(), seams.ctx) != 0) {
          // Never populate without confirming non-resident pages via mincore.
          break;
        }
        runs.clear();
        collect_nonresident_runs(base + at, vec.data(), want, page_size, max_chunk, &runs);
        for (const auto& [rlo, rhi] : runs) {
          if (cancel && cancel->load(std::memory_order_relaxed)) {
            stats.cancelled = true;
            break;
          }
          if (stats.bytes_advised >= cfg.max_warm_bytes) break;
          uint64_t len = rhi - rlo;
          if (len > cfg.max_warm_bytes - stats.bytes_advised) {
            len = ((cfg.max_warm_bytes - stats.bytes_advised) / page_size) * page_size;
            if (!len) break;
          }
          if (use_read_fallback) {
            errno = 0;
            const int64_t got = populate_fn(fd, base, rlo, len, page_size, pop_ctx);
            if (got < 0) {
              stats.unsupported = true;
              break;
            }
            if (got > 0) {
              stats.bytes_advised += static_cast<uint64_t>(got);
              ++stats.ranges_advised;
            }
          } else {
            errno = 0;
            const int rc = advise_fn(rlo, len, kMadvPopulateRead, seams.ctx);
            if (rc == 0) {
              stats.bytes_advised += len;
              ++stats.ranges_advised;
            } else if (errno == EINVAL) {
              if (!populate_fn) {
                stats.unsupported = true;
                break;
              }
              use_read_fallback = true;
              errno = 0;
              const int64_t got = populate_fn(fd, base, rlo, len, page_size, pop_ctx);
              if (got < 0) {
                stats.unsupported = true;
                break;
              }
              if (got > 0) {
                stats.bytes_advised += static_cast<uint64_t>(got);
                ++stats.ranges_advised;
              }
            }
          }
          if (yield_fn) yield_fn(seams.ctx);
        }
        at += batch_bytes;
      }
      cursor = dhi;
    }
  }
  return stats;
}

inline Stats warm_memfd_ranges(int fd, uint64_t base, uint64_t mapping_size,
                               const std::vector<MemfdRange>& ranges,
                               const Config& cfg = {}, const std::atomic<bool>* cancel = nullptr,
                               bool (*pin_range)(const MemfdRange&, void*) = nullptr,
                               void (*unpin_range)(const MemfdRange&, void*) = nullptr,
                               void* pin_ctx = nullptr) {
  MemfdSeams defaults{};
  defaults.pin_range = pin_range;
  defaults.unpin_range = unpin_range;
  defaults.ctx = pin_ctx;
  Config c = cfg;
  const long ps = sysconf(_SC_PAGESIZE);
  if (ps > 0) c.page_size = static_cast<size_t>(ps);
  return warm_memfd_ranges(fd, base, mapping_size, ranges, c, cancel, defaults);
}

}  // namespace idroid::swap_warm
