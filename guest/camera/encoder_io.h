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
#include <time.h>
#include <unistd.h>

static inline int64_t encoder_io_monotonic_us(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1;
  return (int64_t)now.tv_sec * 1000000LL + now.tv_nsec / 1000LL;
}

static inline int64_t encoder_io_deadline_us(int64_t budget_ms) {
  int64_t now = encoder_io_monotonic_us();
  if (now < 0 || budget_ms <= 0) {
    errno = ETIMEDOUT;
    return -1;
  }
  if (budget_ms > (INT64_MAX - now) / 1000LL) return INT64_MAX;
  return now + budget_ms * 1000LL;
}

static inline int encoder_io_remaining_ms(int64_t deadline_us) {
  int64_t now = encoder_io_monotonic_us();
  if (now < 0 || now >= deadline_us) return 0;
  int64_t left_us = deadline_us - now;
  int64_t ms = (left_us > INT64_MAX - 999LL) ? (INT64_MAX / 1000LL) : (left_us + 999LL) / 1000LL;
  return ms > INT_MAX ? INT_MAX : (int)ms;
}

// Transfer count bytes on the encoder Unix socket within one shared CLOCK_MONOTONIC
// deadline using non-blocking I/O and poll(), so neither repeated EINTR nor slow
// partial transfers can extend the budget. Also avoids mutating socket timeout
// options and avoids the Linux SO_SNDTIMEO reset inside a single large send().
static inline bool encoder_io_transfer_deadline(int fd, void *bytes, size_t count,
                                                bool send_frame, int64_t deadline_us) {
  if (count == 0) return true;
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
  // Production callers (encoder.m) set O_NONBLOCK once at open time to avoid F_SETFL races.
  const int old_flags = fcntl(fd, F_GETFL, 0);
  if (old_flags < 0) return false;
  const bool restore_flags = (old_flags & O_NONBLOCK) == 0;
  if (restore_flags && fcntl(fd, F_SETFL, old_flags | O_NONBLOCK) != 0) return false;
  const int io_flags = 0;
#endif
  bool ok = false;
  int saved_errno = 0;
  uint8_t *p = (uint8_t *)bytes;
  while (count > 0) {
    int64_t now = encoder_io_monotonic_us();
    if (now < 0 || now >= deadline_us) {
      saved_errno = ETIMEDOUT;
      break;
    }
    // ikernel suppresses SIGPIPE on send when the Android codec disconnects.
    ssize_t n = send_frame ? send(fd, p, count, io_flags) : recv(fd, p, count, io_flags);
    if (n > 0) {
      p += n;
      count -= (size_t)n;
      continue;
    }
    if (n == 0) {
      saved_errno = EPIPE;
      break;
    }
    if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
      saved_errno = errno;
      break;
    }
    int wait_ms = encoder_io_remaining_ms(deadline_us);
    if (wait_ms <= 0) {
      saved_errno = ETIMEDOUT;
      break;
    }
    struct pollfd pfd = {fd, send_frame ? POLLOUT : POLLIN, 0};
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
  if (count == 0) ok = true;
  if (restore_flags) (void)fcntl(fd, F_SETFL, old_flags);
  if (!ok) errno = saved_errno;
  return ok;
}

static inline bool encoder_io_transfer(int fd, void *bytes, size_t count,
                                       bool send_frame, int64_t budget_ms) {
  if (count == 0) return true;
  int64_t deadline_us = encoder_io_deadline_us(budget_ms);
  if (deadline_us < 0) return false;
  return encoder_io_transfer_deadline(fd, bytes, count, send_frame, deadline_us);
}
