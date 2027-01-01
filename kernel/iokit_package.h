// SPDX-License-Identifier: GPL-3.0-or-later

// IOKit services of packages (experimental). A package of the rootless bootstrap can
// publish an IOKit service: a manifest names its class, its properties and a Unix socket
// (tools/fwprep/iokitsvc.go makes of the manifests the file ikernel reads), and a daemon of
// the package answers on that socket what a client asks of the service. ikernel keeps one
// connection to the daemon for each connection a client opens, so the daemon learns of a
// client that goes away, by its own doing or not, as the end of that connection.
//
// What crosses the socket, all numbers little-endian, a request and then its answer:
//
//   request   u32 magic "IDKS"  u32 kind  u32 pid  u32 code
//             u32 scalars  u32 bytes  u32 scalars wanted  u32 bytes wanted
//             u64 scalar...  byte...
//   answer    u32 magic "IDKS"  i32 result (an IOReturn)  u32 scalars  u32 bytes
//             u64 scalar...  byte...
//
// kind 1 opens (the first request of a connection): code is the type the client gave
// IOServiceOpen and the bytes are the service's class; a result other than 0 refuses the
// client, with that result. kind 2 is a method: code is its selector, the scalars and bytes
// are its input (a structure of any size the client passed, in line), and the answer has at
// most as many scalars and bytes as wanted. Asynchronous methods, notifications, mapped
// memory and traps are not passed on.
#pragma once
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <fcntl.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <string>
#include <vector>

#include "fileport.h"
#include "path.h"

namespace idroid::iokit_package {

inline constexpr uint32_t kMagic = 0x534b4449;  // "IDKS"
inline constexpr uint32_t kOpen = 1;
inline constexpr uint32_t kMethod = 2;
inline constexpr uint32_t kMaxScalars = 16;
inline constexpr uint32_t kMaxBytes = 1u << 20;  // of a structure, either way
// How long a daemon has for an answer before the client gets its call back.
inline constexpr int kTimeoutSeconds = 10;

inline constexpr int32_t kNotReady = static_cast<int32_t>(0xe00002d8);     // kIOReturnNotReady
inline constexpr int32_t kNotAttached = static_cast<int32_t>(0xe00002d9);  // kIOReturnNotAttached
inline constexpr int32_t kTimeout = static_cast<int32_t>(0xe00002d6);      // kIOReturnTimeout
inline constexpr int32_t kIPCError = static_cast<int32_t>(0xe00002bf);     // kIOReturnIPCError
inline constexpr int32_t kTooLarge = static_cast<int32_t>(0xe00002c4);     // kIOReturnMessageTooLarge

struct Header {
  uint32_t magic, kind, pid, code, scalars, bytes, scalars_wanted, bytes_wanted;
};
struct Answer {
  uint32_t magic;
  int32_t result;
  uint32_t scalars, bytes;
};

inline int64_t monotonic_us() {
  timespec now{};
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1;
  return static_cast<int64_t>(now.tv_sec) * 1'000'000LL + now.tv_nsec / 1'000LL;
}

struct TimeoutGuard {
  int fd;
  int opt;
  timeval orig{};
  bool valid = false;
  bool dirty = false;

