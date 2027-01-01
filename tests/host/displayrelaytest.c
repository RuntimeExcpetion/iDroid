// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of tools/display-relay.c:
// - carry(): forwards DisplayPacket payloads and SCM_RIGHTS fds over SOCK_SEQPACKET
// - carry(): closes received descriptors after forwarding (checked via POLLERR) and returns 0 on EOF
// - carry(): drops oversized/truncated messages (MSG_TRUNC) safely
// - retry_release(): blocks on an initially unsignaled fence on ETOOMANYREFS, then resends
//   a fence-less kDisplayReleased packet once signaled; rejects mismatched magic/errno
// - retry_release(): wakes and returns -1 when either peer disconnects before fence signals
// - main(): CLI validation (missing arg, non-numeric, trailing garbage, negative, overflow)
// - main(): end-to-end companion abstract Unix socket relay using a PID-specific private
//   socket name, forwarding both directions, exiting 0 on host EOF and 3 on app EOF.
//
//   scripts/test-host.sh
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static char g_test_companion_name[64];
static int g_inject_sendmsg_errno = 0;
static int g_sendmsg_calls = 0;

static ssize_t test_sendmsg(int fd, const struct msghdr* msg, int flags) {
  ++g_sendmsg_calls;
  if (g_inject_sendmsg_errno) {
    errno = g_inject_sendmsg_errno;
    g_inject_sendmsg_errno = 0;
    return -1;
  }
  return sendmsg(fd, msg, flags);
}

#include "../../kernel/display_link.h"
#undef IDROID_COMPANION_DISPLAY_NAME
#define IDROID_COMPANION_DISPLAY_NAME g_test_companion_name
#define main display_relay_main
#define sendmsg test_sendmsg
#include "../../tools/display-relay.c"
#undef sendmsg
#undef main

static int checks = 0;
static int failures = 0;

static void check(int ok, const char* what) {
  ++checks;
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

static int wait_readable(int fd, int timeout_ms) {
  struct pollfd p = {fd, POLLIN, 0};
  int ready;
  do ready = poll(&p, 1, timeout_ms);
  while (ready < 0 && errno == EINTR);
  return ready > 0 && (p.revents & POLLIN);
}

static ssize_t send_with_fd(int sock, const void* buf, size_t len, int fd) {
  struct iovec iov = {(void*)buf, len};
  _Alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int))];
  memset(control, 0, sizeof control);
  struct msghdr msg = {0};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  if (fd >= 0) {
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
  }
  return sendmsg(sock, &msg, MSG_NOSIGNAL);
}

static ssize_t recv_with_fd_timed(int sock, void* buf, size_t len, int* out_fd, int timeout_ms) {
  if (!wait_readable(sock, timeout_ms)) return -1;
  struct iovec iov = {buf, len};
  _Alignas(struct cmsghdr) char control[CMSG_SPACE(sizeof(int))];
  memset(control, 0, sizeof control);
  struct msghdr msg = {0};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = control;
  msg.msg_controllen = sizeof control;
  ssize_t n = recvmsg(sock, &msg, MSG_CMSG_CLOEXEC);
  if (out_fd) {
    *out_fd = -1;
    struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
    if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
        c->cmsg_len == CMSG_LEN(sizeof(int))) {
      memcpy(out_fd, CMSG_DATA(c), sizeof(int));
    }
  }
  return n;
}

