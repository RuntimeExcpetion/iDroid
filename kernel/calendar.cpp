// SPDX-License-Identifier: GPL-3.0-or-later

#include "calendar.h"

#include <fcntl.h>
#include <pthread.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "fileport.h"
#include "ipc.h"
#include "log.h"
#include "open_guard.h"
#include "signals.h"

namespace idroid::calendar {
namespace {

// Linux cancels such a timer when its host sleeps too. Less than this between the time of day
// and the time since boot is not a clock that was set.
constexpr int64_t kStepNs = 100'000'000;

int64_t now_ns(clockid_t clock) {
  struct timespec ts;
  clock_gettime(clock, &ts);
  return ts.tv_sec * 1'000'000'000ll + ts.tv_nsec;
}

void* watch_main(void* arg) {
  const int fd = static_cast<int>(reinterpret_cast<intptr_t>(arg));
  int64_t was = boot_time(now_ns);
  while (true) {
    uint64_t ticks;
    const ssize_t got = read(fd, &ticks, sizeof ticks);
    if (got < 0 && errno == EINTR) continue;
    if (got >= 0 || errno != ECANCELED) break;  // never due: not this timer any more
    const int64_t is = boot_time(now_ns);
    const int64_t step = is - was;
    was = is;
    ipc::host_notify(kChange);
    if (step > -kStepNs && step < kStepNs) continue;
    logf("ikernel: the host's clock was set (%+lld ms)", static_cast<long long>(step / 1'000'000));
    ipc::host_notify(kSet);
  }
  logf("ikernel: no longer watching the host's clock (errno %d)", errno);
  Hold hold(trap::g_open_lock);
  close(fd);
  trap::g_clock_fd = -1;
  return nullptr;
}

}  // namespace

void watch() {
  Hold hold(trap::g_open_lock);
  // A timer that is never due. Setting the clock ends the read with ECANCELED.
  int fd = timerfd_create(CLOCK_REALTIME, TFD_CLOEXEC);
  if (fd >= 0) {  // out of the guest's reach
    const int high = fcntl(fd, F_DUPFD_CLOEXEC, fileport::kPrivate);
    close(fd);
    fd = high;
  }
  struct itimerspec never{};
  never.it_value.tv_sec = INT64_MAX / 1'000'000'000;
  pthread_t thread;
  int err = 0;
  if (fd < 0 || timerfd_settime(fd, TFD_TIMER_ABSTIME | TFD_TIMER_CANCEL_ON_SET, &never, nullptr)) err = errno;
  else err = create_host_thread(&thread, nullptr, watch_main, reinterpret_cast<void*>(static_cast<intptr_t>(fd)));
  if (err) {
    logf("ikernel: cannot watch the host's clock (errno %d)", err);
    if (fd >= 0) close(fd);
    return;
  }
  trap::g_clock_fd = fd;
  pthread_detach(thread);
}

}  // namespace idroid::calendar
