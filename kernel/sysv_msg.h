// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstdint>

#include "trap.h"

namespace idroid::sysv_msg {
void init();
void release(int32_t pid);
trap::Sys get(int32_t key, int flags);
trap::Sys send(int id, uint64_t msgp, uint64_t msgsz, int flags);
trap::Sys receive(int id, uint64_t msgp, uint64_t msgsz, int64_t msgtyp, int flags);
trap::Sys control(int id, int command, uint64_t arg);
}  // namespace idroid::sysv_msg
