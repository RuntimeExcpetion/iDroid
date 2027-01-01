// SPDX-License-Identifier: GPL-3.0-or-later

#include "shm.h"
#include "threads.h"

#include <fcntl.h>
#include <linux/futex.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstddef>
#include <climits>
#include <cstring>
#include <new>
#include <ctime>

#include "commpage.h"
#include "log.h"
#include "pthread_cancel.h"

namespace idroid::shm {
namespace {

// Arena: a header, then memory handed out in size classes (powers of two from 32 bytes to
// 1 MiB, each with a free list) and, above that, whole runs of pages from a bump pointer
// (large blocks are kept on their own free list by exact page count).
constexpr uint64_t kArenaSize = 8ull << 30;  // virtual; pages are allocated on touch
constexpr int kClasses = 16;                 // 32 << 0 .. 32 << 15 (1 MiB)
// Low bit of Block::size on a queued large block marks that MADV_REMOVE already
// punched its pages past the first host page back to zero holes.
constexpr uint64_t kPunchedBit = 1;

struct Block {  // header in front of every allocation
  uint64_t size;  // class size or page-run size
  Block* next;    // free list link
};

struct alignas(64) SizeClass {
  Lock lock;
  Block* head;
};

struct Header {
  Lock lock;
  uint64_t bump;  // offset of the first unused byte
  SizeClass classes[kClasses];
  Block* free_large;
  // Processes stopped with a lock held (continue_owner). Whoever sends one of them SIGCONT is
  // written in `continuer` meanwhile, as a lock's owner is; `stops`: see kOwed.
  std::atomic<uint64_t> continuer;
  std::atomic<uint64_t> stops[64];
};

Header* g_hdr;
uint8_t* g_base;
size_t g_page;

int class_of(size_t n) {
  size_t c = 32;
  for (int i = 0; i < kClasses; ++i, c <<= 1)
    if (n <= c) return i;
  return -1;
}

}  // namespace

namespace {

constexpr uint32_t kWaiters = FUTEX_WAITERS, kTid = FUTEX_TID_MASK;
// The owner's process was stopped with the lock held and runs only until it lets go (Lock::lock).
// Linux sets this bit in robust futexes only.
constexpr uint32_t kStopOwed = FUTEX_OWNER_DIED;
// An entry of Header::stops: a host pid, how many threads of that process are about to stop it or
// did (kStopping1 each), whether it still has to stop itself, when the entry was made (made_at),
// which tells the process from a later one of that pid, and in the top bits a count of the turns
// taken from their holders (Continuing), which stays when the entry is freed.
constexpr uint32_t kPid = (1u << 22) - 1;  // (Linux's pids are below this)
constexpr uint64_t kStopping1 = 1u << 22, kStoppingAll = 63 * kStopping1, kOwed = 1u << 28;
constexpr int kMadeShift = 29;
constexpr uint64_t kTaken1 = 1ull << 61, kTakenAll = 7 * kTaken1;
inline uint32_t made_at(uint64_t entry) { return static_cast<uint32_t>(entry >> kMadeShift); }
// How long a locker sleeps before it looks whether the owner still exists.
constexpr long kOwnerCheckNs = 100 * 1000 * 1000;
constexpr uint32_t kGiveUpTicks = 100;  // a second (boot_ticks): Continuing, continue_process
constexpr uint64_t kLookUs = 4;  // brief spin for short critical sections without starving preempted holders

#ifndef MADV_WIPEONFORK
#define MADV_WIPEONFORK 18
#endif

// Process-local exit quiescing: bit 31 marks that a thread in this process is exiting;
// the low 31 bits count threads currently inside an outermost shm::Lock acquisition or
// critical section. Siblings already holding an outer lock are allowed nested shm::Locks
// (e.g. shm::alloc under ipc::g->lock) so they can unwind and park cleanly on unlock.
constexpr uint32_t kStopping = 1u << 31;
constexpr uint32_t kActiveMask = kStopping - 1;
constexpr int64_t kQuiesceTimeoutNs = 50ll * 1000 * 1000;

struct alignas(64) QuiesceState {
  std::atomic<uint32_t> quiesce{0};
  std::atomic<int> stopper_tid{0};
  // Non-zero once initialized in this process; MADV_WIPEONFORK zeroes it across any
  // fork() or non-CLONE_VM clone(), automatically invalidating thread-local TID caches
  // even when callers do not invoke reset_after_fork().
  std::atomic<int> owner_pid{0};
};

QuiesceState g_quiesce_fallback;
QuiesceState* g_q = &g_quiesce_fallback;
thread_local uint32_t t_lock_depth = 0;
thread_local int t_tid = 0;
thread_local int t_pid = 0;
thread_local uint32_t t_seen = 0;  // when this thread read its TID (boot_ticks)
thread_local bool t_stop_owed = false;  // it let go of a lock with kStopOwed

// Time since boot in the unit of a thread's start time in /proc/<tid>/stat (USER_HZ, 100 a
// second), modulo 2^32. The vDSO answers it: no system call.
uint32_t boot_ticks() {
  struct timespec ts;
  clock_gettime(CLOCK_BOOTTIME, &ts);
  return static_cast<uint32_t>(static_cast<uint64_t>(ts.tv_sec) * 100 + ts.tv_nsec / 10000000);
}

int refresh_tid() {
  const int tid = static_cast<int>(gettid());
  t_seen = boot_ticks();
  if (g_q == &g_quiesce_fallback) return tid;
  int qpid = g_q->owner_pid.load(std::memory_order_relaxed);
  if (qpid == 0) {
    const int pid = static_cast<int>(getpid());
    int zero = 0;
    if (g_q->owner_pid.compare_exchange_strong(zero, pid, std::memory_order_relaxed)) {
      qpid = pid;
    } else {
      qpid = zero;
    }
  }
  if (t_pid != 0 && t_pid != qpid) t_lock_depth = 0;
  t_pid = qpid;
  t_tid = tid;
  return tid;
}

inline int cached_tid() {
  const int qpid = g_q->owner_pid.load(std::memory_order_relaxed);
  const int tid = t_tid;
  if (__builtin_expect(tid != 0 && qpid != 0 && qpid == t_pid, 1)) return tid;
  return refresh_tid();
}

// This thread as the owner in a lock's word: its TID and, above it, when it read it.
inline uint64_t self_word() {
  const auto tid = static_cast<uint32_t>(cached_tid());
  return static_cast<uint64_t>(t_seen) << 32 | tid;
}

[[noreturn]] void park_forever() {
  while (true) wait_for_signal();
}

void wake_quiescer_if_low(uint32_t prev) {
  if ((prev & kActiveMask) <= 2) {
    syscall(SYS_futex, &g_q->quiesce, FUTEX_WAKE_PRIVATE, INT_MAX, nullptr, nullptr, 0);
  }
}

bool try_enter_lock(int tid, uint32_t* relay_word = nullptr) {
  if (t_lock_depth > 0) {
    ++t_lock_depth;
    return true;
  }
  uint32_t prev = g_q->quiesce.fetch_add(1, std::memory_order_acq_rel);
  if (__builtin_expect((prev & kStopping) != 0, 0)) {
    if (tid != g_q->stopper_tid.load(std::memory_order_acquire)) {
      // Relay a consumed FUTEX_WAKE while still counted in g_q->quiesce: quiesce_others(), if
      // it still waits, does not let _exit() terminate this thread before the wake is delivered.
      // If it has returned already, the wake can be lost: the next waiter then looks at the lock
      // again when its own wait times out (kOwnerCheckNs).
      if (relay_word) syscall(SYS_futex, relay_word, FUTEX_WAKE, 1, nullptr, nullptr, 0);
      uint32_t before = g_q->quiesce.fetch_sub(1, std::memory_order_acq_rel);
      wake_quiescer_if_low(before);
      return false;
    }
  }
  t_lock_depth = 1;
  return true;
}

void stop_as_owed();

bool leave_outer_lock() {
  t_lock_depth = 0;
  uint32_t prev = g_q->quiesce.fetch_sub(1, std::memory_order_acq_rel);
  if (__builtin_expect((prev & kStopping) != 0, 0)) {
    if (cached_tid() != g_q->stopper_tid.load(std::memory_order_acquire)) {
      wake_quiescer_if_low(prev);
      return true;
    }
  }
  if (__builtin_expect(t_stop_owed, 0)) {
    t_stop_owed = false;
    stop_as_owed();
  }
  return false;
}

// The half of a lock's word that futex calls look at: the TID and the waiters bit.
uint32_t* futex_word(std::atomic<uint64_t>* w) {
  return reinterpret_cast<uint32_t*>(w);  // little-endian: the low half
}

inline uint64_t ticks() {
  uint64_t t;
  asm volatile("mrs %0, cntvct_el0" : "=r"(t));
  return t;
}
// The first call measures for 20 ms (kernel/counter.cpp): init() makes it, before anything forks.
inline uint64_t tick_rate() { return commpage::host_frequency(); }

// Does the thread that had id `tid` at time `seen` (boot_ticks) still run, in any process?
// /proc/<tid>/stat: "pid (comm) state ..."; a zombie (a main thread that ended, a process
// nobody has reaped yet) holds nothing. Linux gives an ended thread's id to a new one: that one
// started (field 22) after `seen`. (Within one 10 ms tick of it the two look alike: the owner
// would have to read its id, take the lock, end and have its id given out again within that tick.
// Ids are given in turn, but `seen` can be long after the owner's start: not impossible, only rare.)
bool thread_alive(uint32_t tid, uint32_t seen, bool* stopped = nullptr) {
  char path[40], buf[512];
  snprintf(path, sizeof path, "/proc/%u/stat", tid);
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return errno != ENOENT && errno != ESRCH;  // cannot tell: assume it runs
  ssize_t n = read(fd, buf, sizeof buf - 1);
  const int e = errno;
  close(fd);
  if (n <= 0) return n == 0 || e != ESRCH;  // ESRCH: it ended after the open
  buf[n] = 0;
  const char* paren = strrchr(buf, ')');
  if (!paren || paren[1] != ' ') return true;
  if (paren[2] == 'Z' || paren[2] == 'X') return false;
  const char* f = paren + 1;  // the space before field 3
  for (int i = 3; f && i < 22; ++i) f = strchr(f + 1, ' ');
  if (!f) return true;
  const uint32_t started = static_cast<uint32_t>(strtoull(f + 1, nullptr, 10));
  if (static_cast<int32_t>(started - seen) > 0) return false;
  if (stopped) *stopped = paren[2] == 'T';
  return true;
}

// The process of thread `tid`, 0 if it is gone.
pid_t process_of(uint32_t tid) {
  char path[40], buf[1024];
  snprintf(path, sizeof path, "/proc/%u/status", tid);
  const int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  const ssize_t n = read(fd, buf, sizeof buf - 1);
  close(fd);
  if (n <= 0) return 0;
  buf[n] = 0;
  const char* f = strstr(buf, "\nTgid:");
  return f ? atoi(f + 6) : 0;
}

struct SignalsBlocked {
  SignalsBlocked() {
    sigset_t all;
    sigfillset(&all);
    sigprocmask(SIG_SETMASK, &all, &old);
  }
  ~SignalsBlocked() { sigprocmask(SIG_SETMASK, &old, nullptr); }
  sigset_t old;
};

// Held by the one thread that sends SIGCONT to a process of Header::stops, or that finds an
// owner stopped and does: no other SIGCONT comes between its look and its own. Nobody waits for
// a lock with it held. One that is stopped itself or died does not keep it, nor does one that
// something else holds (a debugger, Android's freezer) for longer than kGiveUpTicks. A turn
// taken from its holder changes every entry (kTaken1): when that one runs again, what it was
// about to record from an earlier look at them does not get in (owe_stop), unless eight turns or
// a multiple of that were taken meanwhile.
class Continuing {
 public:
  Continuing() : me_(self_word()) {
    uint64_t last = 0;
    uint32_t since = 0;
    for (int looks = 0;; ++looks) {
      uint64_t v = 0;
      if (g_hdr->continuer.compare_exchange_strong(v, me_)) return;
      if (v != last) last = v, looks = 0, since = boot_ticks();
      bool stopped = false;
      if ((boot_ticks() - since >= kGiveUpTicks ||
           (looks % 8 == 7 && (!thread_alive(v & kTid, v >> 32, &stopped) || stopped))) &&
          g_hdr->continuer.compare_exchange_strong(v, me_)) {
        for (auto& e : g_hdr->stops) e.fetch_add(kTaken1);
        return;
      }
      usleep(1000);
    }
  }
  ~Continuing() {
    uint64_t v = me_;
    g_hdr->continuer.compare_exchange_strong(v, 0);
  }
  bool still() const { return g_hdr->continuer.load() == me_; }

