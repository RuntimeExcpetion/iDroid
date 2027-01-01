// SPDX-License-Identifier: GPL-3.0-or-later

// Exercise the SCM_RIGHTS transport even on hosts where pidfd_getfd works, and pidfd_getfd
// where Yama makes ikernel do without.
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/fileport.h"
#include "../../kernel/ipc.h"
#include "../../kernel/log.h"
#include "../../kernel/pidfd.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {
// signals.cpp's: no thread here is being ended by thread_terminate.
bool thread_ending() { return false; }
bool guest_signal_has_pending(ThreadHost*) { return false; }
extern "C" int idroid_guest_write(void* dst, const void* src, size_t n) {
  memcpy(dst, src, n);
  return 0;
}
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(t, attr, fn, arg);
}
namespace kevent {
void fd_duplicated(int, int) {}
void fd_gone(int) {}
}
namespace iosurface {
void port_gone(uint32_t) {}
}
namespace trap {
void necp_duplicated(int, int, bool, bool) {}
void net_fd_closed(int) {}
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (!n) return true;
  if (!vm::range_in_guest(src, n)) return false;
  iovec local{dst, n}, remote{reinterpret_cast<void*>(src), n};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (!n) return true;
  if (!vm::range_in_guest(dst, n)) return false;
  iovec local{const_cast<void*>(src), n}, remote{reinterpret_cast<void*>(dst), n};
  return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
}
}  // namespace idroid

using namespace idroid;

// Phones have no Yama. Where it is (CI's Ubuntu), fileport::init is told that it is not: a
// parent may take its children's descriptors all the same, and its children its own (PR_SET_PTRACER).
static bool no_yama;
static bool no_stat;  // no start time can be read
// What getpid says while it is not zero. The start time read for it is still this process's.
static pid_t other_pid;
extern "C" int __real_open(const char* path, int flags, ...);
extern "C" int __wrap_open(const char* path, int flags, ...) {
  va_list args;
  va_start(args, flags);
  const int mode = flags & O_CREAT ? va_arg(args, int) : 0;
  va_end(args);
  const bool stat = !strncmp(path, "/proc/", 6) && strstr(path, "/stat");
  if ((no_yama && !strcmp(path, "/proc/sys/kernel/yama/ptrace_scope")) || (no_stat && stat)) {
    errno = ENOENT;
    return -1;
  }
  return __real_open(other_pid && stat ? "/proc/self/stat" : path, flags, mode);
}
extern "C" pid_t __real_getpid();
extern "C" pid_t __wrap_getpid() { return other_pid ? other_pid : __real_getpid(); }

static pid_t child_process() {
  int task = ipc::task_create_for_spawn(101, ipc::current_task());
  assert(task >= 0);
  fileport::before_fork();
  pid_t child = fork();
  fileport::after_fork(child == 0);
  assert(child >= 0);
  if (!child) ipc::become_task(task);
  return child;
}

