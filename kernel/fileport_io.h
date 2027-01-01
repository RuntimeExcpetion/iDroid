// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <poll.h>
#include <sys/socket.h>

#include <cerrno>
#include <climits>
#include <cstdint>
#include <ctime>

namespace idroid::fileport_io {

constexpr int64_t kRelayTimeoutUs = 5'000'000LL;
constexpr int64_t kNoDeadline = -1;

inline int64_t monotonic_us() {
  timespec ts{};
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return -1;
  return static_cast<int64_t>(ts.tv_sec) * 1'000'000LL + ts.tv_nsec / 1'000LL;
}

// Returns 0 on clock failure so deadline callers fail promptly with EAGAIN.
inline int64_t deadline_after(int64_t timeout_us) {
  const int64_t now = monotonic_us();
  if (now < 0) return 0;
  if (timeout_us <= 0) return now;
  if (now > INT64_MAX - timeout_us) return INT64_MAX;
  return now + timeout_us;
}

inline int remaining_ms(int64_t deadline_us) {
  const int64_t now = monotonic_us();
  if (now < 0 || now >= deadline_us) return 0;
  const int64_t left_us = deadline_us - now;
  const int64_t ms = (left_us > INT64_MAX - 999) ? (INT64_MAX / 1000) : (left_us + 999) / 1000;
  return ms > INT_MAX ? INT_MAX : static_cast<int>(ms);
}

inline ssize_t sendmsg_deadline(int fd, const msghdr* msg, int flags, int64_t deadline_us) {
  if ((flags & MSG_DONTWAIT) || deadline_us == kNoDeadline) {
    ssize_t n;
    do {
      n = sendmsg(fd, msg, flags);
    } while (n < 0 && errno == EINTR);
    return n;
  }
  if (deadline_us == 0) {
    errno = EAGAIN;
    return -1;
  }
  while (true) {
    const ssize_t n = sendmsg(fd, msg, flags | MSG_DONTWAIT);
    if (n >= 0) return n;
    if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return -1;
    const int wait_ms = remaining_ms(deadline_us);
    if (wait_ms <= 0) {
      errno = EAGAIN;
      return -1;
    }
    pollfd p{fd, POLLOUT, 0};
    const int pr = poll(&p, 1, wait_ms);
    if (pr < 0 && errno != EINTR) return -1;
    if (pr == 0) {
      errno = EAGAIN;
      return -1;
    }
  }
}

inline ssize_t recvmsg_deadline(int fd, msghdr* msg, int flags, int64_t deadline_us) {
  if ((flags & MSG_DONTWAIT) || deadline_us == kNoDeadline) {
    ssize_t n;
    do {
      n = recvmsg(fd, msg, flags);
    } while (n < 0 && errno == EINTR);
    return n;
  }
  if (deadline_us == 0) {
    errno = EAGAIN;
    return -1;
  }
  while (true) {
    const ssize_t n = recvmsg(fd, msg, flags | MSG_DONTWAIT);
    if (n >= 0) return n;
    if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) return -1;
    const int wait_ms = remaining_ms(deadline_us);
    if (wait_ms <= 0) {
      errno = EAGAIN;
      return -1;
    }
    pollfd p{fd, POLLIN, 0};
    const int pr = poll(&p, 1, wait_ms);
    if (pr < 0 && errno != EINTR) return -1;
    if (pr == 0) {
      errno = EAGAIN;
      return -1;
    }
  }
}

}  // namespace idroid::fileport_io
