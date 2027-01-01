// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of Darwin advisory record locks in kernel/bsd_lock.cpp:
// - F_GETLK (7), F_SETLK (8), F_SETLKW (9), F_SETLKWTIMEOUT (10)
// - F_OFD_SETLK (90), F_OFD_SETLKW (91), F_OFD_GETLK (92), F_OFD_SETLKWTIMEOUT (93)
// - Invalid lock type handling (EINVAL on valid fd, EBADF on invalid fd)
// - Timed lock XNU semantics (attempts acquisition before consulting timeout)
// - EFAULT propagation on copy_in/copy_out failure and address-overflow guard
// - Shared read lock coexistence, exclusive write conflicts, non-overlapping ranges,
//   unlocking, F_UNLCK queries matching XNU, and cross-process fork() contention.
//   scripts/test-host.sh
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/bsd_lock.h"
#include "../../kernel/darwin.h"
#include "../../kernel/proc.h"
#include "../../kernel/signals.h"
#include "../../kernel/threads.h"
#include "../../kernel/trap.h"

namespace idroid {

namespace {
bool g_fail_copy_in = false;
bool g_fail_copy_out = false;
int g_blocking_entries = 0;
int g_blocking_exits = 0;
std::atomic<bool> g_thread_ending{false};
volatile sig_atomic_t g_sig_pending = 0;
ThreadHost g_fake_thread{};
}  // namespace

bool thread_ending() { return g_thread_ending.load(std::memory_order_acquire); }
ThreadHost* current_thread() { return &g_fake_thread; }
bool guest_signal_has_pending(ThreadHost*) { return g_sig_pending != 0; }

namespace threads {
static void test_enter(bool* active) {
  *active = true;
  ++g_blocking_entries;
}
static void test_leave(bool active) {
  if (active) ++g_blocking_exits;
}
}  // namespace threads

void logf(const char*, ...) {}

namespace proc {
int32_t guest_pid_of(pid_t host_pid) {
  return host_pid > 0 ? static_cast<int32_t>(host_pid + 1000) : host_pid;
}
}  // namespace proc

namespace trap {
void note_description_lock(int) {}
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (g_fail_copy_in || src == 0 || src > UINT64_MAX - n || src >= 0x0000ffffffffffffull) return false;
  memcpy(dst, reinterpret_cast<const void*>(static_cast<uintptr_t>(src)), n);
  return true;
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (g_fail_copy_out || dst == 0) return false;
  memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(dst)), src, n);
  return true;
}
}  // namespace trap

}  // namespace idroid

using namespace idroid;
namespace d = idroid::darwin;

struct DFlock {
  int64_t start;
  int64_t len;
  int32_t pid;
  int16_t type;
  int16_t whence;
};

struct DTimespec {
  int64_t sec;
  int64_t nsec;
};

struct DFlockTimeout {
  DFlock flock;
  DTimespec timeout;
};

static constexpr int kCmdGetLk = 7;
static constexpr int kCmdSetLk = 8;
static constexpr int kCmdSetLkW = 9;
static constexpr int kCmdSetLkWTimeout = 10;
static constexpr int kCmdOfdSetLk = 90;
static constexpr int kCmdOfdSetLkW = 91;
static constexpr int kCmdOfdGetLk = 92;
static constexpr int kCmdOfdSetLkWTimeout = 93;

static constexpr int16_t kRdLck = 1;
static constexpr int16_t kUnLck = 2;
static constexpr int16_t kWrLck = 3;

static int failures = 0;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

static uint64_t addr_of(const void* p) {
  return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p));
}

static int make_temp_file(char* path_out, size_t path_len) {
  snprintf(path_out, path_len, "/data/local/tmp/bsdlocktest.XXXXXX");
  int fd = mkstemp(path_out);
  if (fd < 0) {
    snprintf(path_out, path_len, "/tmp/bsdlocktest.XXXXXX");
    fd = mkstemp(path_out);
  }
  if (fd < 0) {
    const char* tmpdir = getenv("TMPDIR");
    if (tmpdir && *tmpdir) {
      snprintf(path_out, path_len, "%s/bsdlocktest.XXXXXX", tmpdir);
      fd = mkstemp(path_out);
    }
  }
  if (fd < 0) {
    fprintf(stderr, "FATAL: mkstemp failed: %s\n", strerror(errno));
    exit(2);
  }
  char buf[256];
  memset(buf, 'A', sizeof buf);
  (void)write(fd, buf, sizeof buf);
  return fd;
}