static void reap(pid_t child) {
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

// An inherited queue keeps the file alive after the sender exits. Reusing
// that queue must not let a stale key read or discard the next file.
static void sender_exit(int fd) {
  auto* key = shm::make<uint64_t>();
  pid_t child = child_process();
  if (!child) {
    *key = fileport::keep(fd);
    _exit(!*key);
  }
  reap(child);
  close(fd);
  fd = fileport::copy(*key);
  assert(fd >= 0 && lseek(fd, 0, SEEK_CUR) == 42);
  fileport::port_gone(*key);
  auto next = fileport::keep(fd);
  assert(next && next != *key);
  assert(fileport::copy(*key) < 0 && errno == EBADF);
  fileport::port_gone(*key);
  int copy = fileport::copy(next);
  assert(copy >= 0);
  close(copy);
  close(fd);
  fileport::port_gone(next);
  shm::free(key);
}

// With the relay enabled, both the local owner and the server hold a
// private copy. Their slots must be available to the child as guest fds.
static void reuse_relay_slots() {
  int p[2];
  assert(!pipe(p));
  auto key = fileport::keep(p[1]);
  assert(key);
  int limit = fcntl(p[1], F_DUPFD_CLOEXEC, fileport::kPrivate);
  assert(limit >= 0);
  pid_t child = child_process();
  if (!child) {
    int reused = 0;
    for (;;) {
      int fd = fcntl(p[1], F_DUPFD_CLOEXEC, fileport::kPrivate);
      assert(fd >= 0);
      if (fd > limit) break;
      assert(!fileport::is_internal_fd(fd));
      ++reused;
    }
    assert(reused >= 2);
    _exit(0);
  }
  reap(child);
  fileport::port_gone(key);
  close(limit);
  close(p[0]);
  close(p[1]);
}

static void read_only() {
  const char* dir = getenv("TMPDIR");
  if (!dir) dir = access("/tmp", W_OK) ? "/data/local/tmp" : "/tmp";
  char path[1024];
  snprintf(path, sizeof path, "%s/fileport-XXXXXX", dir);
  int tmp = mkstemp(path);
  assert(tmp >= 0);
  close(tmp);
  int fd = open(path, O_RDONLY);
  assert(fd >= 0 && !unlink(path) && lseek(fd, 137, SEEK_SET) == 137);
  // Exercise both the inherited queues and a private overflow queue.
  uint64_t keys[32];
  for (auto& key : keys) {
    key = fileport::keep(fd);
    assert(key);
  }
  pid_t child = child_process();
  if (!child) {
    close(fd);
    int a = fileport::copy(keys[0]), b = fileport::copy(keys[31]);
    assert(a >= 0 && b >= 0 && a != b);
    assert((fcntl(a, F_GETFL) & O_ACCMODE) == O_RDONLY);
    assert(lseek(a, 0, SEEK_CUR) == 137 && lseek(a, 42, SEEK_SET) == 42);
    assert(lseek(b, 0, SEEK_CUR) == 42);
    _exit(0);
  }
  reap(child);
  assert(lseek(fd, 0, SEEK_CUR) == 42);
  for (auto key : keys) {
    fileport::port_gone(key);
    assert(fileport::copy(key) < 0 && errno == EBADF);
  }
  sender_exit(fd);
}

// A child can send a socket, exit, and leave a valid port behind. Conversely
// the last send right can go away in a child while the creator keeps running.
static void lifetime(bool child_sends) {
  int pair[2];
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
  auto* key = shm::make<uint64_t>();
  if (!child_sends) {
    *key = fileport::keep(pair[0]);
    assert(*key);
  }
  pid_t child = child_process();
  if (child_sends && !child) {
    *key = fileport::keep(pair[0]);
    _exit(!*key);
  }
  close(pair[0]);
  if (child_sends) reap(child);
  if (child_sends || !child) {
    int a = fileport::copy(*key), b = fileport::copy(*key);
    assert(a >= 0 && b >= 0 && a != b);
    assert(write(a, "a", 1) == 1 && write(b, "b", 1) == 1);
    close(a);
    close(b);
    fileport::port_gone(*key);
    if (!child) _exit(0);
  }
  if (!child_sends) reap(child);
  char buf[2];
  assert(recv(pair[1], buf, sizeof buf, MSG_WAITALL) == 2 && buf[0] == 'a' && buf[1] == 'b');
  pollfd p{pair[1], POLLIN, 0};
  assert(poll(&p, 1, 3000) == 1 && read(pair[1], buf, 1) == 0);
  assert(fileport::copy(*key) < 0 && errno == EBADF);
  close(pair[1]);
  shm::free(key);
}

// A process loses its POSIX locks on a file when it closes *any* descriptor
// for that file, even when the guest still holds its original descriptor.
static void check_lock(int fd) {
  pid_t child = child_process();
  if (!child) {
    struct flock lock{};
    lock.l_type = F_WRLCK;
    assert(!fcntl(fd, F_GETLK, &lock));
    assert(lock.l_type == F_WRLCK && lock.l_pid == getppid());
    _exit(0);
  }
  reap(child);
}

// In the relay host, serving another process's requests opens and closes
// temporary descriptors in the same table as the SETEXEC caller.
static void relay_during_exec(uint64_t key, int first, int end) {
  int ready[2];
  assert(!pipe(ready));
  auto pipe_key = fileport::keep(ready[1]);
  assert(pipe_key);
  pid_t child = child_process();
  if (!child) {
    close(ready[1]);
    for (int i = 0; i < 4096; ++i) {
      int writer = fileport::copy(pipe_key);
      assert(writer >= 0);
      if (!i) assert(write(writer, "x", 1) == 1);
      close(writer);
    }
    _exit(0);
  }
  pollfd started{ready[0], POLLIN, 0};
  char c;
  assert(poll(&started, 1, 5000) == 1 && read(ready[0], &c, 1) == 1);
  // Leave lower slots free for the relay. Keep every installed descriptor
  // open until after the independent observer has checked the lock.
  for (int slot = first; slot < end; ++slot)
    assert(fileport::copy(key, nullptr, slot) == slot);
  reap(child);
  fileport::port_gone(pipe_key);
  close(ready[0]);
  close(ready[1]);
}

static int locked_file() {
  const char* dir = getenv("TMPDIR");
  if (!dir) dir = access("/tmp", W_OK) ? "/data/local/tmp" : "/tmp";
  char path[1024];
  snprintf(path, sizeof path, "%s/fileport-lock-XXXXXX", dir);
  int fd = mkstemp(path);
  assert(fd >= 0 && !unlink(path));
  struct flock lock{};
  lock.l_type = F_WRLCK;
  assert(!fcntl(fd, F_SETLK, &lock));
  return fd;
}

static void record_lock(bool relay = false) {
  int fd = locked_file();
  uint64_t keys[32];
  for (auto& key : keys) {
    key = fileport::keep(fd);
    assert(key);
  }
  check_lock(fd);
  // Receive into a specific vacant slot with lower gaps, using both the
  // shared queue and the overflow queue. No transient close may drop the lock.
  int spare = open("/dev/null", O_RDONLY);
  assert(spare >= 0);
  int target = fcntl(spare, F_DUPFD_CLOEXEC, 42);
  assert(target > spare);
  int overflow = fcntl(spare, F_DUPFD_CLOEXEC, 42);
  assert(overflow > target);
  close(spare);
  close(target);
  close(overflow);
  assert(fileport::copy(keys[0], nullptr, target) == target);
  assert(fcntl(spare, F_GETFD) < 0 && errno == EBADF);
  check_lock(fd);
  assert(fileport::copy(keys[31], nullptr, overflow) == overflow);
  check_lock(fd);
  constexpr int first = 256, end = 768;
  if (relay) relay_during_exec(keys[0], first, end);
  for (auto key : keys) fileport::port_gone(key);
  check_lock(fd);
  if (relay) {
    for (int slot = first; slot < end; ++slot) close(slot);
  }
  close(target);
  close(overflow);
  close(fd);
}

// The pid of a sender that is gone can be another process's by the time a receiver asks, or the
// receiver's own, with a file of its own at the number the port has. The receiver must not get
// that file, nor lose its lock on it because a copy was made and closed.
static void pid_reused(bool relay, bool to_receiver) {
  int pair[2], other = locked_file();
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
  struct Shared {
    uint64_t key;
    std::atomic<int> number, ready;
  };
  auto* s = shm::make<Shared>();
  pid_t next = to_receiver ? getpid() : child_process();
  if (!next) {
    while (!s->number) usleep(1000);
    assert(dup2(other, s->number) == s->number);
    s->ready = 1;
    while (true) pause();
  }
  usleep(50000);  // start times count in hundredths of a second
  pid_t child = child_process();
  if (!child) {
    // The numbers from here on are free in the other process.
    for (int i = 0; i < 64; ++i) assert(fcntl(pair[0], F_DUPFD, fileport::kPrivate) >= 0);
    other_pid = next;
    s->key = fileport::keep(pair[0]);
    other_pid = 0;
    assert(s->key);
    int fd = fileport::kPrivate;
    while (fileport::is_endpoint(fd) || !fileport::is_internal_fd(fd)) ++fd;
    s->number = fd;
    _exit(0);
  }
  reap(child);
  const int number = s->number;
  if (to_receiver) assert(fcntl(number, F_GETFD) < 0 && dup2(other, number) == number);
  else while (!s->ready) usleep(1000);
  int fd = fileport::copy(s->key);
  if (relay) {
    char c;
    assert(fd >= 0 && write(fd, "a", 1) == 1);
    assert(recv(pair[1], &c, 1, MSG_DONTWAIT) == 1 && c == 'a');
    close(fd);
  } else {
    assert(fd < 0 && errno == ESRCH);
  }
  check_lock(other);
  fileport::port_gone(s->key);
  check_lock(other);
  if (to_receiver) {
    close(number);
  } else {
    kill(next, SIGKILL);
    assert(waitpid(next, nullptr, 0) == next);
  }
  for (int f : {pair[0], pair[1], other}) close(f);
  shm::free(s);
}

// Without its start time a process is not known: no port is made, and none is taken from it.
static void no_start_time() {
  int fd = open("/dev/null", O_RDONLY);
  auto* s = shm::make<uint64_t>(2);
  pid_t child = child_process();
  if (!child) {
    no_stat = true;
    assert(!fileport::keep(fd) && errno == ENOENT);
    no_stat = false;
    s[1] = fileport::keep(fd);
    __atomic_store_n(s, 1, __ATOMIC_RELEASE);
    while (true) pause();
  }
  while (!__atomic_load_n(s, __ATOMIC_ACQUIRE)) {
    assert(!waitpid(child, nullptr, WNOHANG));
    usleep(1000);
  }
  no_stat = true;
  assert(s[1] && fileport::copy(s[1]) < 0 && errno == ESRCH);
  no_stat = false;
  int copy = fileport::copy(s[1]);
  assert(copy >= 0);
  fileport::port_gone(s[1]);
  kill(child, SIGKILL);
  assert(waitpid(child, nullptr, 0) == child);
  close(copy);
  close(fd);
  shm::free(s);
}

// Hosts before Linux 5.6 and Android 12 have no pidfd_getfd, and Yama's ptrace_scope 2 and 3
// allow it only on the process itself.
static bool takes_from_child() {
  pid_t child = fork();
  assert(child >= 0);
  if (!child) while (true) pause();
  int fd = pidfd::duplicate(child, kLogFd);
  if (fd >= 0) close(fd);
  kill(child, SIGKILL);
  assert(waitpid(child, nullptr, 0) == child);
  return fd >= 0;
}

// Lower limits only in a disposable child. Raising the hard limit depends
// on capabilities, not the uid. Exercise both possible outcomes.
static void limits(rlim_t soft, rlim_t hard) {
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    rlimit initial{soft, hard}, was, now;
    assert(!setrlimit(RLIMIT_NOFILE, &initial));
    assert(fileport::raise_open_files(was, now));
    assert(was.rlim_cur == soft && was.rlim_max == hard);
    assert(now.rlim_max == hard || now.rlim_max == fileport::kOpenFiles);
    assert(now.rlim_cur == (now.rlim_max < fileport::kOpenFiles ? now.rlim_max : fileport::kOpenFiles));
    log_init();
    assert(fcntl(kLogFd, F_GETFD) >= 0);
    ipc::init(100);
    fileport::init();
    if (now.rlim_cur > fileport::kPrivate) {
      assert(fileport::is_endpoint(fileport::kPrivate));
      read_only();
    } else {
      int fd = open("/dev/null", O_RDONLY);
      assert(fd >= 0 && !fileport::keep(fd) && errno == EINVAL);
    }
    _exit(0);
  }
  reap(child);
}

