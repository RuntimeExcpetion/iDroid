// SPDX-License-Identifier: GPL-3.0-or-later

// Fast cores for a program's start.
//
// Starting a program is some ten milliseconds of one thread that has no history of load: the
// host's scheduler puts it on a slow core, at a low frequency, and it is over before that
// changes. For a short window around fork and exec the thread asks for the most capable CPU
// (a utilization clamp). Unlike an affinity this is a wish: with every fast core busy, the
// thread runs on another one.
//
// Measured on a Snapdragon 888: /usr/bin/true from sh, 36 ms without and 10 ms with; eight
// shells doing so at once, 28 % faster.
#pragma once

#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>

#include "commpage.h"
#include "shm.h"

namespace idroid::start_boost {

constexpr int64_t kForkNs = 50 * 1000000LL;   // the parent, and its child until it execs
constexpr int64_t kExecNs = 300 * 1000000LL;  // dyld and the program's first work

// struct sched_attr of Linux (include/uapi/linux/sched/types.h).
struct SchedAttr {
  uint32_t size, policy;
  uint64_t flags;
  int32_t nice;
  uint32_t priority;
  uint64_t runtime, deadline, period;
  uint32_t util_min, util_max;
};

inline long sys_clamp(uint32_t util_min) {
  SchedAttr a{};
  a.size = sizeof a;
  a.flags = 0x08 | 0x10 | 0x20;  // KEEP_POLICY | KEEP_PARAMS | UTIL_CLAMP_MIN
  a.util_min = util_min;
  return syscall(SYS_sched_setattr, 0, &a, 0);
}

// This thread's own, or -1.
inline long sys_clamped() {
  SchedAttr a{};
  return syscall(SYS_sched_getattr, 0, &a, sizeof a, 0) ? -1 : static_cast<long>(a.util_min);
}

// The counter itself, with nothing to order it: this is read at traps of a window, and the
// host's clock_gettime costs a third of the shortest ones.
inline int64_t sys_now() {
  uint64_t v;
  asm volatile("mrs %0, cntvct_el0" : "=r"(v));
  return static_cast<int64_t>(v);
}

inline int64_t sys_ticks(int64_t ns) {
  // The measured rate: CNTFRQ_EL0 is wrong on some hosts (counter.cpp).
  return static_cast<int64_t>(shm::ns_to_ticks(static_cast<uint64_t>(ns), commpage::host_frequency()));
}

// (Replaced by the unit test.)
inline long (*g_clamp)(uint32_t) = sys_clamp;
inline long (*g_clamped)() = sys_clamped;
inline int64_t (*g_now)() = sys_now;
inline int64_t (*g_ticks)(int64_t) = sys_ticks;

// The most capable CPU is often a single one. For the start of a program that is still the best. A
// fork has two threads or three to run at once (the parent, the child, and the child before it that
// the host takes apart), and they would wait for each other there: any large core will do.
constexpr uint32_t kFastest = 1024;
constexpr uint32_t kFast = 640;

// A host without utilization clamps refuses the first one: no other is tried.
inline std::atomic<bool> g_refused{false};
inline thread_local int64_t t_until = 0;   // 0: this thread has no clamp of ours
inline thread_local uint32_t t_level = 0;   // what it asked for
inline thread_local uint32_t t_before = 0;  // what it had, from the app or the host

inline bool active() { return t_until != 0; }

// Whoever set another one meanwhile keeps it.
inline bool still_ours() { return g_clamped() == static_cast<long>(t_level); }

inline void end() {
  if (!active()) return;
  if (still_ours()) g_clamp(t_before);
  t_until = 0;
}

// Begins this thread's window, or makes it last at least this long from now and ask for this much.
// A fork's child inherits the clamp and the window both.
// What it had already is never lowered: the app gives its frame threads a clamp of about 700.
inline void begin(int64_t ns, uint32_t level = kFastest) {
  if (g_refused.load(std::memory_order_relaxed)) return;
  if (active() && !still_ours()) t_until = 0;
  const long before = active() ? static_cast<long>(t_before) : g_clamped();
  if (before > static_cast<long>(level)) level = static_cast<uint32_t>(before);
  if (!active()) {
    if (before < 0 || g_clamp(level) != 0) {
      g_refused.store(true, std::memory_order_relaxed);
      return;
    }
    t_before = static_cast<uint32_t>(before);
    t_level = level;
  } else if (level != t_level && g_clamp(level) == 0) {
    t_level = level;
  }
  const int64_t until = g_now() + g_ticks(ns);
  if (until > t_until) t_until = until;
}

inline void tick() {
  if (active() && g_now() >= t_until) end();
}

// At every trap. The counter is a fifth of the shortest one, so one in four reads it: few enough
// that a thread with seconds of work between its traps does not keep the clamp for long.
inline thread_local uint32_t t_traps = 0;
inline void on_trap() {
  if (__builtin_expect(active(), 0) && !(++t_traps % 4)) tick();
}

// Around pthread_create: a new thread would inherit the clamp and nothing would end it.
class ThreadGuard {
 public:
  ThreadGuard() : dropped_(active() && still_ours()) {
    if (dropped_) g_clamp(t_before);
    else t_until = 0;
  }
  ~ThreadGuard() {
    if (dropped_ && (g_clamped() != static_cast<long>(t_before) || g_clamp(t_level) != 0)) t_until = 0;
  }
  ThreadGuard(const ThreadGuard&) = delete;
  ThreadGuard& operator=(const ThreadGuard&) = delete;

 private:
  const bool dropped_;
};

}  // namespace idroid::start_boost
