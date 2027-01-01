// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>

namespace idroid::motion_socket {

inline int64_t monotonic_us() {
  timespec now{};
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1;
  return static_cast<int64_t>(now.tv_sec) * 1'000'000LL + now.tv_nsec / 1'000LL;
}

inline int64_t deadline_us(int64_t budget_ms) {
  const int64_t now = monotonic_us();
  if (now < 0 || budget_ms <= 0) return -1;
  return now + budget_ms * 1'000LL;
}

inline bool set_remaining_timeout(int fd, int64_t deadline) {
  const int64_t now = monotonic_us();
  if (now < 0 || now >= deadline) {
    errno = ETIMEDOUT;
    return false;
  }
  const int64_t left = deadline - now;
  const timeval tv{
      static_cast<time_t>(left / 1'000'000LL),
      static_cast<suseconds_t>(left % 1'000'000LL),
  };
  return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) == 0;
}

// Receive exactly len bytes within one shared CLOCK_MONOTONIC deadline,
// resuming after EINTR and short reads without extending SO_RCVTIMEO.
inline bool recv_all(int fd, uint8_t* buf, size_t len, int64_t deadline) {
  size_t got = 0;
  if (len > 0 && !set_remaining_timeout(fd, deadline)) return false;
  while (got < len) {
    const ssize_t r = recv(fd, buf + got, len - got, 0);
    if (r < 0 && errno == EINTR) {
      if (!set_remaining_timeout(fd, deadline)) return false;
      continue;
    }
    if (r <= 0) return false;
    got += static_cast<size_t>(r);
    if (got < len && !set_remaining_timeout(fd, deadline)) return false;
  }
  return true;
}

}  // namespace idroid::motion_socket
