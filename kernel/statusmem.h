// SPDX-License-Identifier: GPL-3.0-or-later

// What /proc/<pid>/status says about a task's memory, in the terms Darwin's task_vm_info
// splits it. VmRSS is the whole resident set: the pages the task has to itself and the pages
// of the files it has mapped, the dyld shared cache among them, which every process shares.
// Darwin reports those separately (internal and external) and counts only the task's own
// pages, resident or swapped, as its footprint, so a footprint taken from VmRSS bills one
// process for the pages all of them share.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstring>

namespace idroid::statusmem {

// /proc reports KiB; every count here is bytes, as Mach reports them.
struct Counts {
  uint64_t vsize = 0;             // VmSize
  uint64_t resident = 0;          // VmRSS: every resident page, shared file pages included
  uint64_t peak = 0;              // VmHWM
  uint64_t anon = 0;              // RssAnon: the resident pages this task holds alone
  uint64_t file = 0;              // RssFile: the resident pages of the files it maps
  uint64_t swap = 0;              // VmSwap: its pages pushed out to swap
  uint64_t locked = 0;            // VmLck
  uint64_t ctxt_switches = 0;     // voluntary + nonvoluntary
  bool have_anon = false;         // a kernel without CONFIG_PROC_PAGE_MONITOR has neither
  bool have_file = false;         // RssAnon nor RssFile
  bool have_swap = false;
};

// Reads a /proc/<pid>/status body. Keys it does not know are skipped, and a missing key
// leaves its count at zero rather than failing the read.
inline Counts read(const char* text) {
  Counts c;
  if (!text) return c;
  const char* p = text;
  char key[40];
  while (*p) {
    const char* eol = strchr(p, '\n');
    const size_t len = eol ? static_cast<size_t>(eol - p) : strlen(p);
    unsigned long long kb = 0;
    if (sscanf(p, "%39s %llu", key, &kb) == 2) {
      if (!strcmp(key, "VmSize:")) c.vsize = kb * 1024ull;
      else if (!strcmp(key, "VmRSS:")) c.resident = kb * 1024ull;
      else if (!strcmp(key, "VmHWM:")) c.peak = kb * 1024ull;
      else if (!strcmp(key, "RssAnon:")) { c.anon = kb * 1024ull; c.have_anon = true; }
      else if (!strcmp(key, "RssFile:")) { c.file = kb * 1024ull; c.have_file = true; }
      else if (!strcmp(key, "VmSwap:")) { c.swap = kb * 1024ull; c.have_swap = true; }
      else if (!strcmp(key, "VmLck:")) c.locked = kb * 1024ull;
      else if (!strcmp(key, "voluntary_ctxt_switches:") ||
               !strcmp(key, "nonvoluntary_ctxt_switches:"))
        c.ctxt_switches += kb;
    }
    p += len;
    if (*p == '\n') ++p;
  }
  return c;
}

// task_vm_info.internal: the resident pages that belong to this task alone. A kernel that
// does not report the split leaves the whole resident set here, which is what it answered
// before, rather than claiming the task holds nothing.
inline uint64_t internal_bytes(const Counts& c) { return c.have_anon ? c.anon : c.resident; }

// task_vm_info.external: the resident pages backed by a file, shared ones included.
inline uint64_t external_bytes(const Counts& c) { return c.have_file ? c.file : 0; }

// task_vm_info.phys_footprint: the pages this task alone is holding, on the device or in swap.
inline uint64_t footprint_bytes(const Counts& c) {
  return c.have_anon ? c.anon + c.swap : c.resident;
}

// A peak is never below the value it is a peak of. Only the resident peak is tracked here, so
// the split's peaks carry at least the value they are at now.
inline uint64_t peak_at_least(uint64_t peak, uint64_t current) {
  return peak > current ? peak : current;
}

}  // namespace idroid::statusmem
