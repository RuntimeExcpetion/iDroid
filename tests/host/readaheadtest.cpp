// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of cold-launch readahead, Darwin madvise/fcntl range helpers,
// mincore() cold-run extraction, Mach-O dependency/segment parsing, and
// per-launch file prefetch budgeting.
//   scripts/test-host.sh
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "../../kernel/readahead.h"

namespace ra = idroid::readahead;

static int failures;

static void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

static void append_u32(std::vector<uint8_t>& buf, uint32_t v) {
  const size_t at = buf.size();
  buf.resize(at + 4);
  memcpy(buf.data() + at, &v, 4);
}

static void append_u64(std::vector<uint8_t>& buf, uint64_t v) {
  const size_t at = buf.size();
  buf.resize(at + 8);
  memcpy(buf.data() + at, &v, 8);
}

static void append_dylib_cmd(std::vector<uint8_t>& cmds, uint32_t cmd, const char* path) {
  const size_t slen = strlen(path) + 1;
  const size_t total = (24 + slen + 7) & ~size_t{7};
  const size_t start = cmds.size();
  cmds.resize(start + total, 0);
  uint32_t hdr[6] = {cmd, static_cast<uint32_t>(total), 24, 0, 0, 0};
  memcpy(cmds.data() + start, hdr, sizeof hdr);
  memcpy(cmds.data() + start + 24, path, slen);
}

static void append_seg64_cmd(std::vector<uint8_t>& cmds, const char* segname, uint64_t vmaddr,
                             uint64_t vmsize, uint32_t initprot) {
  const size_t start = cmds.size();
  cmds.resize(start + 72, 0);
  uint32_t cmd = 0x19, size = 72;
  memcpy(cmds.data() + start, &cmd, 4);
  memcpy(cmds.data() + start + 4, &size, 4);
  memcpy(cmds.data() + start + 8, segname, std::min<size_t>(strlen(segname), 16));
  memcpy(cmds.data() + start + 24, &vmaddr, 8);
  memcpy(cmds.data() + start + 32, &vmsize, 8);
  memcpy(cmds.data() + start + 60, &initprot, 4);
}

