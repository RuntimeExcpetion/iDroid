// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static inline int64_t clock_socket_monotonic_us(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
    return -1;
  return (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

static inline int64_t clock_socket_deadline_us(int64_t budget_ms) {
  if (budget_ms <= 0) {
    errno = EINVAL;
    return -1;
  }
  int64_t now = clock_socket_monotonic_us();
  if (now < 0)
    return -1;
  if (budget_ms > (INT64_MAX - now) / 1000) {
    errno = EOVERFLOW;
    return -1;
  }
  return now + budget_ms * 1000;
}

static inline bool clock_socket_set_remaining_timeout(int fd, int opt,
                                                      int64_t deadline_us) {
  int64_t now = clock_socket_monotonic_us();
  if (now < 0)
    return false;
  if (now >= deadline_us) {
    errno = ETIMEDOUT;
    return false;
  }
  int64_t left = deadline_us - now;
  struct timeval tv = {.tv_sec = (time_t)(left / 1000000),
                       .tv_usec = (suseconds_t)(left % 1000000)};
  return setsockopt(fd, SOL_SOCKET, opt, &tv, sizeof(tv)) == 0;
}

static inline ssize_t clock_socket_send_once(int fd, const void *buf,
                                             size_t len) {
#ifdef MSG_NOSIGNAL
  return send(fd, buf, len, MSG_NOSIGNAL);
#else
  return send(fd, buf, len, 0);
#endif
}

// Transfer exactly size bytes on a blocking stream socket within one shared
// CLOCK_MONOTONIC deadline, recomputing the remaining SO_RCVTIMEO/SO_SNDTIMEO
// after EINTR and partial progress so neither can extend the wait indefinitely.
static inline bool clock_socket_transfer_all_until(int fd, void *msg,
                                                   size_t size, bool sending,
                                                   int64_t deadline_us) {
  if (size == 0)
    return true;
  int opt = sending ? SO_SNDTIMEO : SO_RCVTIMEO;
  if (!clock_socket_set_remaining_timeout(fd, opt, deadline_us))
    return false;
  char *p = (char *)msg;
  size_t left = size;
  while (left > 0) {
    ssize_t n =
        sending ? clock_socket_send_once(fd, p, left) : read(fd, p, left);
    if (n < 0 && errno == EINTR) {
      if (!clock_socket_set_remaining_timeout(fd, opt, deadline_us))
        return false;
      continue;
    }
    if (n <= 0)
      return false;
    p += (size_t)n;
    left -= (size_t)n;
    if (left > 0 && !clock_socket_set_remaining_timeout(fd, opt, deadline_us))
      return false;
  }
  return true;
}

static inline bool clock_socket_transfer_all(int fd, void *msg, size_t size,
                                             bool sending, int64_t budget_ms) {
  if (size == 0)
    return true;
  int64_t deadline_us = clock_socket_deadline_us(budget_ms);
  if (deadline_us < 0)
    return false;
  return clock_socket_transfer_all_until(fd, msg, size, sending, deadline_us);
}
