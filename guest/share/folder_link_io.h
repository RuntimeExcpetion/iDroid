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

static inline int64_t folder_link_monotonic_us(void) {
  struct timespec now;
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
    return -1;
  return (int64_t)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

static inline int64_t folder_link_deadline_us(int64_t budget_ms) {
  if (budget_ms <= 0) {
    errno = EINVAL;
    return -1;
  }
  int64_t now = folder_link_monotonic_us();
  if (now < 0)
    return -1;
  if (budget_ms > (INT64_MAX - now) / 1000) {
    errno = EOVERFLOW;
    return -1;
  }
  return now + budget_ms * 1000;
}

static inline bool folder_link_set_remaining_timeout(int fd, int opt,
                                                     int64_t deadline_us) {
  int64_t now = folder_link_monotonic_us();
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

static inline ssize_t folder_link_send_once(int fd, const void *buf,
                                            size_t len) {
#ifdef MSG_NOSIGNAL
  return send(fd, buf, len, MSG_NOSIGNAL);
#else
  return send(fd, buf, len, 0);
#endif
}

// Transfer exactly size bytes on /dev/idroid-folder within one shared
// CLOCK_MONOTONIC deadline, updating SO_SNDTIMEO/SO_RCVTIMEO after EINTR and
// partial I/O so stalled writes and interrupted or dribbled reads stay bounded.
static inline bool folder_link_transfer_all_until(int fd, void *buffer,
                                                  size_t size, bool sending,
                                                  int64_t deadline_us) {
  if (size == 0)
    return true;
  int opt = sending ? SO_SNDTIMEO : SO_RCVTIMEO;
  if (!folder_link_set_remaining_timeout(fd, opt, deadline_us))
    return false;
  uint8_t *p = (uint8_t *)buffer;
  size_t left = size;
  while (left > 0) {
    ssize_t n =
        sending ? folder_link_send_once(fd, p, left) : read(fd, p, left);
    if (n < 0 && errno == EINTR) {
      if (!folder_link_set_remaining_timeout(fd, opt, deadline_us))
        return false;
      continue;
    }
    if (n <= 0)
      return false;
    p += (size_t)n;
    left -= (size_t)n;
    if (left > 0 && !folder_link_set_remaining_timeout(fd, opt, deadline_us))
      return false;
  }
  return true;
}

static inline bool folder_link_transfer_all(int fd, void *buffer, size_t size,
                                            bool sending, int64_t budget_ms) {
  if (size == 0)
    return true;
  int64_t deadline_us = folder_link_deadline_us(budget_ms);
  if (deadline_us < 0)
    return false;
  return folder_link_transfer_all_until(fd, buffer, size, sending, deadline_us);
}
