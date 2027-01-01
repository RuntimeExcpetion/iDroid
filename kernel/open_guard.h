// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <vector>

#include "lock.h"

namespace idroid::trap {

// Serializes private descriptor creation with change_fd and open_before_fork.
// A temporary descriptor must be closed before unlocking or recorded in
// g_pending_opens for replacement checks and cleanup in the child.
inline Lock g_open_lock;
inline bool g_execing = false;  // guarded by g_open_lock
inline std::vector<int> g_pending_opens;
// Active /proc/<pid>/maps fd held by memobj's background collector (guarded by g_open_lock):
// protected from guest close/dup2 and closed in forked children by open_after_fork(true).
inline int g_collector_fd = -1;
// The same for the first process's timer that hears the host's clock being set (calendar::watch).
inline int g_clock_fd = -1;
// Whether this process ever took a record lock (fcntl), which the close of any descriptor of its file
// drops. Set under g_open_lock, before the lock is taken.
inline bool g_record_locked = false;

}  // namespace idroid::trap
