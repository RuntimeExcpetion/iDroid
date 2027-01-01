#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Host test for guest/panel/mac_input_io.h clipboard receive and send loops."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
HEADER_DIR = ROOT / "guest/panel"

TEST_C = r"""
// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "mac_input_io.h"

static volatile sig_atomic_t g_alarms;

static void on_alarm(int sig) {
  (void)sig;
  g_alarms++;
}

static void install_alarm_handler(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_alarm;
  // Intentionally omit SA_RESTART so recv() returns EINTR.
  assert(sigaction(SIGALRM, &sa, NULL) == 0);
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

struct SenderArgs {
  int fd;
  const uint8_t *buf;
  size_t len;
};

static void *fragmented_sender(void *arg) {
  struct SenderArgs *s = (struct SenderArgs *)arg;
  size_t off = 0;
  while (off < s->len) {
    usleep(25000);
    ssize_t w = send(s->fd, s->buf + off, 1, 0);
    assert(w == 1);
    off += 1;
  }
  return NULL;
}

static void *trickle_then_stall_sender(void *arg) {
  struct SenderArgs *s = (struct SenderArgs *)arg;
  usleep(140000);
  ssize_t w = send(s->fd, s->buf, s->len, 0);
  assert(w == (ssize_t)s->len);
  return NULL;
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

struct DrainArgs {
  int fd;
  int rounds;
  int delay_ms;
  size_t chunk;
};

static void *fragmented_reader(void *arg) {
  struct DrainArgs *d = (struct DrainArgs *)arg;
  uint8_t scratch[8192];
  size_t step = d->chunk <= sizeof(scratch) ? d->chunk : sizeof(scratch);
  for (int i = 0; i < d->rounds; ++i) {
    usleep((useconds_t)(d->delay_ms * 1000));
    ssize_t r = recv(d->fd, scratch, step, 0);
    if (r <= 0) break;
  }
  return NULL;
}

static void *collect_all(void *arg) {
  struct SenderArgs *s = (struct SenderArgs *)arg;
  size_t got = 0;
  uint8_t *out = (uint8_t *)(uintptr_t)s->buf;
  while (got < s->len) {
    ssize_t r = recv(s->fd, out + got, s->len - got, 0);
    if (r <= 0) break;
    got += (size_t)r;
  }
  return NULL;
}

int main(void) {
  signal(SIGPIPE, SIG_IGN);
  install_alarm_handler();

  // 1. Fragmented header + payload survives repeated EINTR signals.
  int sv[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  const uint8_t frame[] = {0x00, 0x05, 'h', 'e', 'l', 'l', 'o'};
  struct SenderArgs sa = {sv[1], frame, sizeof(frame)};
  pthread_t th;
  assert(pthread_create(&th, NULL, fragmented_sender, &sa) == 0);

  g_alarms = 0;
  set_alarm_every_ms(10);
  int64_t deadline = mac_input_deadline_us(1500);
  assert(deadline >= 0);
  uint8_t got[7];
  memset(got, 0, sizeof(got));
  assert(mac_input_recv_all(sv[0], got, 2, deadline));
  unsigned len = ((unsigned)got[0] << 8) | got[1];
  assert(len == 5);
  assert(mac_input_recv_all(sv[0], got + 2, len, deadline));
  stop_alarm();
  assert(pthread_join(th, NULL) == 0);
  assert(memcmp(got, frame, sizeof(frame)) == 0);
  assert(g_alarms > 0);
  close(sv[0]);
  close(sv[1]);

  // 2. Repeated EINTR does not reset the shared deadline on a silent peer.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  g_alarms = 0;
  int64_t t0 = mac_input_monotonic_us();
  set_alarm_every_ms(10);
  uint8_t b[2];
  errno = 0;
  bool ok = mac_input_recv_all(sv[0], b, sizeof(b), mac_input_deadline_us(200));
  stop_alarm();
  int64_t elapsed_ms = (mac_input_monotonic_us() - t0) / 1000;
  assert(!ok);
  assert(elapsed_ms >= 150 && elapsed_ms < 1000);
  assert(g_alarms > 0);
  close(sv[0]);
  close(sv[1]);

  // 3. Expired deadline fails immediately without installing a zero (infinite) timeout.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  errno = 0;
  assert(!mac_input_recv_all(sv[0], b, sizeof(b), mac_input_monotonic_us() - 1000));
  assert(errno == ETIMEDOUT);
  close(sv[0]);
  close(sv[1]);

  // 4. EOF returns false cleanly.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  close(sv[1]);
  assert(!mac_input_recv_all(sv[0], b, sizeof(b), mac_input_deadline_us(500)));
  close(sv[0]);

  // 5. Successful short reads recompute remaining timeout instead of extending the deadline.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  const uint8_t one_byte[] = {0x42};
  struct SenderArgs trickle = {sv[1], one_byte, sizeof(one_byte)};
  t0 = mac_input_monotonic_us();
  assert(pthread_create(&th, NULL, trickle_then_stall_sender, &trickle) == 0);
  errno = 0;
  ok = mac_input_recv_all(sv[0], b, sizeof(b), mac_input_deadline_us(260));
  elapsed_ms = (mac_input_monotonic_us() - t0) / 1000;
  assert(pthread_join(th, NULL) == 0);
  assert(!ok);
  assert(b[0] == 0x42);
  assert(elapsed_ms >= 220 && elapsed_ms < 350);
  close(sv[0]);
  close(sv[1]);

  // 6. Normal send completes end-to-end.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  uint8_t collected[sizeof(frame)];
  memset(collected, 0, sizeof(collected));
  struct SenderArgs collector = {sv[1], collected, sizeof(collected)};
  assert(pthread_create(&th, NULL, collect_all, &collector) == 0);
  assert(mac_input_send_all(sv[0], frame, sizeof(frame), mac_input_deadline_us(500)));
  assert(pthread_join(th, NULL) == 0);
  assert(memcmp(collected, frame, sizeof(frame)) == 0);
  close(sv[0]);
  close(sv[1]);

  // 7. Stalled send with NO signals times out within budget.
  uint8_t payload[65536];
  memset(payload, 0x33, sizeof(payload));
  int sndbuf = 4096;
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  (void)setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
  fill_socket_nonblocking(sv[0]);
  t0 = mac_input_monotonic_us();
  errno = 0;
  ok = mac_input_send_all(sv[0], payload, 4096, mac_input_deadline_us(150));
  int send_err = errno;
  elapsed_ms = (mac_input_monotonic_us() - t0) / 1000;
  assert(!ok);
  assert(send_err == ETIMEDOUT);
  assert(elapsed_ms >= 120 && elapsed_ms < 400);
  printf("send_stall_ms=%lld errno=%d\n", (long long)elapsed_ms, send_err);
  close(sv[0]);
  close(sv[1]);

  // 8. Repeated EINTR does not reset the shared send deadline on a full socket.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  (void)setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
  fill_socket_nonblocking(sv[0]);
  g_alarms = 0;
  t0 = mac_input_monotonic_us();
  set_alarm_every_ms(15);
  ok = mac_input_send_all(sv[0], payload, 4096, mac_input_deadline_us(150));
  stop_alarm();
  elapsed_ms = (mac_input_monotonic_us() - t0) / 1000;
  assert(!ok);
  assert(g_alarms > 0);
  assert(elapsed_ms >= 120 && elapsed_ms < 400);
  printf("send_eintr_ms=%lld alarms=%d\n", (long long)elapsed_ms, (int)g_alarms);
  close(sv[0]);
  close(sv[1]);

  // 9. Slow partial drains recompute remaining SO_SNDTIMEO instead of extending the deadline.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  (void)setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
  fill_socket_nonblocking(sv[0]);
  struct DrainArgs dr = {sv[1], 8, 60, 4096};
  t0 = mac_input_monotonic_us();
  assert(pthread_create(&th, NULL, fragmented_reader, &dr) == 0);
  ok = mac_input_send_all(sv[0], payload, sizeof(payload), mac_input_deadline_us(150));
  elapsed_ms = (mac_input_monotonic_us() - t0) / 1000;
  assert(!ok);
  assert(elapsed_ms >= 120 && elapsed_ms < 350);
  printf("send_frag_ms=%lld\n", (long long)elapsed_ms);
  close(sv[0]);
  assert(pthread_join(th, NULL) == 0);
  close(sv[1]);

  // 10. Expired send deadline fails immediately with ETIMEDOUT; closed peer fails cleanly.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  errno = 0;
  assert(!mac_input_send_all(sv[0], frame, sizeof(frame), mac_input_monotonic_us() - 1000));
  assert(errno == ETIMEDOUT);
  close(sv[1]);
  assert(!mac_input_send_all(sv[0], frame, sizeof(frame), mac_input_deadline_us(500)));
  close(sv[0]);

  puts("mac_input_io: ok");
  return 0;
}
"""


class MacInputIOTest(unittest.TestCase):
    def test_recv_all_eintr_and_deadline(self) -> None:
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
            self.assertIn("mac_input_io: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