static void test_invalid_types_and_faults(int fd) {
  DFlock df{0, 16, 0, 99, SEEK_SET};
  auto r = trap::do_fcntl_lock(fd, kCmdSetLk, addr_of(&df));
  check(r.err == d::EINVAL_, "unknown lock type on valid fd returns EINVAL");

  r = trap::do_fcntl_lock(-1, kCmdSetLk, addr_of(&df));
  check(r.err == d::EBADF_, "unknown lock type on invalid fd returns EBADF");

  df.type = 0;
  r = trap::do_fcntl_lock(fd, kCmdSetLk, addr_of(&df));
  check(r.err == d::EINVAL_, "zero lock type does not unlock and returns EINVAL");

  r = trap::do_fcntl_lock(fd, kCmdSetLk, 0);
  check(r.err == d::EFAULT_, "null flock pointer returns EFAULT");

  df.type = kRdLck;
  g_fail_copy_in = true;
  r = trap::do_fcntl_lock(fd, kCmdSetLk, addr_of(&df));
  g_fail_copy_in = false;
  check(r.err == d::EFAULT_, "copy_in failure returns EFAULT");

  df = {0, 16, 0, kRdLck, SEEK_SET};
  g_fail_copy_out = true;
  r = trap::do_fcntl_lock(fd, kCmdOfdGetLk, addr_of(&df));
  g_fail_copy_out = false;
  check(r.err == d::EFAULT_, "copy_out failure on F_OFD_GETLK returns EFAULT");

  // Overflow guard for arg + sizeof(DFlock) on timed locks.
  r = trap::do_fcntl_lock(fd, kCmdSetLkWTimeout, UINT64_MAX - 4);
  check(r.err == d::EFAULT_, "overflowing timed lock arg returns EFAULT");
}

static void test_timed_lock_xnu_semantics(const char* path) {
  int fd1 = open(path, O_RDWR);
  int fd2 = open(path, O_RDWR);
  check(fd1 >= 0 && fd2 >= 0, "opened fds for timed lock XNU semantics test");

  // XNU attempts acquisition before consulting the timeout, so an uncontended lock
  // succeeds even when the timespec has negative or out-of-range fields.
  const DTimespec unusual[] = {
      {-1, 0},
      {0, -1},
      {0, 1000000000},
  };
  const int cmds[] = {kCmdSetLkWTimeout, kCmdOfdSetLkWTimeout};
  for (int cmd : cmds) {
    for (size_t i = 0; i < sizeof unusual / sizeof unusual[0]; ++i) {
      const int64_t off = 192 + static_cast<int64_t>(i) * 8;
      DFlockTimeout ft{{off, 4, 0, kWrLck, SEEK_SET}, unusual[i]};
      auto r = trap::do_fcntl_lock(fd1, cmd, addr_of(&ft));
      char msg[96];
      snprintf(msg, sizeof msg, "cmd %d acquires uncontended lock with timespec (%lld, %lld)",
               cmd, static_cast<long long>(unusual[i].sec),
               static_cast<long long>(unusual[i].nsec));
      check(r.err == 0, msg);
      DFlock un{off, 4, 0, kUnLck, SEEK_SET};
      trap::do_fcntl_lock(fd1, cmd == kCmdSetLkWTimeout ? kCmdSetLk : kCmdOfdSetLk, addr_of(&un));
    }
  }

  // Contended OFD lock with negative timeout expires immediately with ETIMEDOUT.
  DFlock hold{192, 16, 0, kWrLck, SEEK_SET};
  check(trap::do_fcntl_lock(fd1, kCmdOfdSetLk, addr_of(&hold)).err == 0,
        "fd1 holds OFD write lock for negative timeout test");
  DFlockTimeout neg{{192, 16, 0, kWrLck, SEEK_SET}, {-1, 0}};
  const int before_neg = g_blocking_entries;
  check(trap::do_fcntl_lock(fd2, kCmdOfdSetLkWTimeout, addr_of(&neg)).err == d::ETIMEDOUT_ &&
            g_blocking_entries == before_neg,
        "contended F_OFD_SETLKWTIMEOUT with negative timeout returns ETIMEDOUT without sleeping");
  DFlock un{192, 16, 0, kUnLck, SEEK_SET};
  trap::do_fcntl_lock(fd1, kCmdOfdSetLk, addr_of(&un));

  close(fd1);
  close(fd2);
}

