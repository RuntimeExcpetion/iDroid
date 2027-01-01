// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the calls that write a file out: fsync, fsync_nocancel, fdatasync and fcntl's
// F_FULLFSYNC and F_BARRIERFSYNC flush it on the host, and say so when the host could not.
//   scripts/test-host.sh
#include "syscalls.h"

#include <utility>

#include "../../kernel/threads.h"

namespace {
constexpr uint64_t kFullFsync = 51, kBarrierFsync = 85;  // <sys/fcntl.h>
int g_flushes, g_errno, g_interrupts;
bool g_given_up, g_place_held;

int answer(int fd) {
  ++g_flushes;
  if (!g_given_up) g_place_held = true;
  if (g_interrupts && g_interrupts--) {
    errno = EINTR;
    return -1;
  }
  // As Linux does through an O_PATH descriptor.
  errno = fcntl(fd, F_GETFL) & O_PATH ? EBADF : g_errno;
  return errno ? -1 : 0;
}
}  // namespace
extern "C" int __wrap_fsync(int fd) { return answer(fd); }
extern "C" int __wrap_fdatasync(int fd) { return answer(fd); }

int main() {
  start("fsynctest");
  char name[600];
  snprintf(name, sizeof name, "%s/file", path::root());
  const int file = open(name, O_RDWR | O_CREAT | O_CLOEXEC, 0600), folder = open(path::root(), O_RDONLY | O_CLOEXEC);
  // As a program opens them: O_EVTONLY, which searchd flushes its index's folders through.
  const uint64_t text = guest_pages(vm::kPage);
  const auto event_only = [&](const char* path) {
    return static_cast<int>(result(call(B_open, put_text(text, path), darwin::O_EVTONLY_)));
  };
  const int file_event = event_only("/file"), folder_event = event_only("/");
  const int device = open("/dev/null", O_RDWR | O_CLOEXEC);
  int pipes[2], sockets[2];
  if (file < 0 || folder < 0 || file_event < 0 || folder_event < 0 || device < 0 || pipe(pipes) || socketpair(AF_UNIX, SOCK_STREAM, 0, sockets)) {
    perror("set-up");
    return 1;
  }
  const struct {
    const char* what;
    int n;
    uint64_t command;
    int no_file;  // the answer of a pipe and of a socket
  } calls[] = {{"fsync", B_fsync, 0, darwin::EINVAL_},
               {"fsync_nocancel", B_fsync_nocancel, 0, darwin::EINVAL_},
               {"fdatasync", B_fdatasync, 0, darwin::EINVAL_},
               {"F_FULLFSYNC", B_fcntl, kFullFsync, darwin::EBADF_},
               {"F_BARRIERFSYNC", B_fcntl_nocancel, kBarrierFsync, darwin::EBADF_}};
  for (const auto& c : calls) {
    const auto flush = [&](int fd) {
      g_flushes = 0;
      return result(call(c.n, static_cast<uint64_t>(fd), c.command));
    };
    printf("%s\n", c.what);
    expect("a file", flush(file), 0);
    expect("the host's flushes of it", g_flushes, 1);
    expect("a folder", flush(folder), 0);
    expect("the host's flushes of it", g_flushes, 1);
    // Linux refuses to flush them: answered as a success all the same.
    expect("an O_EVTONLY descriptor of a file", flush(file_event), 0);
    expect("an O_EVTONLY descriptor of a folder", flush(folder_event), 0);
    g_interrupts = 2;
    expect("a flush that signals interrupt", flush(file), 0);
    expect("the host's flushes of it", g_flushes, 3);
    for (const auto& [host, guest] : {std::pair<int, int>{EIO, 5}, {ENOSPC, 28}, {EDQUOT, 69}}) {
      g_errno = host;
      expect("a disk that failed", flush(file), -guest);
    }
    g_errno = EINVAL;
    expect("a file system that has nothing to write out", flush(file), 0);
    g_errno = 0;
    expect("a pipe", flush(pipes[0]), -c.no_file);
    expect("a socket", flush(sockets[0]), -c.no_file);
    expect("no descriptor", flush(-1), -darwin::EBADF_);
    expect("a device", flush(device), 0);
    expect("the host's flushes of it", g_flushes, 0);

    // A pool's thread gives up its place for as long as the disk takes.
    threads::g_blocking_enter = [](bool* active) { g_given_up = *active = true; };
    threads::g_blocking_leave = [](bool) { g_given_up = false; };
    threads::t_constrained_worker = true;
    g_place_held = false;
    expect("a pool's thread", flush(file), 0);
    expect("its place held in the flush", g_place_held, false);
    expect("its place given up afterwards", g_given_up, false);
    threads::t_constrained_worker = false;
  }
  return finish();
}