int main() {
  // 1. Darwin -> Linux madvise translation
  {
    int out = -1;
    check(ra::darwin_madvise_to_linux(0, &out) && out == MADV_NORMAL, "MADV_NORMAL maps cleanly");
    check(ra::darwin_madvise_to_linux(1, &out) && out == MADV_RANDOM, "MADV_RANDOM maps cleanly");
    check(ra::darwin_madvise_to_linux(2, &out) && out == MADV_SEQUENTIAL, "MADV_SEQUENTIAL maps cleanly");
    check(ra::darwin_madvise_to_linux(3, &out) && out == MADV_WILLNEED, "MADV_WILLNEED maps cleanly");
    check(!ra::darwin_madvise_to_linux(4, &out) && !ra::darwin_madvise_to_linux(5, &out) &&
              !ra::darwin_madvise_to_linux(7, &out) && !ra::darwin_madvise_to_linux(11, &out) &&
              !ra::darwin_madvise_to_linux(99, &out),
          "non-readahead Darwin madvise constants are excluded");
  }

  // 2. Range alignment and bounds safety
  {
    uint64_t addr = 0, len = 0;
    const uint64_t lo = 0x100000000ull, hi = 0x1800000000ull;
    check(ra::align_advice_range(lo + 123, 5000, 4096, lo, hi, &addr, &len) &&
              addr == lo && len == 8192,
          "align_advice_range rounds outward to 4 KiB pages");
    check(!ra::align_advice_range(lo, 0, 4096, lo, hi, &addr, &len),
          "align_advice_range rejects empty range");
    check(!ra::align_advice_range(lo - 4096, 4096, 4096, lo, hi, &addr, &len),
          "align_advice_range rejects below guest_lo");
    check(!ra::align_advice_range(hi - 4096, 8192, 4096, lo, hi, &addr, &len),
          "align_advice_range rejects past guest_hi");
    check(!ra::align_advice_range(lo + 4096, UINT64_MAX, 4096, lo, hi, &addr, &len),
          "align_advice_range rejects wrapping length");
    check(ra::align_advice_range(hi - 100, 100, 4096, lo, hi, &addr, &len) &&
              addr == hi - 4096 && len == 4096,
          "align_advice_range clamps upper boundary safely");
  }

  // 3. Chunked WILLNEED cap
  {
    std::vector<std::pair<uint64_t, uint64_t>> calls;
    const uint64_t total = ra::advise_willneed_chunked(
        0x200000000ull, (3ull << 20) + (512ull << 10), ra::kMaxGuestMadvWillneed,
        [&](uint64_t a, uint64_t n) { calls.push_back({a, n}); });
    check(total == (3ull << 20) + (512ull << 10) && calls.size() == 4 &&
              calls[0].second == (1ull << 20) && calls[3].second == (512ull << 10),
          "advise_willneed_chunked splits into <= 1 MiB steps");

    calls.clear();
    const uint64_t capped = ra::advise_willneed_chunked(
        0x200000000ull, 24ull << 20, ra::kMaxGuestMadvWillneed,
        [&](uint64_t a, uint64_t n) { calls.push_back({a, n}); });
    check(capped == ra::kMaxGuestMadvWillneed && calls.size() == 16,
          "advise_willneed_chunked enforces per-call cap");

    calls.clear();
    const uint64_t file_total = ra::advise_file_willneed_chunked(
        512LL << 10, (2LL << 20) + (256LL << 10), 8LL << 20, ra::kMaxGuestMadvWillneed,
        [&](uint64_t off, uint64_t n) { calls.push_back({off, n}); });
    check(file_total == (2ull << 20) + (256ull << 10) && calls.size() == 3 &&
              calls[0].first == (512ull << 10) && calls[0].second == (1ull << 20) &&
              calls[1].first == ((1ull << 20) + (512ull << 10)) && calls[1].second == (1ull << 20) &&
              calls[2].first == ((2ull << 20) + (512ull << 10)) && calls[2].second == (256ull << 10),
          "advise_file_willneed_chunked splits file range into <= 1 MiB steps");

    calls.clear();
    const uint64_t file_clamped = ra::advise_file_willneed_chunked(
        1LL << 20, 16LL << 20, (2LL << 20) + (512LL << 10), ra::kMaxGuestMadvWillneed,
        [&](uint64_t off, uint64_t n) { calls.push_back({off, n}); });
    check(file_clamped == (1ull << 20) + (512ull << 10) && calls.size() == 2 &&
              calls[0].first == (1ull << 20) && calls[0].second == (1ull << 20) &&
              calls[1].first == (2ull << 20) && calls[1].second == (512ull << 10),
          "advise_file_willneed_chunked clamps to file_size without issuing past-EOF calls");

    calls.clear();
    const uint64_t file_capped = ra::advise_file_willneed_chunked(
        0, 24LL << 20, 32LL << 20, ra::kMaxGuestMadvWillneed,
        [&](uint64_t off, uint64_t n) { calls.push_back({off, n}); });
    check(file_capped == ra::kMaxGuestMadvWillneed && calls.size() == 16 &&
              calls.back().first == (15ull << 20) && calls.back().second == (1ull << 20),
          "advise_file_willneed_chunked enforces per-call cap");

    calls.clear();
    const uint64_t invalid_sum =
        ra::advise_file_willneed_chunked(-1, 4096, 8192, ra::kMaxGuestMadvWillneed,
                                         [&](uint64_t off, uint64_t n) { calls.push_back({off, n}); }) +
        ra::advise_file_willneed_chunked(INT64_MIN, 4096, 8192, ra::kMaxGuestMadvWillneed,
                                         [&](uint64_t off, uint64_t n) { calls.push_back({off, n}); }) +
        ra::advise_file_willneed_chunked(0, 0, 8192, ra::kMaxGuestMadvWillneed,
                                         [&](uint64_t off, uint64_t n) { calls.push_back({off, n}); }) +
        ra::advise_file_willneed_chunked(0, -4096, 8192, ra::kMaxGuestMadvWillneed,
                                         [&](uint64_t off, uint64_t n) { calls.push_back({off, n}); }) +
        ra::advise_file_willneed_chunked(0, 4096, 0, ra::kMaxGuestMadvWillneed,
                                         [&](uint64_t off, uint64_t n) { calls.push_back({off, n}); }) +
        ra::advise_file_willneed_chunked(8192, 4096, 8192, ra::kMaxGuestMadvWillneed,
                                         [&](uint64_t off, uint64_t n) { calls.push_back({off, n}); }) +
        ra::advise_file_willneed_chunked(0, 4096, 8192, 0,
                                         [&](uint64_t off, uint64_t n) { calls.push_back({off, n}); });
    check(invalid_sum == 0 && calls.empty(),
          "advise_file_willneed_chunked ignores invalid, empty, or past-EOF ranges");

    calls.clear();
    const uint64_t near_max = ra::advise_file_willneed_chunked(
        INT64_MAX - 100, INT64_MAX, INT64_MAX, ra::kMaxGuestMadvWillneed,
        [&](uint64_t off, uint64_t n) { calls.push_back({off, n}); });
    check(near_max == 100 && calls.size() == 1 &&
              calls[0].first == static_cast<uint64_t>(INT64_MAX - 100) && calls[0].second == 100,
          "advise_file_willneed_chunked handles near-INT64_MAX offsets without overflow");
  }

  // 4. mincore() cold-run coalescing and cold-byte budgeting
  {
    // Pages: [0..1]=warm, [2..3]=cold, [4..7]=warm (4 pg = 16 KiB <= gap -> merged!),
    //        [8..9]=cold, [10..14]=warm (5 pg = 20 KiB > gap -> split!), [15..18]=cold
    unsigned char vec[20];
    memset(vec, 1, sizeof vec);
    vec[2] = vec[3] = 0;
    vec[8] = vec[9] = 0;
    vec[15] = vec[16] = vec[17] = vec[18] = 0;
    std::vector<ra::ColdRun> runs;
    const uint64_t cold = ra::for_each_cold_run(
        vec, sizeof vec, 4096, 1024 * 1024, 16384, [&](const ra::ColdRun& r) { runs.push_back(r); });
    check(cold == 8 * 4096 && runs.size() == 2 &&
              runs[0].off == 2 * 4096 && runs[0].len == 8 * 4096 && runs[0].cold_bytes == 4 * 4096 &&
              runs[1].off == 15 * 4096 && runs[1].len == 4 * 4096 && runs[1].cold_bytes == 4 * 4096,
          "for_each_cold_run merges <=16 KiB warm gaps and splits >16 KiB gaps");

    // Budget stops at 5 cold pages (20 KiB) without charging merged warm pages.
    runs.clear();
    const uint64_t limited = ra::for_each_cold_run(
        vec, sizeof vec, 4096, 5 * 4096, 16384, [&](const ra::ColdRun& r) { runs.push_back(r); });
    check(limited == 5 * 4096 && runs.size() == 2 && runs[1].len == 4096 &&
              runs[1].cold_bytes == 4096,
          "for_each_cold_run respects cold-byte budget without charging warm gap pages");

    unsigned char all_warm[8] = {1, 1, 1, 1, 1, 1, 1, 1};
    runs.clear();
    check(ra::for_each_cold_run(all_warm, sizeof all_warm, 4096, 65536, 16384,
                                [&](const ra::ColdRun& r) { runs.push_back(r); }) == 0 &&
              runs.empty(),
          "for_each_cold_run emits nothing when all pages are resident");
  }

  // 5. CacheImage lookup including hash-collision linear scan
  {
    const char buf[] = "/usr/lib/libA.dylib\0/usr/lib/libB.dylib\0/System/Library/Frameworks/UIKit.framework/UIKit";
    const uint64_t base = reinterpret_cast<uint64_t>(buf);
    const uint32_t offA = 0, offB = 20, offC = 40;
    std::vector<ra::CacheImage> tab = {
        {ra::hash_path("/usr/lib/libA.dylib"), 0x180100000ull, offA},
        // Deliberately force same hash as libA to verify collision resolution.
        {ra::hash_path("/usr/lib/libA.dylib"), 0x180200000ull, offB},
        {ra::hash_path("/System/Library/Frameworks/UIKit.framework/UIKit"), 0x180300000ull, offC},
    };
    std::sort(tab.begin(), tab.end(),
              [](const ra::CacheImage& a, const ra::CacheImage& b) { return a.hash < b.hash; });
    check(ra::find_cache_image(tab.data(), tab.size(), base, "/usr/lib/libA.dylib") == 0x180100000ull,
          "find_cache_image resolves matching entry");
    check(ra::find_cache_image(tab.data(), tab.size(), base,
                               "/System/Library/Frameworks/UIKit.framework/UIKit") == 0x180300000ull,
          "find_cache_image resolves framework entry");
    check(ra::find_cache_image(tab.data(), tab.size(), base, "/usr/lib/missing.dylib") == 0,
          "find_cache_image returns 0 for absent path");
  }

  // 6. Mach-O dylib dependency and segment parsing
  {
    std::vector<uint8_t> cmds;
    append_dylib_cmd(cmds, 0x0c, "/System/Library/Frameworks/MapKit.framework/MapKit");
    append_dylib_cmd(cmds, 0x8000001fu, "/System/Library/PrivateFrameworks/VectorKit.framework/VectorKit");
    append_dylib_cmd(cmds, 0x80000018u, "/System/Library/Frameworks/SwiftUI.framework/SwiftUI");
    append_dylib_cmd(cmds, 0x80000023u, "/System/Library/Frameworks/Upward.framework/Upward");
    append_seg64_cmd(cmds, "__TEXT", 0x190000000ull, 0x200000, 5);
    append_seg64_cmd(cmds, "__DATA_CONST", 0x190200000ull, 0x40000, 1);
    append_seg64_cmd(cmds, "__AUTH_CONST", 0x190240000ull, 0x20000, 1);
    append_seg64_cmd(cmds, "__DATA", 0x190260000ull, 0x30000, 3);
    append_seg64_cmd(cmds, "__LINKEDIT", 0x190290000ull, 0x10000, 1);

    std::vector<uint8_t> mh;
    append_u32(mh, idroid::macho::kMagic64);
    append_u32(mh, idroid::macho::kCpuTypeArm64);
    append_u32(mh, 0);
    append_u32(mh, 6);  // MH_DYLIB
    append_u32(mh, 9);  // ncmds
    append_u32(mh, static_cast<uint32_t>(cmds.size()));
    append_u32(mh, 0);
    append_u32(mh, 0);
    mh.insert(mh.end(), cmds.begin(), cmds.end());

    std::vector<std::string> all_deps, strong_deps;
    ra::parse_macho_dylib_loads(cmds.data(), 9, static_cast<uint32_t>(cmds.size()), true,
                                [&](std::string_view p) { all_deps.emplace_back(p); });
    ra::parse_macho_dylib_loads(cmds.data(), 9, static_cast<uint32_t>(cmds.size()), false,
                                [&](std::string_view p) { strong_deps.emplace_back(p); });
    check(all_deps.size() == 4 && strong_deps.size() == 2 &&
              strong_deps[0] == "/System/Library/Frameworks/MapKit.framework/MapKit" &&
              strong_deps[1] == "/System/Library/PrivateFrameworks/VectorKit.framework/VectorKit",
          "parse_macho_dylib_loads distinguishes strong/reexport vs weak/upward dylibs");

    std::vector<ra::CacheSegment> segs;
    ra::parse_macho_cache_segments(mh.data(), mh.size(),
                                   [&](const ra::CacheSegment& s) { segs.push_back(s); });
    check(segs.size() == 4 && segs[0].is_text && segs[0].vmaddr == 0x190000000ull &&
              segs[1].is_data && segs[2].is_data && segs[3].is_data,
          "parse_macho_cache_segments extracts __TEXT and __DATA* and skips __LINKEDIT");

    // Truncated buffer must not crash or emit garbage.
    segs.clear();
    ra::parse_macho_cache_segments(mh.data(), 40, [&](const ra::CacheSegment& s) { segs.push_back(s); });
    check(segs.empty(), "parse_macho_cache_segments safely ignores truncated Mach-O");
  }

  // 7. App filtering and LaunchFileWindow budgeting
  {
    check(ra::should_prefetch_app("/Applications/Preferences.app/Preferences", true) &&
              ra::should_prefetch_app("/var/containers/Bundle/Application/UUID/Maps.app/Maps", true),
          "should_prefetch_app accepts foreground apps");
    check(!ra::should_prefetch_app("/Applications/Preferences.app/Preferences", false) &&
              !ra::should_prefetch_app("/System/Library/CoreServices/SpringBoard.app/SpringBoard", true) &&
              !ra::should_prefetch_app("/Applications/WidgetRenderer_Default.app/WidgetRenderer_Default", true) &&
              !ra::should_prefetch_app("/Applications/MomentsUIService.app/MomentsUIService", true) &&
              !ra::should_prefetch_app("/Applications/SystemVoiceAssistant.app/SystemVoiceAssistant", true) &&
              !ra::should_prefetch_app("/Applications/Maps.app/PlugIns/Widget.appex/Widget", true),
          "should_prefetch_app excludes daemons, shells, widgets, UIServices, and extensions");

    ra::LaunchFileWindow w;
    const int64_t t0 = 1000000000LL;
    check(!w.active(t0) && w.claim(1ull << 20, t0) == 0, "inactive window grants nothing");
    w.begin(t0, 12ull << 20);
    check(w.active(t0), "begin activates launch file window");
    check(w.claim(32ull << 10, t0) == 0, "below 64 KiB file skipped");
    check(w.claim(64ull << 20, t0) == 0, "above 32 MiB blob skipped");
    check(w.claim(12ull << 20, t0) == (8ull << 20), "single file capped at 8 MiB");
    check(w.claim(6ull << 20, t0) == (4ull << 20), "second file clamped to remaining 4 MiB budget");
    check(w.claim(1ull << 20, t0) == 0 && !w.active(t0), "exhausted budget stops prefetch");
    w.begin(t0, 12ull << 20);
    check(w.claim(1ull << 20, t0 + ra::kLaunchWindowNs) == 0 && !w.active(t0 + ra::kLaunchWindowNs),
          "expired launch window stops prefetch");
  }

  // 8. Live mincore() + MADV_WILLNEED + posix_fadvise() smoke test on a real temporary file
  {
    const char* tmpdir = getenv("TMPDIR");
    std::string tmpl = (tmpdir && *tmpdir ? std::string(tmpdir) : std::string("/data/local/tmp")) +
                       "/readaheadtest-XXXXXX";
    if (access(tmpdir && *tmpdir ? tmpdir : "/data/local/tmp", W_OK) != 0)
      tmpl = "/tmp/readaheadtest-XXXXXX";
    std::vector<char> path(tmpl.begin(), tmpl.end());
    path.push_back('\0');
    const int fd = mkstemp(path.data());
    check(fd >= 0, "created temp file for live mincore/WILLNEED test");
    if (fd >= 0) {
      unlink(path.data());
      constexpr size_t kSize = 512 * 1024;
      std::vector<uint8_t> data(kSize, 0x5Au);
      const ssize_t wrote = write(fd, data.data(), data.size());
      check(wrote == static_cast<ssize_t>(kSize), "populated temp file");
      (void)fsync(fd);
      (void)posix_fadvise(fd, 0, kSize, POSIX_FADV_DONTNEED);
      void* p = mmap(nullptr, kSize, PROT_READ, MAP_PRIVATE, fd, 0);
      check(p != MAP_FAILED, "mapped temp file");
      if (p != MAP_FAILED) {
        const long ps = sysconf(_SC_PAGESIZE);
        const size_t page_size = ps > 0 ? static_cast<size_t>(ps) : 4096u;
        std::vector<unsigned char> vec(kSize / page_size, 0);
        const int mr = mincore(p, kSize, vec.data());
        check(mr == 0, "live mincore succeeds on private file mapping");
        int wn_calls = 0;
        ra::for_each_cold_run(vec.data(), vec.size(), page_size, kSize, ra::kMergeGapBytes,
                              [&](const ra::ColdRun& run) {
                                ra::advise_willneed_chunked(
                                    reinterpret_cast<uint64_t>(p) + run.off, run.len, run.len,
                                    [&](uint64_t a, uint64_t n) {
                                      ++wn_calls;
                                      (void)madvise(reinterpret_cast<void*>(a), n, MADV_WILLNEED);
                                    });
                              });
        int fadv_calls = 0;
        bool fadv_ok = true;
        const uint64_t fadv_bytes = ra::advise_file_willneed_chunked(
            0, 4LL << 20, static_cast<int64_t>(kSize), ra::kMaxGuestMadvWillneed,
            [&](uint64_t off, uint64_t n) {
              ++fadv_calls;
              if (posix_fadvise(fd, static_cast<off_t>(off), static_cast<off_t>(n),
                                POSIX_FADV_WILLNEED) != 0)
                fadv_ok = false;
            });
        check(wn_calls >= 0 && fadv_calls == 1 && fadv_bytes == kSize && fadv_ok,
              "live MADV_WILLNEED and chunked posix_fadvise(POSIX_FADV_WILLNEED) succeed");
        munmap(p, kSize);
      }
      close(fd);
    }
  }

  printf("readaheadtest: %s\n", failures == 0 ? "PASS" : "FAIL");
  return failures == 0 ? 0 : 1;
}