static void test_ofd_lock_semantics(const char* path) {
  int fd1 = open(path, O_RDWR);
  int fd2 = open(path, O_RDWR);
  check(fd1 >= 0 && fd2 >= 0, "opened two independent OFDs");

  // Acquire shared read lock on both OFDs.
  DFlock rd1{0, 32, 0, kRdLck, SEEK_SET};
  DFlock rd2{0, 32, 0, kRdLck, SEEK_SET};
  check(trap::do_fcntl_lock(fd1, kCmdOfdSetLk, addr_of(&rd1)).err == 0, "OFD1 acquires shared read");
  check(trap::do_fcntl_lock(fd2, kCmdOfdSetLk, addr_of(&rd2)).err == 0, "OFD2 coexists with shared read");

  // Write lock on overlapping range fails with EAGAIN.
  DFlock wr2{16, 32, 0, kWrLck, SEEK_SET};
  check(trap::do_fcntl_lock(fd2, kCmdOfdSetLk, addr_of(&wr2)).err == d::EAGAIN_,
        "OFD2 overlapping write lock returns EAGAIN");

  // Non-overlapping write lock succeeds.
  DFlock wr_far{64, 32, 0, kWrLck, SEEK_SET};
  check(trap::do_fcntl_lock(fd2, kCmdOfdSetLk, addr_of(&wr_far)).err == 0,
        "OFD2 non-overlapping write lock succeeds");

  // F_OFD_GETLK with F_UNLCK maps to F_RDLCK (XNU behavior): reports writer conflict on [64,96).
  DFlock q_unlk{64, 32, 0, kUnLck, SEEK_SET};
  check(trap::do_fcntl_lock(fd1, kCmdOfdGetLk, addr_of(&q_unlk)).err == 0 &&
            q_unlk.type == kWrLck && q_unlk.start == 64 && q_unlk.len == 32 && q_unlk.pid == -1,
        "F_OFD_GETLK with F_UNLCK reports conflicting writer with pid -1");

  // F_OFD_GETLK on free range returns F_UNLCK.
  DFlock q_free{128, 32, 0, kWrLck, SEEK_SET};
  check(trap::do_fcntl_lock(fd1, kCmdOfdGetLk, addr_of(&q_free)).err == 0 && q_free.type == kUnLck,
        "F_OFD_GETLK on unlocked range reports F_UNLCK");

  // Timed OFD write lock on contended range times out with ETIMEDOUT.
  DFlockTimeout ft{{0, 32, 0, kWrLck, SEEK_SET}, {0, 10000000}};  // 10 ms
  timespec t0{}, t1{};
  clock_gettime(CLOCK_MONOTONIC, &t0);
  auto tr = trap::do_fcntl_lock(fd2, kCmdOfdSetLkWTimeout, addr_of(&ft));
  clock_gettime(CLOCK_MONOTONIC, &t1);
  const int64_t elapsed_ns = (t1.tv_sec - t0.tv_sec) * 1000000000LL + (t1.tv_nsec - t0.tv_nsec);
  check(tr.err == d::ETIMEDOUT_ && elapsed_ns >= 5000000LL,
        "F_OFD_SETLKWTIMEOUT returns ETIMEDOUT after waiting");

  // Zero timeout fails immediately when contended without sleeping.
  DFlockTimeout ft_zero{{0, 32, 0, kWrLck, SEEK_SET}, {0, 0}};
  const int before_zero = g_blocking_entries;
  check(trap::do_fcntl_lock(fd2, kCmdOfdSetLkWTimeout, addr_of(&ft_zero)).err == d::ETIMEDOUT_ &&
            g_blocking_entries == before_zero,
        "F_OFD_SETLKWTIMEOUT with zero timeout returns ETIMEDOUT without sleeping");

  // Unlock OFD1; now OFD2 can acquire write lock via timed command immediately.
  DFlock un1{0, 32, 0, kUnLck, SEEK_SET};
  check(trap::do_fcntl_lock(fd1, kCmdOfdSetLk, addr_of(&un1)).err == 0, "OFD1 unlocks [0,32)");
  DFlockTimeout ft_ok{{0, 32, 0, kWrLck, SEEK_SET}, {1, 0}};
  check(trap::do_fcntl_lock(fd2, kCmdOfdSetLkWTimeout, addr_of(&ft_ok)).err == 0,
        "F_OFD_SETLKWTIMEOUT succeeds once conflict clears");

  // BlockingGuard tracking for F_OFD_SETLKW.
  const int before = g_blocking_entries;
  DFlock ok_w{160, 16, 0, kWrLck, SEEK_SET};
  check(trap::do_fcntl_lock(fd1, kCmdOfdSetLkW, addr_of(&ok_w)).err == 0 &&
            g_blocking_entries == before + 1 && g_blocking_exits == g_blocking_entries,
        "F_OFD_SETLKW enters and exits BlockingGuard");

  close(fd1);
  close(fd2);
}