static void test_carry_packet_and_fd(void) {
  int from_pair[2], to_pair[2], pfd[2];
  int ok = socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, from_pair) == 0 &&
           socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, to_pair) == 0 &&
           pipe(pfd) == 0;
  check(ok, "setup socketpairs and pipe for carry()");
  if (!ok) return;

  struct DisplayPacket pkt = {kDisplayFrame, 7, 8, 99, kDisplayAcquireFence};
  check(send_with_fd(from_pair[0], &pkt, sizeof pkt, pfd[0]) == (ssize_t)sizeof pkt,
        "send packet with SCM_RIGHTS fd into relay input");
  close(pfd[0]);

  check(carry(from_pair[1], to_pair[0]) == 1, "carry() returns 1 after forwarding packet+fd");

  struct DisplayPacket got = {0};
  int got_fd = -1;
  check(recv_with_fd_timed(to_pair[1], &got, sizeof got, &got_fd, 1000) == (ssize_t)sizeof got &&
            memcmp(&got, &pkt, sizeof pkt) == 0 && got_fd >= 0,
        "forwarded packet and SCM_RIGHTS fd match");

  const char tag = 'R';
  check(write(pfd[1], &tag, 1) == 1, "write byte to original pipe write end");
  char read_back = 0;
  check(got_fd >= 0 && wait_readable(got_fd, 1000) && read(got_fd, &read_back, 1) == 1 &&
            read_back == 'R',
        "forwarded fd refers to the original pipe");

  if (got_fd >= 0) close(got_fd);
  // Once the receiver closes got_fd, the relay must not hold a duplicate read descriptor.
  struct pollfd wp = {pfd[1], POLLERR, 0};
  int wready = poll(&wp, 1, 200);
  check(wready > 0 && (wp.revents & POLLERR), "carry() closed its received SCM_RIGHTS fd");

  close(pfd[1]);
  close(from_pair[0]);
  check(carry(from_pair[1], to_pair[0]) == 0, "carry() returns 0 on EOF");

  close(from_pair[1]);
  close(to_pair[0]);
  close(to_pair[1]);
}

static void test_carry_rejects_truncated_packet(void) {
  int from_pair[2], to_pair[2];
  int ok = socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, from_pair) == 0 &&
           socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, to_pair) == 0;
  check(ok, "setup socketpairs for truncated packet test");
  if (!ok) return;

  char big[9000];
  memset(big, 'X', sizeof big);
  ssize_t sent = send(from_pair[0], big, sizeof big, MSG_NOSIGNAL);
  if (sent == (ssize_t)sizeof big) {
    check(carry(from_pair[1], to_pair[0]) == 0, "carry() returns 0 on MSG_TRUNC oversized packet");
  } else {
    check(1, "kernel refused oversized SEQPACKET send (expected on small sndbuf)");
  }

  close(from_pair[0]);
  close(from_pair[1]);
  close(to_pair[0]);
  close(to_pair[1]);
}

struct CarryThreadArg {
  int from;
  int to;
  int rc;
};

static void* run_carry_thread(void* arg) {
  struct CarryThreadArg* a = (struct CarryThreadArg*)arg;
  a->rc = carry(a->from, a->to);
  return NULL;
}

