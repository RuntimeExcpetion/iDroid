// SPDX-License-Identifier: GPL-3.0-or-later

// Interrupt a real SCM_RIGHTS handoff while a simulated decoder owns
// the buffer. The next pool user overwrites both planes on return.
#include "../../kernel/fsevents.h"
#include "../../kernel/video_surface.h"
#include "../../kernel/fileport.h"
#include "../../kernel/trap.h"

#include <fcntl.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <thread>

using namespace idroid::avc;

// fsevents.cpp's: no descriptor here is a watcher.
uint64_t idroid::fsevents::watcher(int) { return 0; }

static std::atomic<int> g_signals{0};
static void on_sigusr1(int) { g_signals.fetch_add(1, std::memory_order_relaxed); }

enum class End {
  Normal,
  AckInterrupted,
  AckSplitInterrupted,
  AckPartialTimeout,
  AckTimeoutInterrupted,
  BeforeClaim,
  BetweenPlanes,
  Timeout,
  Fork
};

static bool wait_for_signals(int target) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline) {
    if (g_signals.load(std::memory_order_acquire) >= target) return true;
    std::this_thread::yield();
  }
  return g_signals.load(std::memory_order_acquire) >= target;
}

static bool wait_for_socket_drained(int fd) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline) {
    int avail = -1;
    if (ioctl(fd, FIONREAD, &avail) == 0 && avail == 0) return true;
    std::this_thread::yield();
  }
  return false;
}

static bool thread_is_sleeping(int tid) {
  char path[64];
  snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
  int fd = open(path, O_RDONLY);
  if (fd < 0) return false;
  char buf[512];
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  if (n <= 0) return false;
  buf[n] = '\0';
  const char* rparen = strrchr(buf, ')');
  return rparen && rparen[1] == ' ' && rparen[2] == 'S';
}

static bool wait_thread_sleeping(int tid) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
  while (std::chrono::steady_clock::now() < deadline) {
    if (thread_is_sleeping(tid)) return true;
    struct timespec ts{0, 200 * 1000};
    nanosleep(&ts, nullptr);
  }
  return false;
}

