// SPDX-License-Identifier: GPL-3.0-or-later

#include "trap.h"

#include <atomic>
#include <signal.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>

#include "commpage.h"
#include "darwin.h"
#include "gen/trap_names.inc"
#include "log.h"
#include "signals.h"
#include "proc.h"
#include "vm.h"

namespace idroid::trap {
namespace {

// The guest's return addresses: lr, then the frame-pointer chain (frames are in guest
// memory, which is this process's memory).
void log_frames(int tid, const ucontext_t* uc) {
  char buf[1024];
  int n = snprintf(buf, sizeof buf, "[%d]   from %#llx lr %#llx", tid, (unsigned long long)uc->uc_mcontext.pc,
                   (unsigned long long)uc->uc_mcontext.regs[30]);
  uint64_t fp = uc->uc_mcontext.regs[29];
  for (int i = 0; i < 24 && !(fp & 7) && vm::range_in_guest(fp, 16); ++i) {
    uint64_t f[2];
    if (!copy_in(f, fp, sizeof f)) break;
    if (f[1] == 0) break;
    n += snprintf(buf + n, sizeof buf - n, " %#llx", (unsigned long long)(f[1] & 0xffffffffffull));
    if (n >= static_cast<int>(sizeof buf) - 24 || f[0] <= fp) break;
    fp = f[0];
  }
  logf("%s", buf);
}

// The LP64 prefix of dyld_all_image_infos and entries of its dyld_image_info array
// (dyld's mach-o/dyld_images.h). Log the runtime load addresses for offline symbolication.
void log_loaded_images(int tid) {
  struct ImageList { uint32_t version, count; uint64_t array; } list{};
  struct Image { uint64_t address, path, mod_date; };
  const auto info = proc::dyld_info();
  if (info.size < sizeof list || !copy_in(&list, info.address, sizeof list) ||
      !vm::range_in_guest(list.array, uint64_t{list.count} * sizeof(Image))) {
    logf("[%d] SIGABRT: dyld image list unavailable", tid);
    return;
  }
  constexpr uint32_t kMaxImages = 2048;
  logf("[%d] SIGABRT: dyld image count %u (limit %u)", tid, list.count, kMaxImages);
  for (uint32_t i = 0; i < list.count && i < kMaxImages; ++i) {
    Image image{};
    if (!copy_in(&image, list.array + i * sizeof image, sizeof image)) break;
    char path[1024];
    read_guest_log_string(image.path, path, sizeof path);
    logf("[%d] SIGABRT image %#llx %s", tid, (unsigned long long)image.address,
         path[0] ? path : "<path unavailable>");
  }
}

void log_failed_file_call(int tid, int n, const uint64_t* a, int err, uint64_t lr) {
  size_t path_arg;
  switch (n) {
    case gen::B_open: case gen::B_open_nocancel: case gen::B_open_dprotected_np:
    case gen::B_guarded_open_np: case gen::B_guarded_open_dprotected_np:
    case gen::B_statfs: case gen::B_statfs64:
      path_arg = 0;
      break;
    case gen::B_openat: case gen::B_openat_nocancel: case gen::B_openat_dprotected_np:
      path_arg = 1;
      break;
    default: return;
  }
  char path[1024];
  read_guest_log_string(a[path_arg], path, sizeof path);
  logf("[%d] %s failed: errno %d lr %#llx guest path \"%s\"", tid, bsd_name(n), err,
       (unsigned long long)lr, path[0] ? path : "<empty or unavailable>");
}

}  // namespace

const char* bsd_name(int n) {
  if (n >= 0 && n < static_cast<int>(sizeof gen::kBsd / sizeof gen::kBsd[0]) && gen::kBsd[n].name)
    return gen::kBsd[n].name;
  return "?";
}
const char* mach_name(int n) {
  if (n >= 0 && n < static_cast<int>(sizeof gen::kMach / sizeof gen::kMach[0]) && gen::kMach[n].name)
    return gen::kMach[n].name;
  return "?";
}

void dispatch(ucontext_t* uc) {
  // Probes go in once the program is past its start (dyld maps over the cache's pages).
  probe_tick();
  Ctx c{uc, current_thread()};
  uint64_t* x = c.x();
  uint64_t num = x[16];
  // The ARM time traps use a 32-bit call number in w16. The guest never sleeps.
  // XNU osfmk/mach/arm/traps.h: MACH_ARM_TRAP_ABSTIME and MACH_ARM_TRAP_CONTTIME.
  constexpr int32_t kArmAbsTime = -3, kArmContTime = -4;
  if (static_cast<int32_t>(num) == kArmAbsTime || static_cast<int32_t>(num) == kArmContTime) {
    x[0] = commpage::absolute_time();
    return;
  }
  if (num == 0x80000000ull) {  // platform call
    switch (static_cast<uint32_t>(x[3])) {
      case 2:  // set cthread: the guest's TPIDRRO_EL0, which its code reads from x18
        if (c.th) c.th->tsd = x[0];
        x[18] = x[0];
        break;
      case 3:
        x[0] = c.th ? c.th->tsd : x[18];
        break;
      default:
        ILOG(kMissing, "platform call %llu", (unsigned long long)x[3]);
        break;
    }
    return;
  }
  if (static_cast<int64_t>(num) < 0) {
    int n = static_cast<int>(-static_cast<int64_t>(num));
    uint64_t a[9];
    for (int i = 0; i < 9; ++i) a[i] = x[i];
    ILOG(kEnter, "[%d] > mach %s(%#llx, %#llx, %#llx, %#llx, %#llx, %#llx)", c.th ? c.th->host_tid : 0, mach_name(n),
         (unsigned long long)x[0], (unsigned long long)x[1], (unsigned long long)x[2],
         (unsigned long long)x[3], (unsigned long long)x[4], (unsigned long long)x[5]);
    if (log_on(Log::kTrap) && log_on(Log::kCaller)) log_frames(c.th ? c.th->host_tid : 0, uc);
    uint64_t kr = mach(c, n, a);
    ILOG(kTrap, "[%d] mach %s(%#llx, %#llx, %#llx, %#llx) = %#llx", c.th ? c.th->host_tid : 0,
         mach_name(n), (unsigned long long)a[0], (unsigned long long)a[1],
         (unsigned long long)a[2], (unsigned long long)a[3], (unsigned long long)kr);
    x[0] = kr;
    return;
  }
  int n = static_cast<int>(num);
  uint64_t a[9];
  if (n == 0) {
    n = static_cast<int>(x[0]);
    for (int i = 0; i < 8; ++i) a[i] = x[i + 1];
    a[8] = 0;
  } else {
    for (int i = 0; i < 9; ++i) a[i] = x[i];
  }
  ILOG(kEnter, "[%d] > %s(%#llx, %#llx, %#llx, %#llx)", c.th ? c.th->host_tid : 0, bsd_name(n),
       (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2], (unsigned long long)a[3]);
  const int tid = c.th ? c.th->host_tid : 0;
  const bool detailed_trace = g_trace_only[0] && log_on(Log::kTrap);
  constexpr uint64_t kGuestSigabrt = 6;
  if (detailed_trace && n == gen::B___pthread_kill && a[1] == kGuestSigabrt) {
    logf("[%d] SIGABRT requested: guest pid %d thread port %#llx", tid, proc::self_pid(),
         (unsigned long long)a[0]);
    log_frames(tid, uc);
    log_loaded_images(tid);
  } else if (log_on(Log::kTrap) && log_on(Log::kCaller)) {
    log_frames(tid, uc);
  }
  Sys r = bsd(c, n, a);
  if (detailed_trace && r.err) log_failed_file_call(tid, n, a, r.err, uc->uc_mcontext.regs[30]);
  ILOG(kTrap, "[%d] %s(%#llx, %#llx, %#llx, %#llx) = %s%#llx", tid,
       bsd_name(n), (unsigned long long)a[0], (unsigned long long)a[1], (unsigned long long)a[2],
       (unsigned long long)a[3], r.err ? "errno " : "",
       (unsigned long long)(r.err ? static_cast<uint64_t>(r.err) : r.v0));
  constexpr uint64_t kCarry = 1ull << 29;
  if (r.err) {
    x[0] = static_cast<uint64_t>(r.err);
    uc->uc_mcontext.pstate |= kCarry;
  } else {
    x[0] = r.v0;
    x[1] = r.v1;
    uc->uc_mcontext.pstate &= ~kCarry;
  }
}

void guest_crashed(int sig) {
  logf("ikernel: guest process ends on signal %d", sig);
  proc::on_exit(proc::linux_signal_to_darwin(sig));
  signal(sig, SIG_DFL);
  raise(sig);  // the parent's wait sees the signal
  _exit(128 + sig);
}

}  // namespace idroid::trap