int main() {
  rlimit was, now;
  assert(fileport::raise_open_files(was, now));
  if (was.rlim_cur >= fileport::kOpenFiles)
    assert(now.rlim_cur == was.rlim_cur && now.rlim_max == was.rlim_max);
  shm::init();
  limits(1024, 1024);
  if (now.rlim_max >= 4096) limits(512, 4096);
  if (now.rlim_max >= fileport::kOpenFiles) limits(1024, fileport::kOpenFiles);
  log_init();
  pid_t child = fork();
  assert(child >= 0);
  if (!child) {
    ipc::init(100);
    fileport::init();
    read_only();
    record_lock();
    lifetime(false);
    _exit(0);
  }
  reap(child);
  if (takes_from_child()) {
    child = fork();
    assert(child >= 0);
    if (!child) {
      no_yama = true;
      prctl(PR_SET_PTRACER, PR_SET_PTRACER_ANY);  // children may take this process's files too
      ipc::init(100);
      fileport::init();
      lifetime(false);
      for (bool to_receiver : {false, true}) pid_reused(false, to_receiver);
      no_start_time();
      _exit(0);
    }
    reap(child);
  } else {
    puts("fileporttest: no pidfd_getfd, only the relay is tested");
  }
  ipc::init(100);
  fileport::init(false);
  reuse_relay_slots();
  read_only();
  lifetime(false);
  lifetime(true);
  for (bool to_receiver : {false, true}) pid_reused(true, to_receiver);
  record_lock(true);

  // A long-lived port must survive more creations than the table has slots.
  int fd = open("/dev/null", O_RDONLY);
  auto first = fileport::keep(fd);
  assert(first);
  for (int i = 0; i < 4100; ++i) {
    auto key = fileport::keep(fd);
    assert(key && key != first);
    fileport::port_gone(key);
  }
  int last = fileport::copy(first);
  assert(last >= 0);
  fileport::port_gone(first);
  close(last);
  close(fd);
  puts("fileporttest: ok");
  fflush(stdout);
  // As in ikernel, terminate the detached IPC and relay threads with the
  // process before C++ teardown can destroy the locks they still use.
  _exit(0);
}