static void transfer(End end) {
  const bool intr = end == End::AckInterrupted || end == End::AckSplitInterrupted ||
                    end == End::AckTimeoutInterrupted;
  const bool want_complete =
      end == End::Normal || end == End::AckInterrupted || end == End::AckSplitInterrupted;
  struct sigaction old_sa{};
  if (intr) {
    g_signals.store(0, std::memory_order_relaxed);
    struct sigaction sa{};
    sa.sa_handler = on_sigusr1;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // omit SA_RESTART so recv returns EINTR
    assert(!sigaction(SIGUSR1, &sa, &old_sa));
  }
  int link[2];
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, link));
  int ram = static_cast<int>(syscall(SYS_memfd_create, "test", 1));
  assert(ram >= 0 && !ftruncate(ram, 16));
  std::atomic<bool> reused{false};
  std::atomic<pthread_t> guest_tid{};
  std::atomic<int> guest_linux_tid{0};
  std::atomic<bool> tid_ready{false};
  std::atomic<int64_t> elapsed_ms{0};
  if (end == End::Timeout || end == End::AckPartialTimeout || end == End::AckTimeoutInterrupted) {
    timeval timeout{0, 100000};
    assert(!setsockopt(link[0], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout));
  }
  std::thread guest([&] {
    guest_tid.store(pthread_self(), std::memory_order_release);
    guest_linux_tid.store(static_cast<int>(syscall(SYS_gettid)), std::memory_order_release);
    tid_ready.store(true, std::memory_order_release);
    auto start = std::chrono::steady_clock::now();
    auto result = write_surface(link[0], ram, 4, 8);
    elapsed_ms.store(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start)
            .count(),
        std::memory_order_release);
    assert(result == (want_complete ? Transfer::Complete : Transfer::Failed));
    assert(pwrite(ram, "new", 3, 4) == 3 && pwrite(ram, "new", 3, 12) == 3);
    reused = true;
  });
  while (!tid_ready.load(std::memory_order_acquire)) std::this_thread::yield();

  // Fork after sendmsg but before recvmsg, so only the guest's pipe ends
  // exist in our fd table. Keep the child alive until the transfer returns.
  int gate[2];
  pid_t child = -1;
  if (end == End::Fork) {
    pollfd ready{link[1], POLLIN, 0};
    assert(poll(&ready, 1, 3000) == 1);
    assert(!pipe(gate));
    idroid::trap::open_before_fork();
    child = fork();
    idroid::trap::open_after_fork(child == 0);
    assert(child >= 0);
    if (!child) {
      close(gate[1]);
      char byte;
      _exit(read(gate[0], &byte, 1) == 0 ? 0 : 1);
    }
    close(gate[0]);
  }

  uint8_t bytes[9];
  iovec io{bytes, sizeof bytes};
  int fds[2];
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof fds)]{};
  msghdr msg{};
  msg.msg_iov = &io;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof control;
  assert(recvmsg(link[1], &msg, MSG_WAITALL) == sizeof bytes);
  auto hdr = CMSG_FIRSTHDR(&msg);
  assert(hdr && hdr->cmsg_type == SCM_RIGHTS && hdr->cmsg_len == CMSG_LEN(sizeof fds));
  memcpy(fds, CMSG_DATA(hdr), sizeof fds);
  assert(bytes[0] == 1 && bytes[4] == 4 && bytes[8] == 8);
  uint8_t token;
  if (end == End::BeforeClaim) {
    shutdown(link[0], SHUT_RDWR);
    guest.join();
    assert(read(fds[0], &token, 1) == 0);
  } else {
    assert(read(fds[0], &token, 1) == 1 && token == 1);
    assert(pwrite(fds[1], "old", 3, 4) == 3);
    if (end == End::BetweenPlanes || end == End::Fork) shutdown(link[0], SHUT_RDWR);
    if (!want_complete && end != End::AckTimeoutInterrupted && end != End::AckPartialTimeout) {
      usleep(end == End::Timeout ? 200000 : 30000);
      assert(!reused);
    }
    assert(pwrite(fds[1], "old", 3, 12) == 3);
  }
  if (end == End::AckInterrupted) {
    // Wait until the guest has entered blocking recv() before sending a single SIGUSR1 so
    // signals cannot coalesce and the interrupt is guaranteed to hit the ack receive path.
    const int tid = guest_linux_tid.load(std::memory_order_acquire);
    assert(wait_for_socket_drained(link[1]));
    assert(tid > 0 && wait_thread_sleeping(tid));
    assert(!reused);
    assert(!pthread_kill(guest_tid.load(std::memory_order_acquire), SIGUSR1));
    assert(wait_for_signals(1) && !reused);
    assert(wait_thread_sleeping(tid) && !reused);
  } else if (end == End::AckSplitInterrupted) {
    const int tid = guest_linux_tid.load(std::memory_order_acquire);
    uint32_t ack = __builtin_bswap32(1u);
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&ack);
    assert(write(link[1], p, 2) == 2);
    // Wait until guest has consumed the first 2 bytes and re-entered recv() before interrupting.
    assert(wait_for_socket_drained(link[0]));
    assert(tid > 0 && wait_thread_sleeping(tid));
    assert(!pthread_kill(guest_tid.load(std::memory_order_acquire), SIGUSR1));
    assert(wait_for_signals(1) && !reused);
    assert(wait_thread_sleeping(tid) && !reused);
    assert(write(link[1], p + 2, 2) == 2);
  } else if (end == End::AckPartialTimeout) {
    // Close fence ends before dripping partial ack bytes so write_surface exits promptly on
    // timeout. With a 100ms SO_RCVTIMEO, sending 1 byte every 60ms finishes in 180ms if each
    // partial read resets SO_RCVTIMEO, but must time out around 100ms with deadline tracking.
    close(fds[0]);
    close(fds[1]);
    fds[0] = fds[1] = -1;
    uint32_t ack = __builtin_bswap32(1u);
    const uint8_t* p = reinterpret_cast<const uint8_t*>(&ack);
    for (int i = 0; i < 4 && !reused; ++i) {
      if (write(link[1], p + i, 1) != 1) break;
      usleep(60000);
    }
  } else if (end == End::AckTimeoutInterrupted) {
    // Close fence ends before the interrupt storm so write_surface exits as soon
    // as recv() times out instead of blocking in poll() until this loop finishes.
    close(fds[0]);
    close(fds[1]);
    fds[0] = fds[1] = -1;
    // Repeatedly interrupt a 100ms recv timeout; retries must not reset the deadline.
    for (int i = 0; i < 12 && !reused; ++i) {
      usleep(35000);
      if (reused) break;
      pthread_kill(guest_tid.load(std::memory_order_acquire), SIGUSR1);
    }
    assert(wait_for_signals(1));
  }
  if (fds[0] >= 0) close(fds[0]);
  if (fds[1] >= 0) close(fds[1]);
  if (child > 0) {
    for (int i = 0; !reused && i < 200; ++i) usleep(10000);
    int status;
    bool completed = reused && waitpid(child, &status, WNOHANG) == 0;
    close(gate[1]);
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(completed);
  }
  if (end == End::Normal || end == End::AckInterrupted) {
    uint32_t ack = __builtin_bswap32(1u);
    assert(write(link[1], &ack, sizeof ack) == sizeof ack);
  }
  if (guest.joinable()) guest.join();
  if (end == End::AckTimeoutInterrupted || end == End::AckPartialTimeout) {
    // Ensure the 100ms deadline fired promptly (without deadline tracking, repeated EINTR
    // pushes exit past 400ms and dripped 1-byte acks every 60ms complete at ~180ms as Complete)
    // and that the original SO_RCVTIMEO was restored on link[0].
    assert(elapsed_ms.load(std::memory_order_acquire) < 250);
    timeval after{};
    socklen_t len = sizeof after;
    assert(!getsockopt(link[0], SOL_SOCKET, SO_RCVTIMEO, &after, &len));
    assert(after.tv_sec == 0 && after.tv_usec == 100000);
  }
  if (intr) assert(!sigaction(SIGUSR1, &old_sa, nullptr));
  char plane[3];
  for (int pos : {4, 12}) assert(pread(ram, plane, 3, pos) == 3 && !memcmp(plane, "new", 3));
  close(ram);
  close(link[0]);
  close(link[1]);
}

int main() {
  rlimit files;
  assert(!getrlimit(RLIMIT_NOFILE, &files));
  if (files.rlim_cur < idroid::fileport::kPrivate + 2) {
    files.rlim_cur = idroid::fileport::kPrivate + 2;
    assert(!setrlimit(RLIMIT_NOFILE, &files));
  }
  for (End end : {End::Normal, End::AckInterrupted, End::AckSplitInterrupted,
                  End::AckPartialTimeout, End::AckTimeoutInterrupted, End::BeforeClaim,
                  End::BetweenPlanes, End::Timeout, End::Fork})
    transfer(end);
  puts("ok video surface cancellation");
}
