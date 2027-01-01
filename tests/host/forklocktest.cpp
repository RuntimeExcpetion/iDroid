// SPDX-License-Identifier: GPL-3.0-or-later

// fork_guest holds the locks of many parts of the kernel over the host's fork. The watcher thread
// that closes a dropped file port's descriptor takes Wi-Fi's lock under the file ports' lock, so
// fork_guest has to take these two in the same order. The test stops the watcher between its two
// locks until the fork has come to the file ports' lock: with the other order both wait for ever.
//   scripts/test-host.sh
#include <pthread.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <climits>
#include <cstdio>
#include <thread>

#include "../../kernel/proc.cpp"

// The parts of fork_guest that this test does not use.
namespace idroid {
bool thread_ending() { return false; }
bool guest_signal_has_pending(ThreadHost*) { return false; }
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(t, attr, fn, arg);
}
void probes_before_fork() {}
void probes_after_fork() {}
namespace start_order { void after_fork() {} void begin(const char*) {} void end() {} }
namespace battery { void before_fork() {} void after_fork(bool) {} }
namespace bluetooth::audio { void closed(int) {} void reset_after_fork() {} }
namespace gpu { void before_fork() {} void after_fork(bool) {} }
namespace iosurface { void before_fork() {} void after_fork(bool) {} void port_gone(uint32_t) {} }
namespace kevent {
void before_fork() {}
void after_fork(bool) {}
void fd_duplicated(int, int) {}
void fd_gone(int) {}
void wake_timers() {}
bool watch_network(int) { return false; }
}
namespace loader { void stop_cache_prefetch() {} }
namespace mig { void before_fork() {} void after_fork(bool) {} }
namespace path { const char* root() { return "/"; } void fork_child() {} }
namespace sandbox { void before_fork() {} void after_fork(bool) {} }
namespace sysv_shm {
void before_fork() {}
void after_fork(bool) {}
bool inherit_locked(int32_t, int32_t) { return false; }  // as when memory is short
void release(int32_t) {}
}
namespace torch { void before_fork() {} void after_fork(bool) {} }
namespace trap {
bool copy_in(void*, uint64_t, size_t) { return false; }
bool copy_out(uint64_t, const void*, size_t) { return false; }
uint32_t net_ipv4_source() { return 0; }
uint32_t received_persona(uint32_t sent) { return sent; }
void codesign_before_fork() {}
void codesign_after_fork(bool) {}
void open_before_fork() {}
void open_after_fork(bool) {}
void reset_fd_slots_after_fork() {}
}
namespace vm {
void before_fork() {}
void after_fork() {}
void share_before_fork() {}
void share_after_fork() {}
}
}  // namespace idroid

using namespace idroid;

static void fail(const char* why) {
  printf("FAILED: %s\n", why);
  fflush(stdout);
  _exit(1);
}

static bool wait_for(const std::atomic<bool>& flag, int seconds) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
  while (!flag) {
    if (std::chrono::steady_clock::now() > end) return false;
    usleep(1000);
  }
  return true;
}

static std::atomic<bool> closing, forking, forked, reaped, closed;

// The watcher closes the descriptor: it holds the file ports' lock and is about to take Wi-Fi's.
extern "C" void __real__ZN6idroid4wifi12on_fd_closedEi(int fd);
extern "C" void __wrap__ZN6idroid4wifi12on_fd_closedEi(int fd) {
  closing = true;
  if (!wait_for(forking, 10)) fail("the fork did not come to the file ports' lock");
  __real__ZN6idroid4wifi12on_fd_closedEi(fd);
  closed = true;
}

// The fork is about to wait for the file ports' lock.
extern "C" void __real__ZN6idroid8fileport11before_forkEv();
extern "C" void __wrap__ZN6idroid8fileport11before_forkEv() {
  forking = true;
  __real__ZN6idroid8fileport11before_forkEv();
}

// Takes the locks on another thread, which waits for ever if the fork left one held. INT_MAX is
// nobody's descriptor: is_internal_fd answers for fileport's own endpoints without a lock.
static void check_locks_free(const char* fileport_held, const char* wifi_held) {
  static std::atomic<bool> fileport_free, wifi_free;
  fileport_free = wifi_free = false;
  std::thread([] { fileport::is_internal_fd(INT_MAX); fileport_free = true; }).detach();
  std::thread([] { wifi::is_internal_fd(INT_MAX); wifi_free = true; }).detach();
  if (!wait_for(fileport_free, 5)) fail(fileport_held);
  if (!wait_for(wifi_free, 5)) fail(wifi_held);
}

static void reap(pid_t child, const char* why) {
  int status;
  if (child < 0 || waitpid(child, &status, 0) != child || status) fail(why);
}

int main() {
  alarm(60);
  // As main.cpp does: file ports use descriptors from kPrivate up, and their queue some from 2048
  // up, while a shell often allows only 1024.
  rlimit was, now;
  constexpr rlim_t kNeeded = 2048 + 16;
  if (!fileport::raise_open_files(was, now)) fail("cannot read the open-file limit");
  if (now.rlim_cur < kNeeded) {
    printf("FAILED: this test needs %llu open files, the limit is %llu (hard limit %llu)\n",
           static_cast<unsigned long long>(kNeeded), static_cast<unsigned long long>(now.rlim_cur),
           static_cast<unsigned long long>(now.rlim_max));
    return 1;
  }
  log_init();
  shm::init();
  proc::init_first(1);
  ipc::init(1);
  wifi::init();
  fileport::init();

  int pair[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair)) fail("socketpair");
  const uint64_t key = fileport::keep(pair[0]);
  if (!key) fail("no file port");
  // Another process drops the port's last right, so this one's watcher closes the descriptor.
  const pid_t other = ::fork();
  if (!other) {
    fileport::port_gone(key);
    _exit(0);
  }
  reap(other, "the process that drops the port");
  if (!wait_for(closing, 10)) fail("the watcher did not close the descriptor");

  std::thread([] {
    const pid_t child = proc::fork_guest();
    if (!child) {
      alarm(10);
      check_locks_free("the forked child has the file ports' lock held",
                       "the forked child has Wi-Fi's lock held");
      _exit(0);
    }
    forked = true;
    reap(child, "the forked child");
    reaped = true;
  }).detach();
  if (!wait_for(forked, 10)) fail("fork and the closing of a file port wait for each other");
  if (!wait_for(closed, 10)) fail("the descriptor was not closed");
  if (!wait_for(reaped, 20)) fail("the forked child did not end");
  puts("ok fork while a file port's descriptor is closed");

  if (proc::fork_guest(2) != -1 || errno != ENOMEM) fail("a fork without memory has to fail");
  check_locks_free("a refused fork leaves the file ports' lock held",
                   "a refused fork leaves Wi-Fi's lock held");
  puts("ok a refused fork gives the locks back");
  puts("done");
  fflush(stdout);
  _exit(0);
}
