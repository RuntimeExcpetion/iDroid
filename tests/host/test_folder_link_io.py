#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Host test for guest/share/folder_link_io.h shared-deadline socket I/O."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
HEADER_DIR = ROOT / "guest/share"

TEST_C = r"""
// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "folder_link_io.h"

static volatile sig_atomic_t g_alarms;

static void on_alarm(int sig) {
  (void)sig;
  g_alarms++;
}

static void install_alarm_handler(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_alarm;
  // Intentionally omit SA_RESTART so blocking socket calls return EINTR.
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

struct IoArgs {
  int fd;
  uint8_t *buf;
  size_t len;
  int delay_ms;
  size_t chunk;
};

static void block_alarm_on_thread(void) {
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGALRM);
  assert(pthread_sigmask(SIG_BLOCK, &set, NULL) == 0);
}

static void *delayed_writer(void *arg) {
  block_alarm_on_thread();
  struct IoArgs *a = (struct IoArgs *)arg;
  size_t off = 0;
  while (off < a->len) {
    usleep((useconds_t)a->delay_ms * 1000);
    size_t step = a->len - off < a->chunk ? a->len - off : a->chunk;
    ssize_t w = send(a->fd, a->buf + off, step, 0);
    if (w <= 0)
      break;
    off += (size_t)w;
  }
  return NULL;
}

static void *delayed_reader(void *arg) {
  block_alarm_on_thread();
  struct IoArgs *a = (struct IoArgs *)arg;
  size_t off = 0;
  while (off < a->len) {
    usleep((useconds_t)a->delay_ms * 1000);
    size_t step = a->len - off < a->chunk ? a->len - off : a->chunk;
    ssize_t r = read(a->fd, a->buf + off, step);
    if (r <= 0)
      break;
    off += (size_t)r;
  }
  return NULL;
}

static size_t fill_socket_buffer(int fd) {
  int small = 4096;
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
  int flags = fcntl(fd, F_GETFL, 0);
  assert(flags >= 0);
  assert(fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
  uint8_t pad[1024];
  memset(pad, 0x5a, sizeof(pad));
  size_t total = 0;
  for (;;) {
    ssize_t n = send(fd, pad, sizeof(pad), 0);
    if (n <= 0) {
      assert(errno == EAGAIN || errno == EWOULDBLOCK);
      break;
    }
    total += (size_t)n;
  }
  assert(fcntl(fd, F_SETFL, flags) == 0);
  return total;
}

static int64_t elapsed_ms_since(int64_t t0_us) {
  return (folder_link_monotonic_us() - t0_us) / 1000;
}

int main(void) {
  signal(SIGPIPE, SIG_IGN);
  install_alarm_handler();

  // 1. Validation and zero-length no-op.
  errno = 0;
  assert(folder_link_deadline_us(0) == -1 && errno == EINVAL);
  errno = 0;
  assert(folder_link_deadline_us(-5) == -1 && errno == EINVAL);
  assert(folder_link_transfer_all(-1, NULL, 0, true, 100));
  assert(folder_link_transfer_all(-1, NULL, 0, false, 100));

  // 2. Fragmented receive survives repeated EINTR within budget.
  int sv[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  uint8_t expected[8];
  for (size_t i = 0; i < sizeof(expected); i++)
    expected[i] = (uint8_t)(0x41 + i);
  uint8_t got[8];
  memset(got, 0, sizeof(got));
  struct IoArgs wargs = {sv[1], expected, sizeof(expected), 20, 1};
  pthread_t th;
  g_alarms = 0;
  set_alarm_every_ms(15);
  assert(pthread_create(&th, NULL, delayed_writer, &wargs) == 0);
  assert(folder_link_transfer_all(sv[0], got, sizeof(got), false, 800));
  pthread_join(th, NULL);
  stop_alarm();
  assert(memcmp(got, expected, sizeof(expected)) == 0);
  assert(g_alarms > 0);
  close(sv[0]);
  close(sv[1]);

  // 3. Stalled receive with repeated EINTR times out near shared deadline.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  g_alarms = 0;
  int64_t t0 = folder_link_monotonic_us();
  set_alarm_every_ms(20);
  errno = 0;
  bool ok = folder_link_transfer_all(sv[0], got, sizeof(got), false, 150);
  int err = errno;
  stop_alarm();
  int64_t ms = elapsed_ms_since(t0);
  assert(!ok);
  assert(err == EAGAIN || err == EWOULDBLOCK || err == ETIMEDOUT);
  assert(g_alarms > 0);
  assert(ms >= 120 && ms < 350);
  close(sv[0]);
  close(sv[1]);

  // 4. Dribbled receive (1 byte / 55 ms for 10 bytes = 550 ms) cannot reset
  //    the shared 150 ms deadline.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  uint8_t dribble_src[10];
  uint8_t dribble_dst[10];
  memset(dribble_src, 0x33, sizeof(dribble_src));
  struct IoArgs dargs = {sv[1], dribble_src, sizeof(dribble_src), 55, 1};
  t0 = folder_link_monotonic_us();
  assert(pthread_create(&th, NULL, delayed_writer, &dargs) == 0);
  errno = 0;
  ok = folder_link_transfer_all(sv[0], dribble_dst, sizeof(dribble_dst), false,
                                150);
  err = errno;
  ms = elapsed_ms_since(t0);
  close(sv[0]);
  pthread_join(th, NULL);
  close(sv[1]);
  assert(!ok);
  assert(err == EAGAIN || err == EWOULDBLOCK || err == ETIMEDOUT);
  assert(ms >= 120 && ms < 320);

  // 5. Partial send across a full socket buffer survives EINTR and drains.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  int small = 4096;
  (void)setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
  size_t prefill = fill_socket_buffer(sv[0]);
  size_t payload_len = 4096;
  size_t total_len = prefill + payload_len;
  uint8_t *drain_buf = (uint8_t *)calloc(1, total_len);
  uint8_t *send_buf = (uint8_t *)malloc(payload_len);
  assert(drain_buf != NULL && send_buf != NULL);
  for (size_t i = 0; i < payload_len; i++)
    send_buf[i] = (uint8_t)(i & 0xff);
  struct IoArgs rargs = {sv[1], drain_buf, total_len, 15, prefill / 3 + 1024};
  g_alarms = 0;
  set_alarm_every_ms(15);
  assert(pthread_create(&th, NULL, delayed_reader, &rargs) == 0);
  assert(folder_link_transfer_all(sv[0], send_buf, payload_len, true, 1500));
  pthread_join(th, NULL);
  stop_alarm();
  assert(memcmp(drain_buf + prefill, send_buf, payload_len) == 0);
  assert(g_alarms > 0);
  free(drain_buf);
  free(send_buf);
  close(sv[0]);
  close(sv[1]);

  // 6. Stalled send on a full socket buffer with repeated EINTR times out
  //    (proves SO_SNDTIMEO is enforced instead of blocking forever).
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  (void)setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
  (void)fill_socket_buffer(sv[0]);
  uint8_t blocked[4096];
  memset(blocked, 0x77, sizeof(blocked));
  g_alarms = 0;
  t0 = folder_link_monotonic_us();
  set_alarm_every_ms(20);
  errno = 0;
  ok = folder_link_transfer_all(sv[0], blocked, sizeof(blocked), true, 150);
  err = errno;
  stop_alarm();
  ms = elapsed_ms_since(t0);
  assert(!ok);
  assert(err == EAGAIN || err == EWOULDBLOCK || err == ETIMEDOUT);
  assert(g_alarms > 0);
  assert(ms >= 120 && ms < 350);
  close(sv[0]);
  close(sv[1]);

  // 7. Expired deadline fails immediately with ETIMEDOUT.
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
  int64_t expired = folder_link_monotonic_us() - 1000;
  errno = 0;
  ok = folder_link_transfer_all_until(sv[0], got, sizeof(got), false, expired);
  assert(!ok && errno == ETIMEDOUT);
  errno = 0;
  ok = folder_link_transfer_all_until(sv[0], got, sizeof(got), true, expired);
  assert(!ok && errno == ETIMEDOUT);

  // 8. EOF mid-read fails cleanly.
  assert(send(sv[1], expected, 3, 0) == 3);
  close(sv[1]);
  assert(!folder_link_transfer_all(sv[0], got, sizeof(got), false, 500));
  close(sv[0]);

  puts("folder_link_io: ok");
  return 0;
}
"""


class FolderLinkIoTest(unittest.TestCase):
    def test_shared_deadline_transfer(self):
        compiler = shutil.which("cc") or shutil.which("clang")
        self.assertIsNotNone(compiler, "C compiler required")
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "test_folder_link_io.c"
            exe = Path(tmp) / "test_folder_link_io"
            src.write_text(TEST_C, encoding="utf-8")
            subprocess.run(
                [compiler, "-Wall", "-Wextra", "-Werror", "-pthread",
                 f"-I{HEADER_DIR}", str(src), "-o", str(exe)],
                check=True,
            )
            run = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=10)
            self.assertIn("folder_link_io: ok", run.stdout)


if __name__ == "__main__":
    unittest.main()
