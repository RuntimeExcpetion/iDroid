# SPDX-License-Identifier: GPL-3.0-or-later

import os
import shutil
import subprocess
import sys
import tempfile
import unittest

REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))

PORTABLE_TEST = r"""
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include "fileport_io.h"

namespace io = idroid::fileport_io;

int main() {
  int fds[2];
#ifdef __linux__
  assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, fds) == 0);
#else
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
#endif

  // Basic send/receive with SCM_RIGHTS succeeds under a shared deadline.
  int payload_fd = open("/dev/null", O_RDONLY);
  assert(payload_fd >= 0);
  uint32_t out_val = 0x12345678u;
  iovec s_iov{&out_val, sizeof out_val};
  alignas(cmsghdr) char s_ctrl[CMSG_SPACE(sizeof(int))]{};
  msghdr s_msg{};
  s_msg.msg_iov = &s_iov;
  s_msg.msg_iovlen = 1;
  s_msg.msg_control = s_ctrl;
  s_msg.msg_controllen = sizeof s_ctrl;
  auto* c = CMSG_FIRSTHDR(&s_msg);
  c->cmsg_level = SOL_SOCKET;
  c->cmsg_type = SCM_RIGHTS;
  c->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(c), &payload_fd, sizeof(int));

  const int64_t deadline = io::deadline_after(500'000LL);
  assert(io::sendmsg_deadline(fds[0], &s_msg, 0, deadline) == sizeof out_val);
  close(payload_fd);

  uint32_t in_val = 0;
  iovec r_iov{&in_val, sizeof in_val};
  alignas(cmsghdr) char r_ctrl[CMSG_SPACE(sizeof(int))]{};
  msghdr r_msg{};
  r_msg.msg_iov = &r_iov;
  r_msg.msg_iovlen = 1;
  r_msg.msg_control = r_ctrl;
  r_msg.msg_controllen = sizeof r_ctrl;
  assert(io::recvmsg_deadline(fds[1], &r_msg, 0, deadline) == sizeof in_val);
  assert(in_val == out_val);
  auto* rc = CMSG_FIRSTHDR(&r_msg);
  assert(rc && rc->cmsg_level == SOL_SOCKET && rc->cmsg_type == SCM_RIGHTS);
  int got_fd = -1;
  memcpy(&got_fd, CMSG_DATA(rc), sizeof got_fd);
  assert(got_fd >= 0);
  close(got_fd);

  // An empty peer times out with EAGAIN within the deadline instead of hanging.
  uint32_t empty = 0;
  iovec e_iov{&empty, sizeof empty};
  msghdr e_msg{};
  e_msg.msg_iov = &e_iov;
  e_msg.msg_iovlen = 1;
  const int64_t t0 = io::monotonic_us();
  const int64_t short_deadline = io::deadline_after(40'000LL);
  errno = 0;
  assert(io::recvmsg_deadline(fds[1], &e_msg, 0, short_deadline) == -1);
  assert(errno == EAGAIN);
  const int64_t elapsed_us = io::monotonic_us() - t0;
  assert(elapsed_us >= 30'000LL && elapsed_us < 250'000LL);

  // Deadline 0 (used on clock failure) fails immediately with EAGAIN.
  errno = 0;
  assert(io::recvmsg_deadline(fds[1], &e_msg, 0, 0) == -1);
  assert(errno == EAGAIN);
  errno = 0;
  assert(io::sendmsg_deadline(fds[0], &e_msg, 0, 0) == -1);
  assert(errno == EAGAIN);

  close(fds[0]);
  close(fds[1]);
  puts("fileport_io portable: ok");
  return 0;
}
"""