static void test_posix_fork_contention(const char* path) {
  int fd = open(path, O_RDWR);
  check(fd >= 0, "opened fd for POSIX fork test");

  DFlock wr{0, 64, 0, kWrLck, SEEK_SET};
  check(trap::do_fcntl_lock(fd, kCmdSetLk, addr_of(&wr)).err == 0, "parent acquires POSIX write lock");

  pid_t child = fork();
  if (child == 0) {
    int cfd = open(path, O_RDWR);
    if (cfd < 0) _exit(10);
    DFlock q{0, 64, 0, kRdLck, SEEK_SET};
    auto r = trap::do_fcntl_lock(cfd, kCmdGetLk, addr_of(&q));
    if (r.err != 0 || q.type != kWrLck || q.pid != proc::guest_pid_of(getppid())) _exit(11);
    DFlock try_rd{0, 64, 0, kRdLck, SEEK_SET};
    if (trap::do_fcntl_lock(cfd, kCmdSetLk, addr_of(&try_rd)).err != d::EAGAIN_) _exit(12);
    DFlockTimeout ft{{0, 64, 0, kRdLck, SEEK_SET}, {0, 8000000}};  // 8 ms
    if (trap::do_fcntl_lock(cfd, kCmdSetLkWTimeout, addr_of(&ft)).err != d::ETIMEDOUT_) _exit(13);
    close(cfd);
    _exit(0);
  }
  int status = 0;
  waitpid(child, &status, 0);
  check(WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "child sees parent guest pid via F_GETLK, gets EAGAIN and ETIMEDOUT");

  // Release and verify F_SETLKW acquires cleanly.
  DFlock un{0, 64, 0, kUnLck, SEEK_SET};
  check(trap::do_fcntl_lock(fd, kCmdSetLk, addr_of(&un)).err == 0, "parent unlocks POSIX write lock");
  const int before = g_blocking_entries;
  DFlock rd{0, 64, 0, kRdLck, SEEK_SET};
  check(trap::do_fcntl_lock(fd, kCmdSetLkW, addr_of(&rd)).err == 0 &&
            g_blocking_entries == before + 1,
        "F_SETLKW acquires after unlock and enters BlockingGuard");

  close(fd);
}

static volatile sig_atomic_t g_usr1_hits = 0;
static volatile sig_atomic_t g_usr1_sets_guest_pending = 0;

static void test_usr1_handler(int) {
  ++g_usr1_hits;
  if (g_usr1_sets_guest_pending) g_sig_pending = 1;
}

struct WakeCtx {
  pthread_t target;
  int unlock_fd;
  bool unlock_after;
};

static void* wake_worker(void* arg) {
  auto* ctx = static_cast<WakeCtx*>(arg);
  timespec ts{0, 15000000};  // 15 ms
  nanosleep(&ts, nullptr);
  pthread_kill(ctx->target, SIGUSR1);
  if (ctx->unlock_after) {
    nanosleep(&ts, nullptr);
    DFlock un{0, 32, 0, kUnLck, SEEK_SET};
    trap::do_fcntl_lock(ctx->unlock_fd, kCmdOfdSetLk, addr_of(&un));
  }
  return nullptr;
}

