// SPDX-License-Identifier: GPL-3.0-or-later

// The time of day set by the host. XNU tells whoever asked with host_request_notification
// (mach/host_notify.h) when the calendar clock is set: libdispatch, which then programs its
// timers for a time of day (dispatch_walltime) again.
#pragma once
#include <time.h>

#include <cstdint>

namespace idroid::calendar {

// host_request_notification's notify_type.
inline constexpr int kChange = 0;  // HOST_NOTIFY_CALENDAR_CHANGE: set, or back from sleep
inline constexpr int kSet = 1;     // HOST_NOTIFY_CALENDAR_SET: set
inline constexpr int kTypes = 2;
inline constexpr uint32_t kReplyId = 950;  // HOST_CALENDAR_CHANGED_REPLYID; _SET_ is the next

// When the host booted, in ns of the time of day. now(clock) is that clock's time in ns. A pause
// between the reads would look like a clock that was set: read again, unless it goes on so.
template <class Now>
int64_t boot_time(Now now) {
  for (int tries = 0;; ++tries) {
    const int64_t before = now(CLOCK_BOOTTIME), day = now(CLOCK_REALTIME), after = now(CLOCK_BOOTTIME);
    if (after - before < 1'000'000 || tries == 20) return day - (before + (after - before) / 2);
  }
}

// Watches the host's clock for the whole system: in the first process, before the guest runs.
void watch();

}  // namespace idroid::calendar
