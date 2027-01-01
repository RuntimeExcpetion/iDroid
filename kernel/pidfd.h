// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#ifdef __ANDROID__
#include <android/api-level.h>
#endif
#include <fcntl.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace idroid::pidfd {

// Android's app filter can deliver SIGSYS instead of ENOSYS. The two calls
// became available to apps in different releases. A static Android build
// running on ordinary Linux reports a negative API level.
inline bool allowed(int since) {
#ifdef __ANDROID__
  static const int api = android_get_device_api_level();
  return api < 0 || api >= since;
#else
  return true;
#endif
}

inline int open(pid_t pid) {
  if (!allowed(30)) {
    errno = ENOSYS;
    return -1;
  }
  return static_cast<int>(syscall(SYS_pidfd_open, pid, 0u));
}

// When a process started, in clock ticks since boot, or 0 with errno: with its pid, which process it is.
inline uint64_t start_time(pid_t pid) {
  char text[512];
  snprintf(text, sizeof text, "/proc/%d/stat", pid);
  int fd = ::open(text, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return 0;
  ssize_t n = read(fd, text, sizeof text - 1);
  close(fd);
  text[n > 0 ? n : 0] = 0;
  char* p = strrchr(text, ')');  // the end of field 2, the name, which can have spaces
  for (int field = 2; p && field < 22; ++field) p = strchr(p + 1, ' ');
  return p ? strtoull(p, nullptr, 10) : 0;
}

// With started, only from the process that started then: its pid can be another one's by now.
inline int duplicate(pid_t pid, int fd, const uint64_t* started = nullptr) {
  if (!allowed(31)) {
    errno = ENOSYS;
    return -1;
  }
  int pfd = open(pid);
  if (pfd < 0) return -1;
  int copy = -1;
  // Looked at after pidfd_open, so a process that gets the pid later is not taken for this one.
  if (started && (!*started || start_time(pid) != *started)) errno = ESRCH;
  else copy = static_cast<int>(syscall(SYS_pidfd_getfd, pfd, fd, 0u));
  int err = errno;
  close(pfd);
  errno = err;
  return copy;
}

}  // namespace idroid::pidfd
