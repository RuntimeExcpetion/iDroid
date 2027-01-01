// SPDX-License-Identifier: GPL-3.0-or-later

// A task's own pages against the pages it shares: the split task_vm_info reports, from a
// /proc/<pid>/status body fed in here instead of the machine's own.
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../../kernel/statusmem.h"

using namespace idroid::statusmem;

namespace {

int g_fails;

void check(bool ok, const char* what) {
  printf("  %-64s %s\n", what, ok ? "ok" : "FAIL");
  if (!ok) ++g_fails;
}

constexpr uint64_t kMb = 1024ull * 1024ull;

// An app with the dyld shared cache mapped: most of what it has resident is the cache, which
// every other process has resident too.
const char* kSharedCacheApp =
    "Name:\tMobileSafari\n"
    "State:\tS (sleeping)\n"
    "Tgid:\t4242\n"
    "VmPeak:\t 4194304 kB\n"
    "VmSize:\t 3670016 kB\n"
    "VmLck:\t       0 kB\n"
    "VmPin:\t       0 kB\n"
    "VmHWM:\t  831488 kB\n"
    "VmRSS:\t  831488 kB\n"
    "RssAnon:\t   12288 kB\n"
    "RssFile:\t  819200 kB\n"
    "RssShmem:\t       0 kB\n"
    "VmData:\t  131072 kB\n"
    "VmSwap:\t    2048 kB\n"
    "voluntary_ctxt_switches:\t 912\n"
    "nonvoluntary_ctxt_switches:\t  37\n";

// A process that maps no files at all: everything resident is its own.
const char* kAnonOnly =
    "Name:\tbackboardd\n"
    "VmHWM:\t   40960 kB\n"
    "VmRSS:\t   38912 kB\n"
    "RssAnon:\t   38912 kB\n"
    "RssFile:\t       0 kB\n"
    "VmSwap:\t       0 kB\n";

// A kernel built without CONFIG_PROC_PAGE_MONITOR reports neither RssAnon nor RssFile.
const char* kNoSplit =
    "Name:\tlaunchd\n"
    "VmHWM:\t   16384 kB\n"
    "VmRSS:\t   15360 kB\n"
    "VmSwap:\t       0 kB\n";

}  // namespace

int main() {
  const Counts shared = read(kSharedCacheApp);
  check(shared.resident == 812 * kMb, "VmRSS read as the whole resident set");
  check(shared.anon == 12 * kMb, "RssAnon read");
  check(shared.file == 800 * kMb, "RssFile read");
  check(shared.swap == 2 * kMb, "VmSwap read");
  check(shared.peak == 812 * kMb, "VmHWM read");
  check(shared.vsize == 3584 * kMb, "VmSize read");
  check(shared.ctxt_switches == 949, "both context switch counters summed");
  check(shared.have_anon && shared.have_file && shared.have_swap, "split reported by the kernel");

  // The split: the cache is the other processes' memory as much as this one's.
  check(internal_bytes(shared) == 12 * kMb, "internal is the task's own pages, not the cache");
  check(external_bytes(shared) == 800 * kMb, "external is the file-backed pages");
  check(footprint_bytes(shared) == 14 * kMb, "footprint is its own pages, resident or swapped");
  check(footprint_bytes(shared) < shared.resident, "footprint is smaller than the resident set");
  check(internal_bytes(shared) + external_bytes(shared) <= shared.resident,
        "internal and external stay inside the resident set");
  // What this answered before: every resident page internal, and the cache in the footprint.
  check(!(internal_bytes(shared) == shared.resident && footprint_bytes(shared) == shared.resident),
        "the old whole-resident-set answer is not what it reports now");

  const Counts anon = read(kAnonOnly);
  check(internal_bytes(anon) == 38912 * 1024ull, "an all-anonymous process is all internal");
  check(external_bytes(anon) == 0, "and has no external pages");
  check(footprint_bytes(anon) == anon.resident, "its footprint is its resident set");

  const Counts nosplit = read(kNoSplit);
  check(!nosplit.have_anon && !nosplit.have_file, "no split reported");
  check(internal_bytes(nosplit) == nosplit.resident, "a kernel without the split still answers RSS");
  check(external_bytes(nosplit) == 0, "with no external pages");
  check(footprint_bytes(nosplit) == nosplit.resident, "and the resident set as the footprint");

  check(peak_at_least(0, 12 * kMb) == 12 * kMb, "a peak with no history is the value it peaks");
  check(peak_at_least(900 * kMb, 14 * kMb) == 900 * kMb, "a tracked peak stays above the value");
  check(peak_at_least(14 * kMb, 14 * kMb) == 14 * kMb, "a peak equal to the value stays");

  const Counts empty = read("");
  check(empty.resident == 0 && empty.anon == 0 && internal_bytes(empty) == 0,
        "an empty body reads as zero, not as a failure");
  check(read(nullptr).resident == 0, "no body at all reads as zero");

  printf("statusmemtest: %s\n", g_fails ? "FAIL" : "PASS");
  return g_fails ? 1 : 0;
}
