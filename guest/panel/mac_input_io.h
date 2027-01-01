// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static inline int64_t mac_input_monotonic_us(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1;
  return (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

static inline int64_t mac_input_deadline_us(int64_t budget_ms) {
  int64_t now = mac_input_monotonic_us();
  if (now < 0 || budget_ms <= 0) {
    errno = ETIMEDOUT;
    return -1;
  }
  if (budget_ms > (INT64_MAX - now) / 1000) return INT64_MAX;
  return now + budget_ms * 1000;
}

static inline bool mac_input_set_remaining_timeout(int fd, int opt, int64_t deadline_us) {
  int64_t now = mac_input_monotonic_us();
  if (now < 0 || now >= deadline_us) {
    errno = ETIMEDOUT;
    return false;
  }
  int64_t left = deadline_us - now;
  struct timeval tv = {.tv_sec = (time_t)(left / 1000000),
                       .tv_usec = (suseconds_t)(left % 1000000)};
  return setsockopt(fd, SOL_SOCKET, opt, &tv, sizeof(tv)) == 0;
}

// Receive exactly len bytes within one shared CLOCK_MONOTONIC deadline,
// resuming after partial reads and EINTR without resetting SO_RCVTIMEO.
static inline bool mac_input_recv_all(int fd, uint8_t *buf, size_t len, int64_t deadline_us) {
  size_t got = 0;
  if (len > 0 && !mac_input_set_remaining_timeout(fd, SO_RCVTIMEO, deadline_us)) return false;
  while (got < len) {
    ssize_t r = recv(fd, buf + got, len - got, 0);
    if (r < 0 && errno == EINTR) {
      if (!mac_input_set_remaining_timeout(fd, SO_RCVTIMEO, deadline_us)) return false;
      continue;
    }
    if (r <= 0) return false;
    got += (size_t)r;
    if (got < len && !mac_input_set_remaining_timeout(fd, SO_RCVTIMEO, deadline_us)) return false;
  }
  return true;
}

// Write exactly len bytes within one shared CLOCK_MONOTONIC deadline using
// non-blocking I/O and poll(), avoiding EINTR resets and Linux SO_SNDTIMEO
// resets inside a single large write().
static inline bool mac_input_send_all(int fd, const uint8_t *buf, size_t len, int64_t deadline_us) {
  if (len == 0) return true;
  if (deadline_us < 0) {
    errno = ETIMEDOUT;
    return false;
  }
#ifdef __linux__
  const bool restore_flags = false;
  const int old_flags = 0;
  const int io_flags = MSG_DONTWAIT;
#else
  // XNU can ignore MSG_DONTWAIT on full AF_UNIX stream sockets, so ensure O_NONBLOCK.
  const int old_flags = fcntl(fd, F_GETFL, 0);
  if (old_flags < 0) return false;
  const bool restore_flags = (old_flags & O_NONBLOCK) == 0;
  if (restore_flags && fcntl(fd, F_SETFL, old_flags | O_NONBLOCK) != 0) return false;
  const int io_flags = 0;
#endif
  bool ok = false;
  int saved_errno = 0;
  size_t sent = 0;
  while (sent < len) {
    int64_t now = mac_input_monotonic_us();
    if (now < 0 || now >= deadline_us) {
      saved_errno = ETIMEDOUT;
      break;
    }
    ssize_t w = send(fd, buf + sent, len - sent, io_flags);
    if (w > 0) {
      sent += (size_t)w;
      continue;
    }
    if (w == 0) {
      saved_errno = EPIPE;
      break;
    }
    if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
      saved_errno = errno;
      break;
    }
    int64_t poll_now = mac_input_monotonic_us();
    if (poll_now < 0 || poll_now >= deadline_us) {
      saved_errno = ETIMEDOUT;
      break;
    }
    int64_t left_us = deadline_us - poll_now;
    int64_t wait64 = (left_us > INT64_MAX - 999LL) ? (INT64_MAX / 1000LL) : (left_us + 999LL) / 1000LL;
    int wait_ms = wait64 > INT_MAX ? INT_MAX : (int)wait64;
    struct pollfd pfd = {fd, POLLOUT, 0};
    int pr = poll(&pfd, 1, wait_ms);
    if (pr < 0 && errno != EINTR) {
      saved_errno = errno;
      break;
    }
    if (pr == 0) {
      saved_errno = ETIMEDOUT;
      break;
    }
  }
  if (sent == len) ok = true;
  if (restore_flags) (void)fcntl(fd, F_SETFL, old_flags);
  if (!ok) errno = saved_errno;
  return ok;
}
