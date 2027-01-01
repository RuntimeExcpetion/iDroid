#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Host test for guest/camera/encoder_io.h shared monotonic deadline transfer helper."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
HEADER_DIR = ROOT / "guest/camera"

TEST_C = r"""
// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "encoder_io.h"

static volatile sig_atomic_t g_alarms;

static void on_alarm(int sig) {
  (void)sig;
  g_alarms++;
}

static void install_signal_handlers(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_alarm;
  // Intentionally omit SA_RESTART so send()/read() return EINTR.
  assert(sigaction(SIGALRM, &sa, NULL) == 0);
  signal(SIGPIPE, SIG_IGN);
}

static void set_alarm_every_ms(int ms) {
  struct itimerval it;
  memset(&it, 0, sizeof(it));
  it.it_value.tv_usec = ms * 1000;
  it.it_interval.tv_usec = ms * 1000;
  assert(setitimer(ITIMER_REAL, &it, NULL) == 0);
}

static void stop_alarm(void) {
  struct itimerval it;
  memset(&it, 0, sizeof(it));
  assert(setitimer(ITIMER_REAL, &it, NULL) == 0);
}

static void fill_socket_nonblocking(int fd) {
  int fl = fcntl(fd, F_GETFL, 0);
  assert(fl >= 0);
  assert(fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0);
  uint8_t chunk[4096];
  memset(chunk, 0x77, sizeof(chunk));
  while (send(fd, chunk, sizeof(chunk), 0) > 0) {}
  assert(errno == EAGAIN || errno == EWOULDBLOCK);
  assert(fcntl(fd, F_SETFL, fl) == 0);
}

struct PeerArgs {
  int fd;
  uint8_t *buf;
  size_t len;
  int chunks;
  int delay_ms;
  size_t chunk_size;
};

static void *fragmented_sender(void *arg) {
  struct PeerArgs *a = (struct PeerArgs *)arg;
  for (int i = 0; i < a->chunks; ++i) {
    usleep((useconds_t)(a->delay_ms * 1000));
    ssize_t w = send(a->fd, a->buf + i, 1, 0);
    if (w != 1) break;
  }
  return NULL;
}

static void *fragmented_reader(void *arg) {
  struct PeerArgs *a = (struct PeerArgs *)arg;
  uint8_t scratch[8192];
  size_t step = a->chunk_size <= sizeof(scratch) ? a->chunk_size : sizeof(scratch);
  for (int i = 0; i < a->chunks; ++i) {
    usleep((useconds_t)(a->delay_ms * 1000));
    ssize_t r = recv(a->fd, scratch, step, 0);
    if (r <= 0) break;
  }
  return NULL;
}

static void *echo_peer(void *arg) {
  struct PeerArgs *a = (struct PeerArgs *)arg;
  size_t got = 0;
  while (got < a->len) {
    ssize_t r = recv(a->fd, a->buf + got, a->len - got, 0);
    if (r <= 0) break;
    got += (size_t)r;
  }
  return NULL;
}

static void *delayed_eof_sender(void *arg) {
  struct PeerArgs *a = (struct PeerArgs *)arg;
  usleep(20000);
  (void)send(a->fd, a->buf, 1, 0);
  usleep(20000);
  close(a->fd);
  return NULL;
}

int main(void) {
  install_signal_handlers();

  int sv[2];
  uint8_t buf[65536];
  uint8_t recv_buf[65536];
  memset(buf, 0x5a, sizeof(buf));
  memset(recv_buf, 0, sizeof(recv_buf));
  pthread_t th;

  // 1. Zero-length transfer succeeds without modifying socket timeouts.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  assert(encoder_io_transfer_deadline(sv[0], buf, 0, true, -1));
  assert(encoder_io_transfer_deadline(sv[0], buf, 0, false, -1));
  close(sv[0]);
  close(sv[1]);

  // 2. Normal send completes end-to-end.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  struct PeerArgs echo = {sv[1], recv_buf, 1024, 0, 0, 0};
  assert(pthread_create(&th, NULL, echo_peer, &echo) == 0);
  assert(encoder_io_transfer(sv[0], buf, 1024, true, 500));
  assert(pthread_join(th, NULL) == 0);
  assert(memcmp(buf, recv_buf, 1024) == 0);
  close(sv[0]);
  close(sv[1]);

  // 3. Repeated EINTR does not reset the shared receive deadline.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  g_alarms = 0;
  int64_t t0 = encoder_io_monotonic_us();
  set_alarm_every_ms(20);
  errno = 0;
  bool ok = encoder_io_transfer(sv[0], recv_buf, 4, false, 150);
  stop_alarm();
  int64_t e_recv_eintr = (encoder_io_monotonic_us() - t0) / 1000;
  assert(!ok);
  assert(g_alarms > 0);
  assert(e_recv_eintr >= 120 && e_recv_eintr < 400);
  printf("recv_eintr_ms=%lld alarms=%d\n", (long long)e_recv_eintr, (int)g_alarms);
  close(sv[0]);
  close(sv[1]);

  // 4. Fragmented 1-byte receives cannot extend the shared deadline.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  struct PeerArgs drip_s = {sv[1], buf, 6, 6, 60, 1};
  t0 = encoder_io_monotonic_us();
  assert(pthread_create(&th, NULL, fragmented_sender, &drip_s) == 0);
  ok = encoder_io_transfer(sv[0], recv_buf, 6, false, 150);
  int64_t e_recv_frag = (encoder_io_monotonic_us() - t0) / 1000;
  assert(!ok);
  assert(e_recv_frag >= 120 && e_recv_frag < 300);
  printf("recv_frag_ms=%lld\n", (long long)e_recv_frag);
  close(sv[0]);
  assert(pthread_join(th, NULL) == 0);
  close(sv[1]);

  // 5. Stalled receive with NO signals fires timeout within budget.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  t0 = encoder_io_monotonic_us();
  errno = 0;
  ok = encoder_io_transfer(sv[0], recv_buf, 4, false, 150);
  int err_recv_stall = errno;
  int64_t e_recv_stall = (encoder_io_monotonic_us() - t0) / 1000;
  assert(!ok);
  assert(err_recv_stall == ETIMEDOUT);
  assert(e_recv_stall >= 120 && e_recv_stall < 400);
  printf("recv_stall_ms=%lld errno=%d\n", (long long)e_recv_stall, err_recv_stall);
  close(sv[0]);
  close(sv[1]);

  // 6. Stalled send with NO signals fires timeout within budget.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  int sndbuf = 4096;
  (void)setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
  fill_socket_nonblocking(sv[0]);
  t0 = encoder_io_monotonic_us();
  errno = 0;
  ok = encoder_io_transfer(sv[0], buf, 4096, true, 150);
  int err_send_stall = errno;
  int64_t e_send_stall = (encoder_io_monotonic_us() - t0) / 1000;
  assert(!ok);
  assert(err_send_stall == ETIMEDOUT);
  assert(e_send_stall >= 120 && e_send_stall < 400);
  printf("send_stall_ms=%lld errno=%d\n", (long long)e_send_stall, err_send_stall);
  close(sv[0]);
  close(sv[1]);

  // 7. Repeated EINTR does not reset the shared send deadline on a full socket.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  (void)setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
  fill_socket_nonblocking(sv[0]);
  g_alarms = 0;
  t0 = encoder_io_monotonic_us();
  set_alarm_every_ms(20);
  ok = encoder_io_transfer(sv[0], buf, 4096, true, 150);
  stop_alarm();
  int64_t e_send_eintr = (encoder_io_monotonic_us() - t0) / 1000;
  assert(!ok);
  assert(g_alarms > 0);
  assert(e_send_eintr >= 120 && e_send_eintr < 400);
  printf("send_eintr_ms=%lld alarms=%d\n", (long long)e_send_eintr, (int)g_alarms);
  close(sv[0]);
  close(sv[1]);

  // 8. Slow partial socket drains cannot extend the shared send deadline.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  (void)setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
  fill_socket_nonblocking(sv[0]);
  struct PeerArgs drip_r = {sv[1], NULL, 0, 8, 60, 4096};
  t0 = encoder_io_monotonic_us();
  assert(pthread_create(&th, NULL, fragmented_reader, &drip_r) == 0);
  ok = encoder_io_transfer(sv[0], buf, sizeof(buf), true, 150);
  int64_t e_send_frag = (encoder_io_monotonic_us() - t0) / 1000;
  assert(!ok);
  assert(e_send_frag >= 120 && e_send_frag < 300);
  printf("send_frag_ms=%lld\n", (long long)e_send_frag);
  close(sv[0]);
  assert(pthread_join(th, NULL) == 0);
  close(sv[1]);

  // 9. Expired deadline and non-positive budget fail immediately with ETIMEDOUT.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  errno = 0;
  assert(!encoder_io_transfer_deadline(sv[0], recv_buf, 1, false, encoder_io_monotonic_us() - 1000));
  assert(errno == ETIMEDOUT);
  errno = 0;
  assert(!encoder_io_transfer(sv[0], recv_buf, 1, false, 0));
  assert(errno == ETIMEDOUT);
  close(sv[0]);
  close(sv[1]);

  // 10. Mid-transfer EOF fails promptly.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  struct PeerArgs eof_args = {sv[1], buf, 1, 0, 0, 0};
  assert(pthread_create(&th, NULL, delayed_eof_sender, &eof_args) == 0);
  t0 = encoder_io_monotonic_us();
  ok = encoder_io_transfer(sv[0], recv_buf, 4, false, 500);
  int64_t e_eof = (encoder_io_monotonic_us() - t0) / 1000;
  assert(pthread_join(th, NULL) == 0);
  assert(!ok);
  assert(e_eof < 250);
  close(sv[0]);

  puts("encoder_io: ok");
  return 0;
}
"""


class EncoderIOTest(unittest.TestCase):
    def test_transfer_shared_monotonic_deadline(self) -> None:
        cc = os.environ.get("CC") or shutil.which("clang") or shutil.which("cc")
        self.assertIsNotNone(cc, "C compiler required")
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test.c"
            exe = Path(td) / "test"
            src.write_text(TEST_C, encoding="utf-8")
            comp = subprocess.run(
                [cc, "-Wall", "-Wextra", "-Werror", "-pthread", f"-I{HEADER_DIR}", str(src), "-o", str(exe)],
                capture_output=True,
                text=True,
            )
            self.assertEqual(comp.returncode, 0, comp.stdout + comp.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=10)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)
            self.assertIn("encoder_io: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