static void test_retry_release_paths(void) {
  int from_pair[2], to_pair[2], fence[2];
  int ok = socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, from_pair) == 0 &&
           socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, to_pair) == 0 &&
           pipe(fence) == 0;
  check(ok, "setup socketpairs and fence pipe for retry_release()");
  if (!ok) return;

  // 1) Unsignaled fence: carry() must wait until signaled, then send fence-less release.
  struct DisplayPacket rel = {kDisplayReleased, 42, kDisplayReleaseFence, 0, 0};
  check(send_with_fd(from_pair[0], &rel, sizeof rel, fence[0]) == (ssize_t)sizeof rel,
        "queue release packet with unsignaled fence");
  g_inject_sendmsg_errno = ETOOMANYREFS;
  g_sendmsg_calls = 0;

  struct CarryThreadArg carg = {from_pair[1], to_pair[0], -1};
  pthread_t th;
  int created = pthread_create(&th, NULL, run_carry_thread, &carg) == 0;
  check(created, "start carry() thread waiting on unsignaled fence");
  if (created) {
    check(!wait_readable(to_pair[1], 100), "retry_release() waits while fence is unsignaled");
    char sig = 1;
    check(write(fence[1], &sig, 1) == 1, "signal release fence");
    pthread_join(th, NULL);
    check(carg.rc == 1 && g_sendmsg_calls == 1,
          "carry() recovers from ETOOMANYREFS after fence signals");

    struct DisplayPacket got = {0};
    int got_fd = -1;
    check(recv_with_fd_timed(to_pair[1], &got, sizeof got, &got_fd, 1000) == (ssize_t)sizeof got &&
              got.magic == kDisplayReleased && got.a == 42 && got.b == 0 && got_fd < 0,
          "retry_release() strips fence bit and omits SCM_RIGHTS fd");
  }

  // 2) Wrong errno is not retried.
  check(send_with_fd(from_pair[0], &rel, sizeof rel, fence[0]) == (ssize_t)sizeof rel,
        "queue release packet for non-ETOOMANYREFS test");
  g_inject_sendmsg_errno = EAGAIN;
  check(carry(from_pair[1], to_pair[0]) == 0, "carry() does not retry non-ETOOMANYREFS errors");

  // 3) Non-release packet on ETOOMANYREFS is not retried.
  struct DisplayPacket other = {kDisplayFrame, 1, 2, 3, kDisplayAcquireFence};
  check(send_with_fd(from_pair[0], &other, sizeof other, fence[0]) == (ssize_t)sizeof other,
        "queue non-release packet for ETOOMANYREFS test");
  g_inject_sendmsg_errno = ETOOMANYREFS;
  check(carry(from_pair[1], to_pair[0]) == 0,
        "carry() does not retry ETOOMANYREFS for non-release packet");

  close(fence[0]);
  close(fence[1]);
  close(from_pair[0]);
  close(from_pair[1]);
  close(to_pair[0]);
  close(to_pair[1]);

  // 4) Peer disconnect while fence remains unsignaled wakes retry_release() without forwarding.
  for (int close_to = 0; close_to <= 1; ++close_to) {
    ok = socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, from_pair) == 0 &&
         socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, to_pair) == 0 &&
         pipe(fence) == 0;
    check(ok, close_to ? "setup disconnect-to test" : "setup disconnect-from test");
    if (!ok) return;
    check(send_with_fd(from_pair[0], &rel, sizeof rel, fence[0]) == (ssize_t)sizeof rel,
          "queue release for disconnect test");
    g_inject_sendmsg_errno = ETOOMANYREFS;
    carg = (struct CarryThreadArg){from_pair[1], to_pair[0], -1};
    created = pthread_create(&th, NULL, run_carry_thread, &carg) == 0;
    check(created, "start carry() disconnect waiter");
    if (created) {
      usleep(50000);
      if (close_to) {
        close(to_pair[1]);
        to_pair[1] = -1;
      } else {
        close(from_pair[0]);
        from_pair[0] = -1;
      }
      pthread_join(th, NULL);
      check(carg.rc == 0, close_to ? "retry_release() returns 0 when `to` disconnects"
                                   : "retry_release() returns 0 when `from` disconnects");
      if (to_pair[1] >= 0) {
        check(!wait_readable(to_pair[1], 50), "no release forwarded after `from` disconnect");
      }
    }
    close(fence[0]);
    close(fence[1]);
    if (from_pair[0] >= 0) close(from_pair[0]);
    close(from_pair[1]);
    close(to_pair[0]);
    if (to_pair[1] >= 0) close(to_pair[1]);
  }
}

static void test_cli_validation(void) {
  char* argv_none[] = {(char*)"display-relay", NULL};
  check(display_relay_main(1, argv_none) == 2, "main() returns 2 when FD arg missing");

  const char* bad_args[] = {"", "abc", "12x", "-1", "999999999999999999999"};
  for (size_t i = 0; i < sizeof bad_args / sizeof bad_args[0]; ++i) {
    char* argv_bad[] = {(char*)"display-relay", (char*)bad_args[i], NULL};
    check(display_relay_main(2, argv_bad) == 2, "main() rejects invalid FD argument");
  }
}

struct RelayThreadArg {
  int host_fd;
  int rc;
};

static void* run_relay_thread(void* arg) {
  struct RelayThreadArg* a = (struct RelayThreadArg*)arg;
  char fd_buf[16];
  snprintf(fd_buf, sizeof fd_buf, "%d", a->host_fd);
  char* argv[] = {(char*)"display-relay", fd_buf, NULL};
  a->rc = display_relay_main(2, argv);
  return NULL;
}