 private:
  SignalsBlocked blocked_;
  const uint64_t me_;
};

std::atomic<uint64_t>* find_stop(pid_t pid) {
  for (auto& e : g_hdr->stops)
    if ((e.load() & kPid) == static_cast<uint32_t>(pid)) return &e;
  return nullptr;
}

// Changes process `pid`'s entry to change(entry), free once nothing is left in it, and returns
// what it was; 0: it has no entry.
template <typename F>
uint64_t change_stop(pid_t pid, F change) {
  std::atomic<uint64_t>* e = find_stop(pid);
  uint64_t v = e ? e->load() : 0, to;
  do {
    if ((v & kPid) != static_cast<uint32_t>(pid)) return 0;
    to = change(v);
    if (!(to & (kOwed | kStoppingAll))) to = v & kTakenAll;
  } while (!e->compare_exchange_weak(v, to));
  return v;
}

// Records that `pid`, stopped now, is to stop itself again. With every entry in use by a live
// process it does not: a job that runs on is better than an iOS that hangs. False, and nothing is
// recorded: the turn `c` was taken from this thread.
bool owe_stop(const Continuing& c, pid_t pid) {
  for (;;) {
    std::atomic<uint64_t>* e = nullptr;  // its entry, else the first that is free or a dead process's
    uint64_t v = 0;
    bool alive = false;
    for (auto& entry : g_hdr->stops) {
      const uint64_t w = entry.load();
      const bool its = (w & kPid) == static_cast<uint32_t>(pid);
      if (e && !its) continue;
      alive = (w & kPid) && thread_alive(w & kPid, made_at(w));
      if (its || !alive) e = &entry, v = w;
      if (its) break;
    }
    const uint64_t to = alive ? v | kOwed
                              : (v & kTakenAll) | static_cast<uint64_t>(boot_ticks()) << kMadeShift |
                                    kOwed | static_cast<uint32_t>(pid);
    if (!c.still()) return false;
    if (!e || e->compare_exchange_strong(v, to)) return true;
  }
}

// This process was continued only to let go of its locks: stops it again, unless a guest's
// SIGCONT came meanwhile. One that comes from here on sees kStopping1 (continue_process).
void stop_as_owed() {
  const pid_t pid = getpid();
  SignalsBlocked blocked;  // this thread is not ended before it takes its kStopping1 back
  const uint64_t was = change_stop(
      pid, [](uint64_t v) { return v & kOwed ? (v & ~kOwed) + kStopping1 : v; });
  if (!(was & kOwed)) return;
  syscall(SYS_tgkill, pid, gettid(), SIGSTOP);  // to this thread: it returns from here continued
  change_stop(pid, [](uint64_t v) { return v & kStoppingAll ? v - kStopping1 : v; });
}

// A stop (SIGSTOP from another guest process, Ctrl-Z in a terminal) found thread `tid` with this
// lock held, where XNU stops a process only on its way out of the kernel. All of iOS would wait
// for it, a shell that could continue it included. So it runs on and stops itself once it holds
// no lock (leave_outer_lock).
void continue_owner(std::atomic<uint64_t>& lock, uint32_t tid) {
  const pid_t pid = process_of(tid);
  if (!pid) return;
  Continuing c;
  uint64_t v = lock.load();
  bool stopped = false;
  // Another waiter may have continued it, for this lock or another one.
  if ((v & kTid) != tid || !thread_alive(tid, v >> 32, &stopped) || !stopped) return;
  // It stays stopped until the kill(): only a holder of Continuing continues it.
  if (!owe_stop(c, pid)) return;
  while ((v & kTid) == tid && !lock.compare_exchange_weak(v, v | kStopOwed)) {}
  if ((v & kTid) == tid && c.still()) kill(pid, SIGCONT);
}

}  // namespace

int continue_process(pid_t pid) {
  int r = 0, e = 0;
  // A thread of it that is about to stop it (stop_as_owed) may not have done so yet, and would
  // undo a SIGCONT sent now. It is through once it has taken its kStopping1 back. (A process that
  // something else holds, a debugger, does not get there: give up after a second.)
  uint32_t start = boot_ticks();
  for (bool sent = false;;) {
    bool again = false, stopped = false;
    {
      Continuing c;
      const uint64_t was = change_stop(pid, [](uint64_t v) { return v & ~kOwed; });
      again = was & kStoppingAll;
      if (again && !thread_alive(pid, made_at(was), &stopped)) {
        // It was killed while stopped. (The entry may be a later process's by now.)
        change_stop(pid, [was](uint64_t v) { return made_at(v) == made_at(was) ? 0 : v; });
        again = false;
      }
      if ((!sent || stopped) && c.still()) {
        const int k = kill(pid, SIGCONT);
        if (!sent) r = k, e = errno;
        sent = true;
      }
      // With the turn taken from this thread, a waiter may have recorded a stop since: once more.
      if (!c.still()) again = true, start = boot_ticks();
    }
    if (r != 0 || !again || boot_ticks() - start >= kGiveUpTicks) break;
    usleep(1000);
  }
  errno = e;
  return r;
}

void Lock::lock() {
  const int tid_i = cached_tid();
  const uint32_t tid = static_cast<uint32_t>(tid_i);
  if (!try_enter_lock(tid_i)) park_forever();
  const uint64_t self = static_cast<uint64_t>(t_seen) << 32 | tid;
  bool waited = false, looked = false;
  while (true) {
    uint64_t v = s_.load(std::memory_order_relaxed);
    if ((v & kTid) == 0) {
      // Free: take it. After a wait keep the waiters bit, others may still sleep on it.
      uint64_t nv = self | (waited || (v & kWaiters) ? kWaiters : 0);
      if (s_.compare_exchange_weak(v, nv, std::memory_order_acquire)) return;
      continue;
    }
    if (!looked) {
      // Short spin for uncontended-microsecond critical sections; sleep quickly if the
      // holder is preempted or doing heavier work.
      looked = true;
      // Not a function-local static: a child forked while another thread sets one up waits for ever
      // for that thread, which it does not have.
      const uint64_t limit = tick_rate() * kLookUs / 1000000;
      uint64_t t0 = ticks();
      do {
        asm volatile("yield");
        v = s_.load(std::memory_order_relaxed);
      } while ((v & kTid) != 0 && ticks() - t0 < limit);
      continue;
    }
    if (!(v & kWaiters)) {
      if (!s_.compare_exchange_weak(v, v | kWaiters, std::memory_order_relaxed)) continue;
      v |= kWaiters;
    }
    // While waiting on an outermost lock this thread holds no shm::Lock yet: drop out of
    // g_q->quiesce across FUTEX_WAIT so an exiting sibling does not wait on a lock held by
    // another process, then re-enter (or park) before trying to take or recover s_.
    const bool drop_quiesce = (t_lock_depth == 1) &&
                              tid_i != g_q->stopper_tid.load(std::memory_order_acquire);
    if (drop_quiesce && leave_outer_lock()) park_forever();
    struct timespec ts = {0, kOwnerCheckNs};
    long r = syscall(SYS_futex, futex_word(&s_), FUTEX_WAIT, static_cast<uint32_t>(v), &ts,
                     nullptr, 0);
    const int wait_errno = errno;
    if (drop_quiesce && !try_enter_lock(tid_i, r == 0 ? futex_word(&s_) : nullptr)) {
      park_forever();
    }
    waited = true;
    if (r >= 0 || wait_errno != ETIMEDOUT) continue;
    bool stopped = false;
    if (!thread_alive(v & kTid, v >> 32, &stopped)) {
      // The owner died holding it (SIGKILL from launchd, a crash inside the kernel):
      // whoever replaces the dead owner's word has the lock. The word cannot have come back
      // meanwhile through a new owner with the same TID: its time is a later one (thread_alive).
      if (s_.compare_exchange_strong(v, self | kWaiters, std::memory_order_acquire)) {
        logf("ikernel: recovered a lock whose owner (thread %u) died",
             static_cast<uint32_t>(v & kTid));
        return;
      }
    } else if (stopped) {
      continue_owner(s_, v & kTid);
    }
  }
}

void Lock::unlock() {
  uint64_t v = s_.exchange(0, std::memory_order_release);
  if (v & kWaiters) syscall(SYS_futex, futex_word(&s_), FUTEX_WAKE, 1, nullptr, nullptr, 0);
  if (__builtin_expect((v & kStopOwed) != 0, 0)) t_stop_owed = true;
  if (t_lock_depth > 0) {
    if (t_lock_depth > 1) {
      --t_lock_depth;
    } else if (leave_outer_lock()) {
      park_forever();
    }
  }
}

QuiesceGuard::QuiesceGuard() {
  if (!try_enter_lock(cached_tid())) park_forever();
}

QuiesceGuard::~QuiesceGuard() {
  if (t_lock_depth > 0) {
    if (t_lock_depth > 1) {
      --t_lock_depth;
    } else if (leave_outer_lock()) {
      park_forever();
    }
  }
}

void wait_for_signal() {
  sigset_t mask;
  sigemptyset(&mask);
  pthread_sigmask(SIG_BLOCK, nullptr, &mask);
  sigsuspend(&mask);
}

void quiesce_others() {
  const int tid = cached_tid();
  int none = 0;
  if (!g_q->stopper_tid.compare_exchange_strong(none, tid, std::memory_order_acq_rel)) {
    if (none != tid) {
      if (t_lock_depth == 0) park_forever();
      return;
    }
  }
  uint32_t v = g_q->quiesce.fetch_or(kStopping, std::memory_order_acq_rel) | kStopping;
  const uint32_t self_active = t_lock_depth > 0 ? 1u : 0u;
  if ((v & kActiveMask) <= self_active) return;

  struct timespec deadline{};
  clock_gettime(CLOCK_MONOTONIC, &deadline);
  deadline.tv_nsec += kQuiesceTimeoutNs;
  if (deadline.tv_nsec >= 1000000000L) {
    deadline.tv_sec += deadline.tv_nsec / 1000000000L;
    deadline.tv_nsec %= 1000000000L;
  }

  while ((v & kActiveMask) > self_active) {
    struct timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    int64_t rem_ns = (static_cast<int64_t>(deadline.tv_sec) - now.tv_sec) * 1000000000LL +
                     (deadline.tv_nsec - now.tv_nsec);
    if (rem_ns <= 0) break;
    struct timespec ts{static_cast<time_t>(rem_ns / 1000000000LL),
                       static_cast<long>(rem_ns % 1000000000LL)};
    long r = syscall(SYS_futex, &g_q->quiesce, FUTEX_WAIT_PRIVATE, v, &ts, nullptr, 0);
    if (r < 0 && errno == ETIMEDOUT) break;
    v = g_q->quiesce.load(std::memory_order_acquire);
  }
}

void clear_tid_cache() { t_tid = 0; }

int tid() { return cached_tid(); }

void reset_after_fork() {
  g_q->quiesce.store(0, std::memory_order_relaxed);
  g_q->stopper_tid.store(0, std::memory_order_relaxed);
  g_q->owner_pid.store(0, std::memory_order_relaxed);
  t_lock_depth = 0;
  t_stop_owed = false;
  t_tid = 0;
  t_pid = 0;
}

void futex_wake_one(std::atomic<uint32_t>* w) {
  syscall(SYS_futex, w, FUTEX_WAKE, 1, nullptr, nullptr, 0);
}

void futex_wake_all(std::atomic<uint32_t>* w) {
  syscall(SYS_futex, w, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
}

void wake_all(std::atomic<uint32_t>* w) {
  w->fetch_add(1, std::memory_order_release);
  futex_wake_all(w);
}

bool wait_raw(std::atomic<uint32_t>* w, uint32_t expect, int64_t timeout_ns, bool* interrupted) {
  struct timespec ts, *tp = nullptr;
  if (timeout_ns >= 0) {
    ts = {static_cast<time_t>(timeout_ns / 1000000000), static_cast<long>(timeout_ns % 1000000000)};
    tp = &ts;
  }
  long r = pthread_cancel::use_cancel_syscall()
               ? pthread_cancel::raw_or_cancel(SYS_futex, reinterpret_cast<long>(w), FUTEX_WAIT,
                                               static_cast<long>(expect), reinterpret_cast<long>(tp), 0, 0)
               : syscall(SYS_futex, w, FUTEX_WAIT, expect, tp, nullptr, 0);
  if (interrupted) *interrupted = r < 0 && errno == EINTR;
  return !(r < 0 && errno == ETIMEDOUT);
}

bool wait(std::atomic<uint32_t>* w, uint32_t expect, int64_t timeout_ns, bool* interrupted) {
  threads::BlockingGuard bg;
  return wait_raw(w, expect, timeout_ns, interrupted);
}

uint32_t g_spin_cap_us = 200;

bool SpinBudget::watch() {
  if (found >= kWatchMin) return true;
  if (++skip < (1u << backoff)) return false;
  skip = 0;
  return true;
}

void SpinBudget::watched(bool hit) {
  found = static_cast<uint16_t>(found + (((hit ? 256 : 0) - static_cast<int>(found)) >> 4));
  if (hit) backoff = 0;
  else if (backoff < kMaxBackoff) ++backoff;
}

namespace {

// A few objects per thread (a client's reply port, its run loop's port set); another object
// that hashes to the same slot starts over.
struct SpinSlot {
  uint64_t tag;
  SpinBudget budget;
};
thread_local SpinSlot t_spin[8];

}  // namespace

bool spin_for_change(SpinSite site, uint32_t key, std::atomic<uint32_t>* w, uint32_t expect,
                     int64_t* timeout_ns, const std::atomic<uint32_t>* last, uint32_t mine) {
  const uint32_t cap = g_spin_cap_us;
  // Never with an shm::Lock held (or inside a QuiesceGuard): an exiting sibling waits for those.
  if (!cap || t_lock_depth || (timeout_ns && *timeout_ns == 0)) return false;
  const auto behind = [&] { return last && last->load(std::memory_order_relaxed) != mine; };
  if (behind()) return false;
  const uint64_t tag = static_cast<uint64_t>(site) << 32 | key;
  SpinSlot& slot = t_spin[(key * 0x9e3779b1u + static_cast<uint32_t>(site)) >> 29];
  if (slot.tag != tag) slot = {tag, {}};
  if (!slot.budget.watch()) return false;
  const uint64_t rate = tick_rate();
  uint64_t limit_ns = cap * 1000ull;
  if (timeout_ns && *timeout_ns > 0 && static_cast<uint64_t>(*timeout_ns) < limit_ns)
    limit_ns = static_cast<uint64_t>(*timeout_ns);
  const uint64_t limit = ns_to_ticks(limit_ns, rate);
  const uint32_t signals = t_signals.load(std::memory_order_relaxed);
  const uint64_t t0 = ticks();
  uint64_t spent;
  do {
    if (w->load(std::memory_order_acquire) != expect) {
      slot.budget.watched(true);
      return true;
    }
    if (t_signals.load(std::memory_order_relaxed) != signals) return true;
    if (behind()) return false;  // tells nothing of this wait (and only waits without a timeout have it)
    asm volatile("yield");
  } while ((spent = ticks() - t0) < limit);
  slot.budget.watched(false);
  if (timeout_ns && *timeout_ns > 0) {
    const uint64_t ns = ticks_to_ns(spent, rate);
    *timeout_ns = static_cast<uint64_t>(*timeout_ns) > ns ? *timeout_ns - static_cast<int64_t>(ns) : 0;
  }
  return false;
}

void init() {
  tick_rate();
  // Arena reclamation follows host pages, independently of the guest granule.
  const long page = sysconf(_SC_PAGESIZE);
  if (page < 4096 || (page & (page - 1))) fatal("shared arena: bad host page size");
  g_page = static_cast<size_t>(page);
  // Keep per-process quiesce atomics on a MADV_WIPEONFORK page so launchd's worker
  // threads do not take COW page faults + TLB shootdowns after every fork().
  void* qp = mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (qp != MAP_FAILED) {
    if (madvise(qp, 4096, MADV_WIPEONFORK) == 0) {
      g_q = new (qp) QuiesceState();
    } else {
      munmap(qp, 4096);
    }
  }
  int fd = static_cast<int>(syscall(SYS_memfd_create, "ikernel-shared", 1 /*MFD_CLOEXEC*/));
  if (fd < 0 || ftruncate(fd, static_cast<off_t>(kArenaSize)) != 0) fatal("shared arena: memfd");
  void* p = mmap(nullptr, kArenaSize, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_NORESERVE, fd, 0);
  if (p == MAP_FAILED) fatal("shared arena: mmap");
  close(fd);
#ifdef MADV_DONTDUMP
  // Exclude the 8 GiB sparse memfd arena from Linux core dumps: when
  // RLIMIT_CORE is unlimited (for example inside Docker containers),
  // elf_core_dump() would otherwise read all 8 GiB, faulting zero holes into
  // unreclaimable shmem and OOM-killing the container.
  madvise(p, kArenaSize, MADV_DONTDUMP);
#endif
  g_base = static_cast<uint8_t*>(p);
  g_hdr = reinterpret_cast<Header*>(g_base);
  new (g_hdr) Header();
  g_hdr->bump = (sizeof(Header) + 63) & ~63ull;
}

namespace {

void* alloc_impl(size_t n, bool zero_fill) {
  if (n > kArenaSize - sizeof(Block)) fatal("shared arena allocation overflow");
  int c = class_of(n + sizeof(Block));
  Block* b = nullptr;
  bool fresh = false;    // fresh arena memory is already zero (memfd pages)
  bool punched = false;  // MADV_REMOVE already cleared the tail of a reused large block
  if (c >= 0) {
    uint64_t size = 32ull << c;
    {
      Hold h(g_hdr->classes[c].lock);
      if ((b = g_hdr->classes[c].head)) {
        g_hdr->classes[c].head = b->next;
        punched = (b->size & kPunchedBit) != 0;
      }
    }
    if (!b) {
      const int batch = (size <= 1024) ? 4 : 1;
      Hold h(g_hdr->lock);
      if (size >= 65536 && size > g_page) {
        const uint64_t mask = g_page - 1;
        g_hdr->bump = (g_hdr->bump + mask) & ~mask;
      }
      uint64_t total = size * static_cast<uint64_t>(batch);
      if (g_hdr->bump + total > kArenaSize) total = size;
      if (g_hdr->bump + total <= kArenaSize) {
        uint64_t off = g_hdr->bump;
        g_hdr->bump += total;
        b = reinterpret_cast<Block*>(g_base + off);
        b->size = size;
        fresh = true;
        Block* extra_head = nullptr;
        Block* extra_tail = nullptr;
        for (uint64_t cur = off + size; cur < off + total; cur += size) {
          Block* e = reinterpret_cast<Block*>(g_base + cur);
          e->size = size;
          e->next = extra_head;
          if (!extra_tail) extra_tail = e;
          extra_head = e;
        }
        if (extra_head) {
          // Publish spares before dropping g_hdr->lock so a concurrent refiller seeing
          // bump exhausted is guaranteed to find any spares already on the class list.
          Hold ch(g_hdr->classes[c].lock);
          extra_tail->next = g_hdr->classes[c].head;
          g_hdr->classes[c].head = extra_head;
        }
      } else {
        Hold ch(g_hdr->classes[c].lock);
        if ((b = g_hdr->classes[c].head)) {
          g_hdr->classes[c].head = b->next;
          punched = (b->size & kPunchedBit) != 0;
        }
      }
      if (!b) fatal("shared arena exhausted");
    }
    b->size = size;
  } else {
    Hold h(g_hdr->lock);
    const uint64_t mask = g_page - 1;
    uint64_t size = (n + sizeof(Block) + mask) & ~mask;
    Block** prev = &g_hdr->free_large;
    for (b = g_hdr->free_large; b; prev = &b->next, b = b->next) {
      if ((b->size & ~kPunchedBit) == size) {
        *prev = b->next;
        punched = (b->size & kPunchedBit) != 0;
        break;
      }
    }
    if (!b) {
      fresh = true;
      g_hdr->bump = (g_hdr->bump + mask) & ~mask;
      if (g_hdr->bump + size > kArenaSize) fatal("shared arena exhausted");
      b = reinterpret_cast<Block*>(g_base + g_hdr->bump);
      g_hdr->bump += size;
    }
    b->size = size;
  }
  // The block is the caller's alone by now: cleared without the arena's lock, which every
  // message of every process takes.
  b->next = nullptr;
  void* r = b + 1;
  if (zero_fill && !fresh && n > 0) {
    if (punched) {
      const size_t head = g_page - sizeof(Block);
      memset(r, 0, n < head ? n : head);
    } else {
      memset(r, 0, n);
    }
  }
  return r;
}

}  // namespace

void* alloc(size_t n) { return alloc_impl(n, true); }
void* alloc_raw(size_t n) { return alloc_impl(n, false); }

void zero(void* p, size_t len) {
  uintptr_t a = reinterpret_cast<uintptr_t>(p), e = a + len;
  // The kernel rounds the end up. Only discard pages wholly inside [a, e).
  const uintptr_t mask = g_page - 1;
  uintptr_t pa = (a + mask) & ~mask, pe = e & ~mask;
  if (pe <= pa) { memset(p, 0, len); return; }
  memset(p, 0, pa - a);
  if (madvise(reinterpret_cast<void*>(pa), pe - pa, MADV_REMOVE) != 0)
    memset(reinterpret_cast<void*>(pa), 0, pe - pa);
  memset(reinterpret_cast<void*>(pe), 0, e - pe);
}

void free(void* p) {
  if (!p) return;
  Block* b = static_cast<Block*>(p) - 1;
  int c = class_of(b->size);
  const bool small = c >= 0 && (32ull << c) == b->size;
  // Give a large block's pages back to the memfd (before the lock: it is still the
  // caller's alone); the block stays reusable without re-faulting zeroed pages.
  bool punched = false;
  const bool reclaim_small = small && b->size >= 65536 && b->size > g_page &&
                             (reinterpret_cast<uintptr_t>(b) & (g_page - 1)) == 0;
  if ((!small || reclaim_small) && b->size > g_page) {
    punched = madvise(reinterpret_cast<uint8_t*>(b) + g_page, b->size - g_page, MADV_REMOVE) == 0;
  }
  if (small) {
    Hold h(g_hdr->classes[c].lock);
    if (punched) b->size |= kPunchedBit;
    b->next = g_hdr->classes[c].head;
    g_hdr->classes[c].head = b;
  } else {
    Hold h(g_hdr->lock);
    if (punched) b->size |= kPunchedBit;
    b->next = g_hdr->free_large;
    g_hdr->free_large = b;
  }
}

}  // namespace idroid::shm