  TimeoutGuard(int fd_, int opt_) : fd(fd_), opt(opt_) {
    socklen_t len = sizeof orig;
    if (getsockopt(fd, SOL_SOCKET, opt, &orig, &len) == 0 && len == sizeof orig) valid = true;
  }
  ~TimeoutGuard() {
    if (!dirty || !valid) return;
    const int saved = errno;
    setsockopt(fd, SOL_SOCKET, opt, &orig, sizeof orig);
    errno = saved;
  }
  int64_t deadline(int64_t now, int64_t fallback_deadline) const {
    if (!valid || orig.tv_sec < 0 || orig.tv_usec < 0 || (orig.tv_sec == 0 && orig.tv_usec == 0))
      return fallback_deadline;
    const int64_t budget_us = fallback_deadline - now;
    const int64_t sec = static_cast<int64_t>(orig.tv_sec);
    const int64_t usec = static_cast<int64_t>(orig.tv_usec);
    if (sec <= budget_us / 1'000'000LL && usec < budget_us - sec * 1'000'000LL)
      return now + sec * 1'000'000LL + usec;
    return fallback_deadline;
  }
};

inline bool set_remaining_timeout(int fd, int opt, int64_t deadline, bool* dirty = nullptr) {
  const int64_t now = monotonic_us();
  if (now < 0 || now >= deadline) {
    errno = EAGAIN;
    return false;
  }
  const int64_t left = deadline - now;
  const timeval tv{
      static_cast<time_t>(left / 1'000'000LL),
      static_cast<suseconds_t>(left % 1'000'000LL),
  };
  if (setsockopt(fd, SOL_SOCKET, opt, &tv, sizeof tv) != 0) return false;
  if (dirty) *dirty = true;
  return true;
}

inline bool send_all(int fd, const void* data, size_t n) {
  const char* p = static_cast<const char*>(data);
  while (n) {
    ssize_t w = ::send(fd, p, n, MSG_NOSIGNAL);
    if (w < 0 && errno == EINTR) continue;
    if (w == 0) {
      errno = 0;
      return false;
    }
    if (w < 0) return false;
    p += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

inline bool send_all(int fd, const void* data, size_t n, int64_t deadline, bool* timeout_dirty = nullptr) {
  const char* p = static_cast<const char*>(data);
  if (n && !set_remaining_timeout(fd, SO_SNDTIMEO, deadline, timeout_dirty)) return false;
  while (n) {
    ssize_t w = ::send(fd, p, n, MSG_NOSIGNAL);
    if (w < 0 && errno == EINTR) {
      if (!set_remaining_timeout(fd, SO_SNDTIMEO, deadline, timeout_dirty)) return false;
      continue;
    }
    if (w == 0) {
      errno = 0;
      return false;
    }
    if (w < 0) return false;
    p += w;
    n -= static_cast<size_t>(w);
    if (n && !set_remaining_timeout(fd, SO_SNDTIMEO, deadline, timeout_dirty)) return false;
  }
  return true;
}

inline bool recv_all(int fd, void* data, size_t n) {
  char* p = static_cast<char*>(data);
  while (n) {
    ssize_t r = ::recv(fd, p, n, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r == 0) {
      errno = 0;
      return false;
    }
    if (r < 0) return false;
    p += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}

inline bool recv_all(int fd, void* data, size_t n, int64_t deadline, bool* timeout_dirty = nullptr) {
  char* p = static_cast<char*>(data);
  if (n && !set_remaining_timeout(fd, SO_RCVTIMEO, deadline, timeout_dirty)) return false;
  while (n) {
    ssize_t r = ::recv(fd, p, n, 0);
    if (r < 0 && errno == EINTR) {
      if (!set_remaining_timeout(fd, SO_RCVTIMEO, deadline, timeout_dirty)) return false;
      continue;
    }
    if (r == 0) {
      errno = 0;
      return false;
    }
    if (r < 0) return false;
    p += r;
    n -= static_cast<size_t>(r);
    if (n && !set_remaining_timeout(fd, SO_RCVTIMEO, deadline, timeout_dirty)) return false;
  }
  return true;
}

// One request and its answer. A daemon that is gone, slow or wrong gives a result, never a
// wait without end; the connection is of no use after any result but the daemon's own.
inline int32_t exchange(int fd, uint32_t kind, uint32_t pid, uint32_t code, const std::vector<uint64_t>& scalars,
                        const std::string& bytes, uint32_t scalars_wanted, uint32_t bytes_wanted,
                        std::vector<uint64_t>* out_scalars, std::vector<uint8_t>* out_bytes, bool* broken,
                        int64_t timeout_ms = kTimeoutSeconds * 1000LL) {
  *broken = true;
  if (scalars.size() > kMaxScalars || bytes.size() > kMaxBytes) {
    *broken = false;
    return kTooLarge;
  }
  if (scalars_wanted > kMaxScalars) scalars_wanted = kMaxScalars;
  if (bytes_wanted > kMaxBytes) bytes_wanted = kMaxBytes;
  const int64_t now = monotonic_us();
  if (now < 0 || timeout_ms <= 0) return kTimeout;
  const int64_t exchange_deadline = now + timeout_ms * 1'000LL;
  TimeoutGuard snd_guard(fd, SO_SNDTIMEO);
  TimeoutGuard rcv_guard(fd, SO_RCVTIMEO);
  const int64_t send_deadline = snd_guard.deadline(now, exchange_deadline);
  const int64_t recv_deadline = rcv_guard.deadline(now, exchange_deadline);
  const Header h = {kMagic, kind, pid, code, static_cast<uint32_t>(scalars.size()),
                    static_cast<uint32_t>(bytes.size()), scalars_wanted, bytes_wanted};
  if (!send_all(fd, &h, sizeof h, send_deadline, &snd_guard.dirty) ||
      !send_all(fd, scalars.data(), 8 * scalars.size(), send_deadline, &snd_guard.dirty) ||
      !send_all(fd, bytes.data(), bytes.size(), send_deadline, &snd_guard.dirty))
    return errno == EAGAIN || errno == EWOULDBLOCK ? kTimeout : kNotAttached;
  Answer a;
  if (!recv_all(fd, &a, sizeof a, recv_deadline, &rcv_guard.dirty))
    return errno == EAGAIN || errno == EWOULDBLOCK ? kTimeout : kNotAttached;
  if (a.magic != kMagic || a.scalars > scalars_wanted || a.bytes > bytes_wanted) return kIPCError;
  out_scalars->assign(a.scalars, 0);
  out_bytes->assign(a.bytes, 0);
  if (!recv_all(fd, out_scalars->data(), 8 * size_t{a.scalars}, recv_deadline, &rcv_guard.dirty) ||
      !recv_all(fd, out_bytes->data(), a.bytes, recv_deadline, &rcv_guard.dirty))
    return errno == EAGAIN || errno == EWOULDBLOCK ? kTimeout : kNotAttached;
  *broken = false;
  return a.result;
}

// A connection to the daemon that listens on a socket of the guest's, out of the guest's
// descriptors, or -1. (As bind and connect name such a socket: bsd_net.cpp, read_local.)
inline int connect_guest(const char* guest_socket) {
  char host[path::kMax];
  if (path::resolve(guest_socket, true, host) != 0) return -1;
  sockaddr_un un = {};
  un.sun_family = AF_UNIX;
  int dir = -1;
  const size_t n = strlen(host);
  if (n < sizeof un.sun_path) {
    memcpy(un.sun_path, host, n + 1);
  } else {
    // Longer than a socket's address may be: by way of its directory.
    char* slash = strrchr(host, '/');
    if (!slash) return -1;
    *slash = 0;
    dir = ::open(host, O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return -1;
    if (snprintf(un.sun_path, sizeof un.sun_path, "/proc/self/fd/%d/%s", dir, slash + 1) >=
        static_cast<int>(sizeof un.sun_path)) {
      ::close(dir);
      return -1;
    }
  }
  int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd >= 0) {
    const timeval limit = {kTimeoutSeconds, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
    if (::connect(fd, reinterpret_cast<sockaddr*>(&un), sizeof un) != 0) {
      ::close(fd);
      fd = -1;
    }
  }
  if (dir >= 0) ::close(dir);
  if (fd < 0) return -1;
  const int high = fcntl(fd, F_DUPFD_CLOEXEC, fileport::kPrivate);
  ::close(fd);
  return high;
}

// Opens a client's connection to a service: the descriptor to pass its methods on, or -1
// with the result the client gets (the daemon's refusal, or that it is not there).
inline int open(const char* guest_socket, const std::string& cls, uint32_t pid, uint32_t type, int32_t* result) {
  int fd = connect_guest(guest_socket);
  if (fd < 0) {
    *result = kNotReady;
    return -1;
  }
  std::vector<uint64_t> scalars;
  std::vector<uint8_t> bytes;
  bool broken;
  *result = exchange(fd, kOpen, pid, type, {}, cls, 0, 0, &scalars, &bytes, &broken);
  if (*result != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

}  // namespace idroid::iokit_package