static void test_end_to_end_companion_relay(void) {
  int listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  check(listen_fd >= 0, "create abstract SEQPACKET listen socket");
  if (listen_fd < 0) return;

  struct sockaddr_un sa = {0};
  sa.sun_family = AF_UNIX;
  char sock_name[108];
  const size_t n = idroid_display_socket_name(sock_name, sizeof sock_name, 1);
  check(n > 0, "format UID-qualified companion socket name");
  memcpy(sa.sun_path + 1, sock_name, n);
  const socklen_t len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + n);
  if (bind(listen_fd, (struct sockaddr*)&sa, len) != 0 || listen(listen_fd, 2) != 0) {
    fprintf(stderr, "FAIL bind/listen private abstract socket: %s\n", strerror(errno));
    ++checks;
    ++failures;
    close(listen_fd);
    return;
  }

  setenv(IDROID_COMPANION_DISPLAY_ENV, "1", 1);

  // Case 1: bidirectional packet forwarding, app closes first -> exit code 3.
  int host_pair[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, host_pair) != 0) {
    check(0, "create host socketpair for app-close test");
    unsetenv(IDROID_COMPANION_DISPLAY_ENV);
    close(listen_fd);
    return;
  }
  check(1, "create host socketpair for app-close test");

  struct RelayThreadArg arg1 = {host_pair[1], -1};
  pthread_t th1;
  if (pthread_create(&th1, NULL, run_relay_thread, &arg1) != 0) {
    check(0, "start relay thread (case 1)");
    close(host_pair[0]);
    close(host_pair[1]);
    unsetenv(IDROID_COMPANION_DISPLAY_ENV);
    close(listen_fd);
    return;
  }
  check(1, "start relay thread (case 1)");

  int app_fd = wait_readable(listen_fd, 1000) ? accept(listen_fd, NULL, NULL) : -1;
  check(app_fd >= 0, "companion relay connected to private abstract socket");
  if (app_fd >= 0) {
    struct DisplayPacket h2a = {kDisplayBuffer, 1, 0, 100, 200};
    check(send(host_pair[0], &h2a, sizeof h2a, MSG_NOSIGNAL) == (ssize_t)sizeof h2a,
          "host sends packet into relay");
    struct DisplayPacket rx = {0};
    check(wait_readable(app_fd, 1000) && recv(app_fd, &rx, sizeof rx, 0) == (ssize_t)sizeof rx &&
              memcmp(&rx, &h2a, sizeof h2a) == 0,
          "app receives forwarded packet");

    struct DisplayPacket a2h = {kDisplayShowing, 1, 1, kDisplayVersion, 0};
    check(send(app_fd, &a2h, sizeof a2h, MSG_NOSIGNAL) == (ssize_t)sizeof a2h,
          "app sends packet into relay");
    memset(&rx, 0, sizeof rx);
    check(wait_readable(host_pair[0], 1000) &&
              recv(host_pair[0], &rx, sizeof rx, 0) == (ssize_t)sizeof rx &&
              memcmp(&rx, &a2h, sizeof a2h) == 0,
          "host receives forwarded packet");
    close(app_fd);
  } else {
    close(host_pair[0]);
  }
  pthread_join(th1, NULL);
  if (app_fd >= 0) check(arg1.rc == 3, "relay returns 3 when app closes first");
  close(host_pair[0]);
  close(host_pair[1]);

  // Case 2: host closes first -> exit code 0.
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, host_pair) != 0) {
    check(0, "create host socketpair for host-close test");
    unsetenv(IDROID_COMPANION_DISPLAY_ENV);
    close(listen_fd);
    return;
  }
  check(1, "create host socketpair for host-close test");

  struct RelayThreadArg arg2 = {host_pair[1], -1};
  pthread_t th2;
  if (pthread_create(&th2, NULL, run_relay_thread, &arg2) != 0) {
    check(0, "start relay thread (case 2)");
    close(host_pair[0]);
    close(host_pair[1]);
    unsetenv(IDROID_COMPANION_DISPLAY_ENV);
    close(listen_fd);
    return;
  }
  check(1, "start relay thread (case 2)");

  app_fd = wait_readable(listen_fd, 1000) ? accept(listen_fd, NULL, NULL) : -1;
  check(app_fd >= 0, "companion relay reconnected for case 2");
  close(host_pair[0]);
  pthread_join(th2, NULL);
  if (app_fd >= 0) {
    check(arg2.rc == 0, "relay returns 0 when host closes first");
    close(app_fd);
  }
  close(host_pair[1]);
  unsetenv(IDROID_COMPANION_DISPLAY_ENV);
  close(listen_fd);
}

int main(void) {
  alarm(10);
  snprintf(g_test_companion_name, sizeof g_test_companion_name, "idroid-display-relaytest-%ld",
           (long)getpid());
  test_carry_packet_and_fd();
  test_carry_rejects_truncated_packet();
  test_retry_release_paths();
  test_cli_validation();
  test_end_to_end_companion_relay();
  if (failures) {
    fprintf(stderr, "%d failure(s) out of %d checks\n", failures, checks);
    return 1;
  }
  printf("displayrelaytest: %d/%d checks passed\n", checks, checks);
  return 0;
}