WRAP_TEST = r"""
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/socket.h>
#include <unistd.h>

#include "fileport_io.h"

namespace io = idroid::fileport_io;

namespace {
int g_target_fd = 777;
int g_send_calls = 0;
int g_recv_calls = 0;
int g_poll_calls = 0;
int g_send_eintr_left = 0;
int g_recv_eintr_left = 0;
int g_poll_eintr_left = 0;
bool g_send_forever_eintr = false;
bool g_recv_forever_eintr = false;
bool g_send_eagain = false;
bool g_recv_eagain = false;
int g_send_delay_us = 0;
int g_recv_delay_us = 0;
int g_poll_delay_us = 0;
int g_last_poll_timeout = -1;
int g_first_recv_poll_timeout = -1;
bool g_all_poll_nonincreasing = true;
bool g_seen_dontwait = true;
}  // namespace

extern "C" ssize_t __real_sendmsg(int, const struct msghdr*, int);
extern "C" ssize_t __wrap_sendmsg(int fd, const struct msghdr* msg, int flags) {
  if (fd != g_target_fd) return __real_sendmsg(fd, msg, flags);
  ++g_send_calls;
  if (!(flags & MSG_DONTWAIT)) g_seen_dontwait = false;
  if (g_send_forever_eintr || g_send_eintr_left > 0) {
    if (g_send_eintr_left > 0) --g_send_eintr_left;
    if (g_send_delay_us > 0) usleep(g_send_delay_us);
    errno = EINTR;
    return -1;
  }
  if (g_send_eagain) {
    errno = EAGAIN;
    return -1;
  }
  return static_cast<ssize_t>(msg->msg_iov[0].iov_len);
}

extern "C" ssize_t __real_recvmsg(int, struct msghdr*, int);
extern "C" ssize_t __wrap_recvmsg(int fd, struct msghdr* msg, int flags) {
  if (fd != g_target_fd) return __real_recvmsg(fd, msg, flags);
  ++g_recv_calls;
  if (!(flags & MSG_DONTWAIT)) g_seen_dontwait = false;
  if (g_recv_forever_eintr || g_recv_eintr_left > 0) {
    if (g_recv_eintr_left > 0) --g_recv_eintr_left;
    if (g_recv_delay_us > 0) usleep(g_recv_delay_us);
    errno = EINTR;
    return -1;
  }
  if (g_recv_eagain) {
    errno = EAGAIN;
    return -1;
  }
  return static_cast<ssize_t>(msg->msg_iov[0].iov_len);
}

extern "C" int __real_poll(struct pollfd*, nfds_t, int);
extern "C" int __wrap_poll(struct pollfd* fds, nfds_t nfds, int timeout) {
  if (nfds != 1 || fds[0].fd != g_target_fd) return __real_poll(fds, nfds, timeout);
  ++g_poll_calls;
  if (g_last_poll_timeout >= 0 && timeout > g_last_poll_timeout) g_all_poll_nonincreasing = false;
  g_last_poll_timeout = timeout;
  if ((fds[0].events & POLLIN) && g_first_recv_poll_timeout < 0) g_first_recv_poll_timeout = timeout;
  if (g_poll_eintr_left > 0) {
    --g_poll_eintr_left;
    if (g_poll_delay_us > 0) usleep(g_poll_delay_us);
    errno = EINTR;
    return -1;
  }
  fds[0].revents = fds[0].events;
  return 1;
}

static void reset() {
  g_send_calls = g_recv_calls = g_poll_calls = 0;
  g_send_eintr_left = g_recv_eintr_left = g_poll_eintr_left = 0;
  g_send_forever_eintr = g_recv_forever_eintr = false;
  g_send_eagain = g_recv_eagain = false;
  g_send_delay_us = g_recv_delay_us = g_poll_delay_us = 0;
  g_last_poll_timeout = g_first_recv_poll_timeout = -1;
  g_all_poll_nonincreasing = true;
  g_seen_dontwait = true;
}

int main() {
  uint32_t word = 42;
  iovec iov{&word, sizeof word};
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;

  // 1. Retries EINTR on sendmsg, recvmsg, and poll while sharing one monotonic deadline.
  reset();
  g_send_eintr_left = 2;
  g_send_delay_us = 12'000;
  g_poll_eintr_left = 1;
  g_poll_delay_us = 4'000;
  g_recv_eintr_left = 1;
  g_recv_delay_us = 4'000;
  const int64_t d1 = io::deadline_after(80'000LL);
  assert(io::sendmsg_deadline(g_target_fd, &msg, 0, d1) == sizeof word);
  const int64_t after_send_ms = (io::monotonic_us() - (d1 - 80'000LL)) / 1000LL;
  assert(io::recvmsg_deadline(g_target_fd, &msg, 0, d1) == sizeof word);
  assert(g_send_calls == 3 && g_recv_calls == 2 && g_seen_dontwait);
  assert(g_all_poll_nonincreasing);
  assert(g_first_recv_poll_timeout >= 0 && g_first_recv_poll_timeout <= 80 - after_send_ms + 2);

  // 2. Repeated EINTR on recvmsg stops with EAGAIN at the shared deadline.
  reset();
  g_recv_forever_eintr = true;
  g_recv_delay_us = 12'000;
  const int64_t t2 = io::monotonic_us();
  const int64_t d2 = io::deadline_after(50'000LL);
  errno = 0;
  assert(io::recvmsg_deadline(g_target_fd, &msg, 0, d2) == -1 && errno == EAGAIN);
  const int64_t elapsed2_ms = (io::monotonic_us() - t2) / 1000LL;
  assert(g_all_poll_nonincreasing && g_recv_calls >= 2 && g_recv_calls <= 8 && elapsed2_ms < 95);

  // 3. Repeated EINTR on sendmsg stops with EAGAIN at the shared deadline.
  reset();
  g_send_forever_eintr = true;
  g_send_delay_us = 12'000;
  const int64_t t3 = io::monotonic_us();
  const int64_t d3 = io::deadline_after(50'000LL);
  errno = 0;
  assert(io::sendmsg_deadline(g_target_fd, &msg, 0, d3) == -1 && errno == EAGAIN);
  const int64_t elapsed3_ms = (io::monotonic_us() - t3) / 1000LL;
  assert(g_all_poll_nonincreasing && g_send_calls >= 2 && g_send_calls <= 8 && elapsed3_ms < 95);

  // 4. Time spent in sendmsg EINTR retries reduces recvmsg's remaining budget under one deadline.
  reset();
  g_send_eintr_left = 2;
  g_send_delay_us = 12'000;
  g_recv_forever_eintr = true;
  g_recv_delay_us = 12'000;
  const int64_t t4 = io::monotonic_us();
  const int64_t d4 = io::deadline_after(50'000LL);
  assert(io::sendmsg_deadline(g_target_fd, &msg, 0, d4) == sizeof word);
  errno = 0;
  assert(io::recvmsg_deadline(g_target_fd, &msg, 0, d4) == -1 && errno == EAGAIN);
  const int64_t elapsed4_ms = (io::monotonic_us() - t4) / 1000LL;
  assert(g_all_poll_nonincreasing && g_send_calls == 3 && g_first_recv_poll_timeout <= 30 && elapsed4_ms < 95);

  // 5. MSG_DONTWAIT callers bypass deadline polling and keep EAGAIN immediately.
  reset();
  g_send_eagain = true;
  errno = 0;
  assert(io::sendmsg_deadline(g_target_fd, &msg, MSG_DONTWAIT, 0) == -1 && errno == EAGAIN);
  assert(g_send_calls == 1 && g_poll_calls == 0);

  puts("fileport_io wrap: ok");
  return 0;
}
"""


