#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Host test for kernel/motion_socket.h foreground motion sample receive loop."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
HEADER_DIR = ROOT / "kernel"

TEST_CPP = r"""
// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "motion_socket.h"

namespace ms = idroid::motion_socket;

static volatile sig_atomic_t g_alarms;

static void on_alarm(int) { g_alarms = g_alarms + 1; }

static void install_alarm_handler() {
  struct sigaction sa{};
  sa.sa_handler = on_alarm;
  // Omit SA_RESTART so recv() returns EINTR.
  assert(sigaction(SIGALRM, &sa, nullptr) == 0);
}

static void set_alarm_every_ms(int ms_interval) {
  itimerval it{};
  it.it_value.tv_usec = ms_interval * 1000;
  it.it_interval.tv_usec = ms_interval * 1000;
  assert(setitimer(ITIMER_REAL, &it, nullptr) == 0);
}

static void stop_alarm() {
  itimerval it{};
  assert(setitimer(ITIMER_REAL, &it, nullptr) == 0);
}

struct SenderArgs {
  int fd;
  const uint8_t* buf;
  size_t len;
};

static void* fragmented_sender(void* arg) {
  auto* s = static_cast<SenderArgs*>(arg);
  for (size_t off = 0; off < s->len; off += 19) {
    usleep(20000);
    size_t chunk = (s->len - off < 19) ? (s->len - off) : 19;
    ssize_t w = send(s->fd, s->buf + off, chunk, 0);
    assert(w == static_cast<ssize_t>(chunk));
  }
  return nullptr;
}

static void* trickle_then_stall_sender(void* arg) {
  auto* s = static_cast<SenderArgs*>(arg);
  usleep(140000);
  ssize_t w = send(s->fd, s->buf, s->len, 0);
  assert(w == static_cast<ssize_t>(s->len));
  return nullptr;
}

int main() {
  install_alarm_handler();

  // 1. Fragmented 152-byte motion sample survives repeated EINTR.
  int sv[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  uint8_t sample[152];
  for (size_t i = 0; i < sizeof sample; ++i) sample[i] = static_cast<uint8_t>(i ^ 0x5a);
  SenderArgs sa{sv[1], sample, sizeof sample};
  pthread_t th;
  assert(pthread_create(&th, nullptr, fragmented_sender, &sa) == 0);

  g_alarms = 0;
  set_alarm_every_ms(10);
  uint8_t got[152]{};
  const int64_t dl = ms::deadline_us(1500);
  assert(dl >= 0);
  assert(ms::recv_all(sv[0], got, sizeof got, dl));
  stop_alarm();
  assert(pthread_join(th, nullptr) == 0);
  assert(memcmp(got, sample, sizeof sample) == 0);
  assert(g_alarms > 0);
  close(sv[0]);
  close(sv[1]);

  // 2. Repeated EINTR does not reset the shared deadline on a silent peer.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  g_alarms = 0;
  int64_t t0 = ms::monotonic_us();
  set_alarm_every_ms(10);
  errno = 0;
  bool ok = ms::recv_all(sv[0], got, sizeof got, ms::deadline_us(200));
  stop_alarm();
  int64_t elapsed_ms = (ms::monotonic_us() - t0) / 1000;
  assert(!ok);
  assert(elapsed_ms >= 150 && elapsed_ms < 1000);
  assert(g_alarms > 0);
  close(sv[0]);
  close(sv[1]);

  // 3. Successful short read recomputes remaining timeout instead of extending the deadline.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  const uint8_t partial[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  SenderArgs trickle{sv[1], partial, sizeof partial};
  t0 = ms::monotonic_us();
  assert(pthread_create(&th, nullptr, trickle_then_stall_sender, &trickle) == 0);
  errno = 0;
  ok = ms::recv_all(sv[0], got, sizeof got, ms::deadline_us(260));
  elapsed_ms = (ms::monotonic_us() - t0) / 1000;
  assert(pthread_join(th, nullptr) == 0);
  assert(!ok);
  assert(elapsed_ms >= 220 && elapsed_ms < 350);
  close(sv[0]);
  close(sv[1]);

  // 4. Expired deadline fails immediately without installing a zero (infinite) timeout.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  errno = 0;
  assert(!ms::recv_all(sv[0], got, sizeof got, ms::monotonic_us() - 1000));
  assert(errno == ETIMEDOUT);
  close(sv[0]);
  close(sv[1]);

  // 5. Clean EOF returns false.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  close(sv[1]);
  assert(!ms::recv_all(sv[0], got, sizeof got, ms::deadline_us(500)));
  close(sv[0]);

  puts("motion_socket: ok");
  return 0;
}
"""


class MotionSocketTest(unittest.TestCase):
    def test_recv_all_eintr_and_deadline(self) -> None:
        cxx = os.environ.get("CXX") or shutil.which("clang++") or shutil.which("c++")
        self.assertIsNotNone(cxx, "C++ compiler required")
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test.cpp"
            exe = Path(td) / "test"
            src.write_text(TEST_CPP, encoding="utf-8")
            comp = subprocess.run(
                [cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-pthread", f"-I{HEADER_DIR}", str(src), "-o", str(exe)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("motion_socket: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
