// SPDX-License-Identifier: GPL-3.0-or-later

// Cold-launch readahead and Darwin memory/file advice helpers.
//
// Translates Darwin madvise(MADV_NORMAL/RANDOM/SEQUENTIAL/WILLNEED) and
// fcntl(F_RDADVISE/F_SPECULATIVE_READ/F_RDAHEAD) to Linux asynchronous
// readahead, prefetches cold read-only resource files mapped during app launch,
// and drives background mincore()-filtered MADV_WILLNEED over a launching
// app's cold dyld shared-cache framework dependencies so UFS reads overlap
// with dyld/UIKit CPU initialization.
#pragma once

#include <sys/mman.h>
#include <time.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>

#include "macho.h"

namespace idroid::readahead {

inline constexpr uint64_t kMadvWillneedChunk = 1ULL << 20;      // 1 MiB (Linux bdi->io_pages)
inline constexpr uint64_t kMaxGuestMadvWillneed = 16ULL << 20;  // 16 MiB per guest hint
inline constexpr uint64_t kMaxExePrefetch = 24ULL << 20;        // 24 MiB non-exec exe segments
inline constexpr uint64_t kMinLaunchFilePrefetch = 64ULL << 10; // 64 KiB min file mmap
inline constexpr uint64_t kMaxLaunchFileSize = 32ULL << 20;     // skip >32 MiB data blobs
inline constexpr uint64_t kMaxSingleFilePrefetch = 8ULL << 20;  // 8 MiB max per mapped file
inline constexpr uint64_t kMaxLaunchFileBudget = 24ULL << 20;   // 24 MiB total launch file mmap
inline constexpr int64_t kLaunchWindowNs = 1500LL * 1000000LL;  // 1.5 s launch window

inline constexpr uint64_t kMaxCachePrefetchBytes = 24ULL << 20; // 24 MiB cold shared cache
inline constexpr uint64_t kMaxImageTextCold = 2ULL << 20;       // 2 MiB cold __TEXT per dylib
inline constexpr uint64_t kMaxImageDataCold = 2ULL << 20;       // 2 MiB cold __DATA* per dylib
inline constexpr uint64_t kMergeGapBytes = 16ULL << 10;         // coalesce <=16 KiB warm gaps
inline constexpr size_t kMaxPrefetchImages = 256;

inline int64_t monotonic_ns() {
  struct timespec ts {};
  clock_gettime(CLOCK_MONOTONIC_COARSE, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

// Darwin MADV_NORMAL (0), MADV_RANDOM (1), MADV_SEQUENTIAL (2), MADV_WILLNEED (3)
// match Linux's numeric constants. Other advices (MADV_FREE, MADV_ZERO, etc.) are
// handled separately.
inline bool darwin_madvise_to_linux(uint64_t darwin_advice, int* linux_advice) {
  switch (darwin_advice) {
    case 0:
      *linux_advice = MADV_NORMAL;
      return true;
    case 1:
      *linux_advice = MADV_RANDOM;
      return true;
    case 2:
      *linux_advice = MADV_SEQUENTIAL;
      return true;
    case 3:
      *linux_advice = MADV_WILLNEED;
      return true;
    default:
      return false;
  }
}

// Rounds [addr, addr + len) outward to host page boundaries while verifying no
// overflow and clamping strictly inside [lo_bound, hi_bound].
inline bool align_advice_range(uint64_t addr, uint64_t len, uint64_t page_size, uint64_t lo_bound,
                               uint64_t hi_bound, uint64_t* out_addr, uint64_t* out_len) {
  if (len == 0 || page_size == 0 || (page_size & (page_size - 1)) != 0) return false;
  if (addr < lo_bound || addr >= hi_bound || len > hi_bound - addr) return false;
  const uint64_t mask = page_size - 1;
  uint64_t start = addr & ~mask;
  if (start < lo_bound) start = lo_bound;
  const uint64_t end_raw = addr + len;
  uint64_t end = (end_raw > hi_bound - mask) ? (hi_bound & ~mask) : ((end_raw + mask) & ~mask);
  if (end > hi_bound) end = hi_bound & ~mask;
  if (end <= start) return false;
  *out_addr = start;
  *out_len = end - start;
  return true;
}

// Issues capped MADV_WILLNEED in <= 1 MiB chunks.
template <typename Fn>
inline uint64_t advise_willneed_chunked(uint64_t addr, uint64_t len, uint64_t cap, Fn&& advise_fn) {
  const uint64_t take = len < cap ? len : cap;
  for (uint64_t off = 0; off < take; off += kMadvWillneedChunk) {
    const uint64_t chunk = std::min(kMadvWillneedChunk, take - off);
    advise_fn(addr + off, chunk);
  }
  return take;
}

// Issues capped POSIX_FADV_WILLNEED over [offset, min(offset + len, file_size))
// in <= 1 MiB chunks. Linux's force_page_cache_ra() caps a single
// POSIX_FADV_WILLNEED call at max(bdi->io_pages, ra->ra_pages) (typically 1 MiB
// on Android UFS), silently dropping the rest of a multi-MiB hint.
template <typename Fn>
inline uint64_t advise_file_willneed_chunked(int64_t offset, int64_t len, int64_t file_size,
                                             uint64_t cap, Fn&& advise_fn) {
  if (offset < 0 || len <= 0 || file_size <= 0 || offset >= file_size || cap == 0) return 0;
  const uint64_t avail = static_cast<uint64_t>(file_size - offset);
  const uint64_t want = std::min(static_cast<uint64_t>(len), avail);
  return advise_willneed_chunked(static_cast<uint64_t>(offset), want, cap,
                                 std::forward<Fn>(advise_fn));
}

struct ColdRun {
  uint64_t off;
  uint64_t len;
  uint64_t cold_bytes;
};

// Scans a Linux mincore() residency vector (bit 0 == 1 means resident in page cache)
// and invokes `on_run(ColdRun)` for contiguous non-resident runs, coalescing resident
// gaps up to `merge_gap_bytes` so the block layer sees larger sequential reads. Stops
// once cumulative `cold_bytes` reaches `max_cold_bytes`. Zero heap allocations.
template <typename Fn>
inline uint64_t for_each_cold_run(const unsigned char* vec, size_t n_pages, size_t page_size,
                                  uint64_t max_cold_bytes, uint64_t merge_gap_bytes, Fn&& on_run) {
  if (!vec || n_pages == 0 || page_size == 0 || max_cold_bytes == 0) return 0;
  const size_t gap_pages = merge_gap_bytes / page_size;
  uint64_t total_cold = 0;
  size_t i = 0;
  while (i < n_pages && total_cold < max_cold_bytes) {
    while (i < n_pages && (vec[i] & 1u) != 0) ++i;
    if (i >= n_pages) break;
    const size_t run_start = i;
    size_t run_end = i;
    uint64_t run_cold = 0;
    while (i < n_pages && total_cold + run_cold < max_cold_bytes) {
      if ((vec[i] & 1u) == 0) {
        run_cold += page_size;
        ++i;
        run_end = i;
        continue;
      }
      // Look ahead across a small resident gap to coalesce adjacent cold pages.
      size_t g = i;
      while (g < n_pages && (vec[g] & 1u) != 0 && (g - i) <= gap_pages) ++g;
      if (g < n_pages && (vec[g] & 1u) == 0 && (g - i) <= gap_pages) {
        i = g;
      } else {
        break;
      }
    }
    if (run_end > run_start) {
      total_cold += run_cold;
      on_run(ColdRun{static_cast<uint64_t>(run_start) * page_size,
                     static_cast<uint64_t>(run_end - run_start) * page_size, run_cold});
    }
  }
  return total_cold;
}

inline uint64_t hash_path(std::string_view s) {
  uint64_t h = 1469598103934665603ull;
  for (char c : s) {
    h ^= static_cast<uint8_t>(c);
    h *= 1099511628211ull;
  }
  return h ? h : 1;
}

struct CacheImage {
  uint64_t hash;
  uint64_t mh_addr;
  uint32_t path_off;
};

// Looks up `path` in a hash-sorted CacheImage table whose path strings live at
// `cache_base + entry.path_off`. Returns the image's Mach-O header address or 0.
inline uint64_t find_cache_image(const CacheImage* table, size_t count, uint64_t cache_base,
                                 std::string_view path) {
  if (!table || count == 0 || !cache_base || path.empty()) return 0;
  const uint64_t h = hash_path(path);
  size_t lo = 0, hi = count;
  while (lo < hi) {
    const size_t mid = lo + (hi - lo) / 2;
    if (table[mid].hash < h) lo = mid + 1;
    else hi = mid;
  }
  while (lo < count && table[lo].hash == h) {
    const char* cand = reinterpret_cast<const char*>(cache_base + table[lo].path_off);
    if (std::string_view(cand) == path) return table[lo].mh_addr;
    ++lo;
  }
  return 0;
}

// Parses LC_LOAD_DYLIB / LC_REEXPORT_DYLIB (and optionally weak/upward dylibs)
// from a validated Mach-O load-command table, invoking `on_path(std::string_view)`.
template <typename Fn>
inline void parse_macho_dylib_loads(const uint8_t* cmds, uint32_t ncmds, uint32_t sizeofcmds,
                                    bool include_weak, Fn&& on_path) {
  if (!cmds || sizeofcmds == 0) return;
  constexpr uint32_t kLoadDylib = 0x0c;
  constexpr uint32_t kLoadWeakDylib = 0x80000018u;
  constexpr uint32_t kReexportDylib = 0x8000001fu;
  constexpr uint32_t kLoadUpwardDylib = 0x80000023u;
  constexpr uint32_t kDylibCmdSize = 24;  // sizeof(dylib_command)
  for (uint32_t i = 0, off = 0; i < ncmds; ++i) {
    uint32_t cmd = 0;
    const uint32_t size = macho::command_at(cmds, sizeofcmds, off, &cmd);
    if (!size) break;
    const bool match = cmd == kLoadDylib || cmd == kReexportDylib ||
                       (include_weak && (cmd == kLoadWeakDylib || cmd == kLoadUpwardDylib));
    if (match && size >= kDylibCmdSize) {
      uint32_t name_off = 0;
      __builtin_memcpy(&name_off, cmds + off + 8, sizeof name_off);
      if (name_off >= kDylibCmdSize && name_off < size) {
        const char* p = reinterpret_cast<const char*>(cmds + off + name_off);
        const size_t max_len = size - name_off;
        const size_t len = strnlen(p, max_len);
        if (len > 0 && len < max_len) on_path(std::string_view(p, len));
      }
    }
    off += size;
  }
}

struct CacheSegment {
  uint64_t vmaddr;
  uint64_t vmsize;
  uint32_t initprot;
  bool is_text;
  bool is_data;
};

// Parses __TEXT and __DATA* LC_SEGMENT_64 commands from a 64-bit Mach-O header
// buffer of `max_bytes` bytes.
template <typename Fn>
inline void parse_macho_cache_segments(const uint8_t* mh, size_t max_bytes, Fn&& on_seg) {
  if (!mh || max_bytes < macho::kHeaderSize) return;
  const macho::Header h = macho::parse_header(mh);
  if (h.magic != macho::kMagic64 || !macho::commands_in_file(h.sizeofcmds, max_bytes)) return;
  const uint8_t* cmds = mh + macho::kHeaderSize;
  constexpr uint32_t kSeg64 = 0x19;
  constexpr uint32_t kSeg64Size = 72;
  for (uint32_t i = 0, off = 0; i < h.ncmds; ++i) {
    uint32_t cmd = 0;
    const uint32_t size = macho::command_at(cmds, h.sizeofcmds, off, &cmd);
    if (!size) break;
    if (cmd == kSeg64 && size >= kSeg64Size) {
      const uint8_t* c = cmds + off;
      const char* segname = reinterpret_cast<const char*>(c + 8);
      uint64_t vmaddr = 0, vmsize = 0;
      uint32_t initprot = 0;
      __builtin_memcpy(&vmaddr, c + 24, sizeof vmaddr);
      __builtin_memcpy(&vmsize, c + 32, sizeof vmsize);
      __builtin_memcpy(&initprot, c + 60, sizeof initprot);
      if (vmsize > 0) {
        const bool is_text = strncmp(segname, "__TEXT", 16) == 0;
        const bool is_data = strncmp(segname, "__DATA_CONST", 16) == 0 ||
                             strncmp(segname, "__AUTH_CONST", 16) == 0 ||
                             strncmp(segname, "__DATA", 16) == 0;
        if (is_text || is_data) on_seg(CacheSegment{vmaddr, vmsize, initprot, is_text, is_data});
      }
    }
    off += size;
  }
}

// True for user-facing foreground .app bundles spawned as iOS apps, excluding
// extensions (.appex), framework helpers, background UI/widget services, and
// persistent system UI shells.
inline bool should_prefetch_app(const char* path, bool app) {
  if (!app || !path || !*path) return false;
  const std::string_view gp(path);
  if (gp.find(".app/") == std::string_view::npos || gp.find(".appex/") != std::string_view::npos)
    return false;
  if (gp.starts_with("/System/Library/CoreServices/") ||
      gp.starts_with("/System/Library/PrivateFrameworks/") ||
      gp.starts_with("/System/Library/Frameworks/"))
    return false;
  const size_t slash = gp.rfind('/');
  const std::string_view base = slash == std::string_view::npos ? gp : gp.substr(slash + 1);
  if (base.starts_with("WidgetRenderer_") || base.ends_with("UIService") ||
      base.ends_with("ViewService"))
    return false;
  static constexpr std::string_view kExcluded[] = {
      "SpringBoard", "PosterBoard", "InputUI", "Spotlight",
      "Carousel",    "PineBoard",   "SystemVoiceAssistant",
  };
  for (std::string_view name : kExcluded)
    if (base == name) return false;
  return true;
}

// Per-process launch-window budget for prefetching read-only resource files
// mapped via mmap() (e.g. Assets.car, fonts, ICU data, dylib __LINKEDIT).
struct LaunchFileWindow {
  std::atomic<int64_t> deadline_ns{0};
  std::atomic<uint64_t> remaining_bytes{0};

  void reset() {
    deadline_ns.store(0, std::memory_order_relaxed);
    remaining_bytes.store(0, std::memory_order_relaxed);
  }

  void begin(int64_t now_ns, uint64_t budget = kMaxLaunchFileBudget) {
    remaining_bytes.store(budget, std::memory_order_relaxed);
    deadline_ns.store(now_ns + kLaunchWindowNs, std::memory_order_release);
  }

  bool active(int64_t now_ns) const {
    const int64_t dl = deadline_ns.load(std::memory_order_acquire);
    return dl > 0 && now_ns < dl && remaining_bytes.load(std::memory_order_relaxed) > 0;
  }

  uint64_t claim(uint64_t file_bytes, int64_t now_ns) {
    if (file_bytes < kMinLaunchFilePrefetch || file_bytes > kMaxLaunchFileSize) return 0;
    const int64_t dl = deadline_ns.load(std::memory_order_acquire);
    if (dl <= 0) return 0;
    if (now_ns >= dl) {
      deadline_ns.store(0, std::memory_order_relaxed);
      return 0;
    }
    const uint64_t want = std::min(file_bytes, kMaxSingleFilePrefetch);
    uint64_t rem = remaining_bytes.load(std::memory_order_relaxed);
    while (rem > 0) {
      const uint64_t take = std::min(rem, want);
      if (remaining_bytes.compare_exchange_weak(rem, rem - take, std::memory_order_relaxed))
        return take;
    }
    return 0;
  }
};

inline LaunchFileWindow g_launch_file_window;

inline void reset_launch_window() { g_launch_file_window.reset(); }
inline void begin_launch_window() { g_launch_file_window.begin(monotonic_ns()); }
inline bool launch_file_prefetch_enabled() { return g_launch_file_window.active(monotonic_ns()); }
inline uint64_t claim_launch_file_prefetch(uint64_t file_bytes) {
  if (g_launch_file_window.deadline_ns.load(std::memory_order_relaxed) <= 0) return 0;
  return g_launch_file_window.claim(file_bytes, monotonic_ns());
}

}  // namespace idroid::readahead