static void test_timed_lock_interruption(const char* path) {
  int fd1 = open(path, O_RDWR);
  int fd2 = open(path, O_RDWR);
  check(fd1 >= 0 && fd2 >= 0, "opened fds for timed lock EINTR tests");
  if (fd1 < 0 || fd2 < 0) {
    if (fd1 >= 0) close(fd1);
    if (fd2 >= 0) close(fd2);
    return;
  }

  DFlock hold{0, 32, 0, kWrLck, SEEK_SET};
  check(trap::do_fcntl_lock(fd1, kCmdOfdSetLk, addr_of(&hold)).err == 0,
        "fd1 holds OFD write lock for EINTR tests");

  // 1. thread_ending() aborts contended timed lock immediately with EINTR without sleeping.
  g_thread_ending.store(true, std::memory_order_release);
  const int before_end = g_blocking_entries;
  DFlockTimeout ft_long{{0, 32, 0, kWrLck, SEEK_SET}, {5, 0}};
  check(trap::do_fcntl_lock(fd2, kCmdOfdSetLkWTimeout, addr_of(&ft_long)).err == d::EINTR_ &&
            g_blocking_entries == before_end,
        "contended F_OFD_SETLKWTIMEOUT returns EINTR immediately when thread_ending");
  g_thread_ending.store(false, std::memory_order_release);

  struct sigaction sa{}, old_sa{};
  sa.sa_handler = test_usr1_handler;
  sigemptyset(&sa.sa_mask);
  check(sigaction(SIGUSR1, &sa, &old_sa) == 0, "installed SIGUSR1 handler without SA_RESTART");

  // 2. Guest signal interrupting nanosleep returns EINTR promptly instead of waiting out 5 s.
  g_usr1_hits = 0;
  g_sig_pending = 0;
  g_usr1_sets_guest_pending = 1;
  WakeCtx w1{pthread_self(), fd1, false};
  pthread_t th1{};
  check(pthread_create(&th1, nullptr, wake_worker, &w1) == 0, "spawned guest-signal waker");
  timespec t0{}, t1{};
  clock_gettime(CLOCK_MONOTONIC, &t0);
  auto r_sig = trap::do_fcntl_lock(fd2, kCmdOfdSetLkWTimeout, addr_of(&ft_long));
  clock_gettime(CLOCK_MONOTONIC, &t1);
  pthread_join(th1, nullptr);
  const int64_t sig_ms =
      (t1.tv_sec - t0.tv_sec) * 1000LL + (t1.tv_nsec - t0.tv_nsec) / 1000000LL;
  check(r_sig.err == d::EINTR_ && sig_ms < 1000 && g_usr1_hits >= 1,
        "contended F_OFD_SETLKWTIMEOUT returns EINTR promptly on pending guest signal");
  g_sig_pending = 0;
  g_usr1_sets_guest_pending = 0;

  // 3. Host-internal EINTR (no pending guest signal, not ending) retries and acquires cleanly.
  g_usr1_hits = 0;
  WakeCtx w2{pthread_self(), fd1, true};
  pthread_t th2{};
  check(pthread_create(&th2, nullptr, wake_worker, &w2) == 0, "spawned host-signal + unlock waker");
  DFlockTimeout ft_retry{{0, 32, 0, kWrLck, SEEK_SET}, {2, 0}};
  auto r_ok = trap::do_fcntl_lock(fd2, kCmdOfdSetLkWTimeout, addr_of(&ft_retry));
  pthread_join(th2, nullptr);
  check(r_ok.err == 0 && g_usr1_hits >= 1,
        "host-internal EINTR without guest signal retries timed lock and acquires once unlocked");

  DFlock un2{0, 32, 0, kUnLck, SEEK_SET};
  trap::do_fcntl_lock(fd2, kCmdOfdSetLk, addr_of(&un2));
  sigaction(SIGUSR1, &old_sa, nullptr);
  close(fd1);
  close(fd2);
}

int main() {
  threads::t_constrained_worker = true;
  threads::g_blocking_enter = threads::test_enter;
  threads::g_blocking_leave = threads::test_leave;

  char path[256];
  int fd = make_temp_file(path, sizeof path);

  test_invalid_types_and_faults(fd);
  close(fd);

  test_timed_lock_xnu_semantics(path);
  test_ofd_lock_semantics(path);
  test_timed_lock_interruption(path);
  test_posix_fork_contention(path);

  unlink(path);
  if (failures) {
    fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  printf("all bsdlocktest checks passed\n");
  return 0;
}