class FileportIoTest(unittest.TestCase):
    def test_portable_deadline_and_scm_rights(self):
        cxx = shutil.which("c++") or shutil.which("g++") or shutil.which("clang++")
        if not cxx:
            self.skipTest("C++ compiler unavailable")
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "portable.cpp")
            exe = os.path.join(td, "portable")
            with open(src, "w", encoding="utf-8") as f:
                f.write(PORTABLE_TEST)
            subprocess.run(
                [cxx, "-std=gnu++20", "-O2", "-UNDEBUG", "-I", os.path.join(REPO, "kernel"), src, "-o", exe],
                check=True,
            )
            res = subprocess.run([exe], capture_output=True, text=True, timeout=10)
            self.assertEqual(res.returncode, 0, msg=res.stdout + res.stderr)
            self.assertIn("ok", res.stdout)

    def test_eintr_shared_deadline_wrapped(self):
        if not sys.platform.startswith("linux"):
            self.skipTest("requires GNU/LLD --wrap linker support")
        cxx = shutil.which("c++") or shutil.which("g++")
        if not cxx:
            self.skipTest("C++ compiler unavailable")
        with tempfile.TemporaryDirectory() as td:
            src = os.path.join(td, "wrap.cpp")
            exe = os.path.join(td, "wrap")
            with open(src, "w", encoding="utf-8") as f:
                f.write(WRAP_TEST)
            subprocess.run(
                [
                    cxx, "-std=gnu++20", "-O2", "-UNDEBUG",
                    "-I", os.path.join(REPO, "kernel"),
                    "-Wl,--wrap=sendmsg,--wrap=recvmsg,--wrap=poll",
                    src, "-o", exe,
                ],
                check=True,
            )
            res = subprocess.run([exe], capture_output=True, text=True, timeout=10)
            self.assertEqual(res.returncode, 0, msg=res.stdout + res.stderr)
            self.assertIn("ok", res.stdout)


if __name__ == "__main__":
    unittest.main()
