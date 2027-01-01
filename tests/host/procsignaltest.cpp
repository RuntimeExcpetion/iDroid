// SPDX-License-Identifier: GPL-3.0-or-later

// Hold a fork/spawn reservation between publishing its guest and host PIDs.
// Include proc.cpp to set up that state without racing a real fork.
#include "../../kernel/proc.cpp"

#include <pthread.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>

#include <new>
#include <tuple>

static bool g_grant_memstat_entitlement = false;
static bool g_mac = false;

namespace idroid {
namespace identity { bool vision() { return false; } }
bool guest_signal_is_caught(int) { return false; }
bool guest_signal_for_host(int dsig) { return dsig != 11; }
namespace identity {
bool mac() { return g_mac; }
}  // namespace identity
}  // namespace idroid

namespace idroid::trap {
bool entitlement(const char*, const char* key, char*, size_t) {
  return g_grant_memstat_entitlement && key && !strcmp(key, "com.apple.private.memorystatus");
}
bool copy_in(void* dst, uint64_t src, size_t n) {
  iovec local{dst, n}, remote{reinterpret_cast<void*>(src), n};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  iovec local{const_cast<void*>(src), n}, remote{reinterpret_cast<void*>(dst), n};
  return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
}  // namespace idroid::trap

namespace idroid::mig {
uint64_t task_limit_bytes() { return 3ull << 30; }
}  // namespace idroid::mig

namespace p = idroid::proc;
static int calls;
static pid_t target;
static int signo;
static bool to_self;  // a signal to this process itself is sent

// Link with --wrap=kill so even a regression cannot signal the host group.
extern "C" int __wrap_kill(pid_t pid, int sig) {
  ++calls;
  target = pid;
  signo = sig;
  if (to_self && pid == getpid()) return static_cast<int>(syscall(SYS_kill, pid, sig));
  return 0;
}

// The clock and the memory of the host that shed_under_pressure() sees, while fake_now is set.
static int64_t fake_now;
static char fake_meminfo[160];
extern "C" int __real_clock_gettime(clockid_t id, timespec* t);
extern "C" int __wrap_clock_gettime(clockid_t id, timespec* t) {
  if (!fake_now) return __real_clock_gettime(id, t);
  *t = {static_cast<time_t>(fake_now / 1000000000), static_cast<long>(fake_now % 1000000000)};
  return 0;
}
extern "C" FILE* __real_fopen(const char* path, const char* mode);
extern "C" FILE* __wrap_fopen(const char* path, const char* mode) {
  if (fake_now && !strcmp(path, "/proc/meminfo"))
    return fmemopen(fake_meminfo, strlen(fake_meminfo), "r");
  return __real_fopen(path, mode);
}

int main() {
  // Fail safely if this test was built without the linker wrapper.
  if (::kill(getpid(), 0) != 0 || calls != 1) return 1;
  calls = 0;
  idroid::shm::init();
  static p::Table table{};
  p::g = &table;
  p::self().pid = 1;
  auto& child = table.procs[1];
  child.used = true;
  child.pid = 2;
  child.suspend_count = 1;

  auto send = [&](int sig) {
    idroid::trap::Ctx ctx{};
    uint64_t args[] = {static_cast<uint64_t>(child.pid), static_cast<uint64_t>(sig), 0};
    return p::kill(ctx, args).err;
  };
  constexpr int kContinue = 19;  // Darwin SIGCONT
  int probe = send(0);
  int cont = send(kContinue);
  int killed = send(9);  // Darwin SIGKILL
  if (probe || cont != idroid::darwin::ESRCH_ || killed != idroid::darwin::ESRCH_ ||
      calls || child.suspend_count != 1 || child.suspend_seq.load()) {
    fprintf(stderr, "reservation: probe=%d cont=%d kill=%d calls=%d target=%d suspended=%d\n",
            probe, cont, killed, calls, target, child.suspend_count);
    return 1;
  }

  child.host_pid = getpid();
  if (send(kContinue) || calls != 1 || target != child.host_pid || signo != SIGCONT ||
      child.suspend_count || !child.suspend_seq.load()) {
    fprintf(stderr, "published child did not resume\n");
    return 1;
  }

  // Numbers outside 0..31 are refused with EINVAL, before the pid is looked at, and nothing
  // reaches the host: a real-time number and the kernel's own suspend number included.
  calls = 0;
  const int einval = idroid::darwin::EINVAL_;
  for (int bad : {32, 33, 63, 64, 99, -1, -32, 0x7fffffff}) {
    if (send(bad) != einval) {
      fprintf(stderr, "signal %d to a live process: not EINVAL\n", bad);
      return 1;
    }
    idroid::trap::Ctx ctx{};
    uint64_t gone[] = {static_cast<uint64_t>(99999), static_cast<uint64_t>(static_cast<int64_t>(bad)), 0};
    if (p::kill(ctx, gone).err != einval) {
      fprintf(stderr, "signal %d to a missing pid: not EINVAL\n", bad);
      return 1;
    }
    // Group forms too.
    uint64_t group[] = {static_cast<uint64_t>(static_cast<int64_t>(-1)),
                        static_cast<uint64_t>(static_cast<int64_t>(bad)), 0};
    uint64_t own[] = {0, static_cast<uint64_t>(static_cast<int64_t>(bad)), 0};
    if (p::kill(ctx, group).err != einval || p::kill(ctx, own).err != einval) {
      fprintf(stderr, "signal %d to a group: not EINVAL\n", bad);
      return 1;
    }
  }
  if (calls) {
    fprintf(stderr, "a refused signal reached the host (%d calls)\n", calls);
    return 1;
  }
  // Number 0 only probes, and the last valid number is accepted; a missing pid is still ESRCH.
  idroid::trap::Ctx ctx{};
  uint64_t gone0[] = {99999, 0, 0};
  uint64_t gone31[] = {99999, 31, 0};
  if (send(0) || p::kill(ctx, gone0).err != idroid::darwin::ESRCH_ ||
      p::kill(ctx, gone31).err != idroid::darwin::ESRCH_) {
    fprintf(stderr, "valid numbers regressed\n");
    return 1;
  }
  puts("ok reserved and published child signals");

  // A signal nobody catches, sent to the calling process or to its group, is the host's to hold
  // or to act on (a shell's `kill $$` or `kill 0`); pid 1 ignores it.
  {
    p::Proc& me = p::self();
    const auto was = std::tuple(me.used, me.pid, me.host_pid, me.pgid);
    me.used = true;
    me.host_pid = 4321;
    me.pgid = 40;
    auto sent = [&](int32_t to, int sig) {
      calls = 0;
      uint64_t args[] = {static_cast<uint64_t>(static_cast<int64_t>(to)), static_cast<uint64_t>(sig), 1};
      const int err = p::kill(ctx, args).err;
      return err ? -err : calls;
    };
    bool good = true;
    for (int32_t pid : {40, 1}) {
      me.pid = pid;
      for (int32_t to : {pid, 0}) {
        if (to == 0 && pid == 1) continue;  // a group signal never reaches pid 1
        const int want = pid != 1;
        good &= sent(to, 15) == want && (!want || (target == 4321 && signo == SIGTERM));
        good &= sent(to, 30) == want && (!want || (target == 4321 && signo == SIGUSR1));
        good &= sent(to, 11) == 0;  // not one for the host
        good &= sent(to, 0) == 0;
      }
    }
    // A finished aio request's signal, by the same rule.
    for (int32_t pid : {40, 1}) {
      me.pid = pid;
      for (int sig : {15, 30, 11}) {
        calls = 0;
        p::signal_self(sig);
        good &= calls == (pid != 1 && sig != 11);
      }
    }
    // The rest of the group first: the caller is gone once it has its own.
    me.pid = 40;
    p::Proc& member = table.procs[9];
    member.used = true;
    member.pid = 41;
    member.host_pid = 4322;
    member.pgid = 40;
    good &= sent(0, 15) == 2 && target == 4321;
    member.used = false;
    std::tie(me.used, me.pid, me.host_pid, me.pgid) = was;
    calls = 0;
    if (!good) {
      fprintf(stderr, "an uncaught signal to the own process\n");
      return 1;
    }
    puts("ok an uncaught signal to the own process reaches the host");
  }

  // proc_info(PROC_INFO_CALL_DIRTYCONTROL): who may say what of whom. The state itself is
  // locktest's.
  {
    using D = p::DirtyState;
    namespace d = idroid::darwin;
    const uint32_t kDaemon = D::kTracked | D::kIdleExit | D::kDefer;
    bool ok = true;
    auto expect = [&](const char* what, idroid::trap::Sys got, int err, uint64_t value = 0) {
      if (got.err == err && got.v0 == value) return;
      fprintf(stderr, "dirty_control %s: error %d value %llu, expected %d and %llu\n", what, got.err,
              static_cast<unsigned long long>(got.v0), err, static_cast<unsigned long long>(value));
      ok = false;
    };
    const auto cred_before = p::self().cred;
    const auto child_before = child.cred;
    p::self().cred = {};
    p::self().cred.euid = p::self().cred.ruid = p::self().cred.svuid = 501;
    child.cred = {};  // root's: this process may not signal it
    child.ppid = 1;
    auto& other = table.procs[3];
    other.used = true;
    other.pid = 3;
    other.ppid = 2;
    other.cred = p::self().cred;
    expect("no such process", p::dirty_control(99999, D::kGet, 0), d::ESRCH_);
    expect("track a child", p::dirty_control(2, D::kTrack, kDaemon), 0);
    expect("track another's child", p::dirty_control(3, D::kTrack, kDaemon), d::EPERM_);
    expect("set root's", p::dirty_control(2, D::kSet, 1), d::EPERM_);
    expect("clear root's", p::dirty_control(2, D::kClear, D::kDefer), d::EPERM_);
    expect("get root's", p::dirty_control(2, D::kGet, 0), 0, D::kTracked | D::kIdleExit);
    expect("set an untracked one", p::dirty_control(3, D::kSet, 1), d::EINVAL_);
    expect("track itself", p::dirty_control(1, D::kTrack, D::kTracked), 0);
    expect("set itself", p::dirty_control(1, D::kSet, 1), 0);
    expect("get itself", p::dirty_control(1, D::kGet, 0), 0, D::kTracked | D::kIsDirty);
    child.cred = p::self().cred;
    expect("set its own user's", p::dirty_control(2, D::kSet, 1), 0);
    expect("get, set by another", p::dirty_control(2, D::kGet, 0), 0, D::kTracked | D::kIdleExit);
    expect("unknown flavor", p::dirty_control(2, 9, 0), 0);
    ok &= child.dirty.by_other && !child.dirty.by_self && p::self().dirty.by_self;
    child.exited = true;
    expect("get after its exit", p::dirty_control(2, D::kGet, 0), 0, D::kTracked | D::kIdleExit);
    expect("set after its exit", p::dirty_control(2, D::kSet, 0), d::ESRCH_);
    child.exited = false;
    p::self().cred.euid = 0;
    expect("root tracks any", p::dirty_control(3, D::kTrack, kDaemon), 0);
    child.cred = child_before;
    p::self().cred = cred_before;
    other.used = false;
    if (!ok || table.lock.s_.load()) {
      fprintf(stderr, "dirty_control wrong or lock held\n");
      return 1;
    }
    puts("ok dirty tracking permissions and errors");
  }

  // Jetsam picks its victims in one look at the table and kills them after it. A daemon that
  // takes a request in between is left alone.
  {
    using D = p::DirtyState;
    constexpr int64_t kNow = 100000000000LL;  // long after the daemon below went clean
    const p::ShedLevels levels = p::shed_levels(7594836);  // 8 GB: severe 9%, critical 4%
    const auto dirty_before = child.dirty;
    const pid_t host = child.host_pid;
    snprintf(child.path, sizeof child.path, "/usr/libexec/adid");
    child.dirty = {};
    child.memstat = {};
    child.dirty.track(D::kTracked | D::kIdleExit, 0);
    calls = 0;
    bool ok = p::shed_tier(child.path, 5, levels, child.dirty.busy(kNow)) == 1;  // picked as idle
    child.dirty.set(true, true, kNow);
    ok &= !p::shed_picked(2, host, 1, 5, levels, kNow) && !p::shed_picked(2, host, 1, 3, levels, kNow) &&
          !p::shed_picked(2, host, 2, 3, levels, kNow);
    ok &= calls == 0 && child.killed_by == 0;
    ok &= p::shed_picked(2, host, 3, 3, levels, kNow) && calls == 1 && target == host && signo == SIGKILL;
    child.dirty.set(true, false, 0);
    child.killed_by = 0;
    ok &= !p::shed_picked(2, host + 1, 1, 5, levels, kNow) && !p::shed_picked(99999, host, 1, 5, levels, kNow);
    child.exited = true;
    ok &= !p::shed_picked(2, host, 1, 5, levels, kNow) && calls == 1;
    child.exited = false;
    ok &= p::shed_picked(2, host, 1, 5, levels, kNow) && calls == 2 && child.killed_by == p::kKilledByJetsam;
    // Above-severe early swap daemon shedding must spare untracked and still-launching daemons
    // while shedding established clean-idle non-core daemons.
    child.killed_by = 0;
    child.dirty = {};  // untracked (freshly spawned / exec'd)
    ok &= !p::shed_picked(2, host, 1, 19, levels, kNow, true) && calls == 2;
    child.dirty.track(D::kTracked | D::kIdleExit | D::kLaunching, 1000);
    ok &= !p::shed_picked(2, host, 1, 19, levels, kNow, true) && calls == 2;
    child.dirty.clear(D::kLaunching);
    child.dirty.clean_at_ns = kNow - 1000;  // clean, but inside aging window
    ok &= !p::shed_picked(2, host, 1, 19, levels, kNow, true) && calls == 2;
    child.dirty.clean_at_ns = 1000;  // past aging window
    ok &= p::shed_picked(2, host, 1, 19, levels, kNow, true) && calls == 3 &&
          child.killed_by == p::kKilledByJetsam;
    // Proactive kIdleExit reaping requires kIdleExit, !kLaunching, !dirty, min_idle_ns, and no
    // RunningBoard assertion / elevated inactive / MED+HIGH relaunch behavior.
    using M = p::MemoryStatus;
    child.killed_by = 0;
    child.memstat = {};
    child.dirty = {};
    child.dirty.track(D::kTracked, 1000);  // no kIdleExit
    ok &= !p::reap_picked_idle_exit(2, host, kNow, 60000000000LL) && calls == 3;
    child.dirty = {};
    child.dirty.track(D::kTracked | D::kIdleExit, 1000);
    child.dirty.set(true, true, 1000);  // dirty
    ok &= !p::reap_picked_idle_exit(2, host, kNow, 60000000000LL) && calls == 3;
    child.dirty.set(true, false, 1000);  // clean since 1000 ns (long past 60 s)
    // memorystatus_control: assertion on unmanaged proc -> EPERM; manage -> set assertion -> spared.
    struct Mpp {
      int32_t priority;
      uint32_t pad;
      uint64_t user_data;
    };
    struct Grp {
      int32_t version;
      int32_t pid;
      int32_t priority;
      int32_t use_probability;
      uint64_t user_data;
      int32_t limit;
      uint32_t state;
      char proc_name[17];
      char pad1[3];
    };
    auto chk = [&](const char* what, bool cond) {
      if (!cond) fprintf(stderr, "jetsam/memstat check failed: %s (calls=%d)\n", what, calls);
      ok &= cond;
    };
    Mpp mpp = {100, 0, 0x1234};
    chk("managed initially 0", p::memorystatus_control(M::kCmdGetProcessIsManaged, 2, 0, 0, 0).v0 == 0);
    chk("assertion on unmanaged -> EPERM",
        p::memorystatus_control(M::kCmdSetPriorityProperties, 2, M::kFlagSetPriorityAssertion,
                                reinterpret_cast<uint64_t>(&mpp), sizeof mpp)
                .err == idroid::darwin::EPERM_);
    chk("set managed 1", p::memorystatus_control(M::kCmdSetProcessIsManaged, 2, 1, 0, 0).err == 0);
    chk("managed now 1", p::memorystatus_control(M::kCmdGetProcessIsManaged, 2, 0, 0, 0).v0 == 1);
    chk("set priority on pid 1 -> EPERM",
        p::memorystatus_control(M::kCmdSetPriorityProperties, 1, 0,
                                reinterpret_cast<uint64_t>(&mpp), sizeof mpp)
                .err == idroid::darwin::EPERM_);
    chk("set assertion 100",
        p::memorystatus_control(M::kCmdSetPriorityProperties, 2, M::kFlagSetPriorityAssertion,
                                reinterpret_cast<uint64_t>(&mpp), sizeof mpp)
                .err == 0);
    chk("assertion spares idle-exit", !p::reap_picked_idle_exit(2, host, kNow, 60000000000LL) && calls == 3);
    chk("assertion spares early swap shed", !p::shed_picked(2, host, 1, 19, levels, kNow, true) && calls == 3);
    // Relinquishing assertion (priority 0) restarts idle aging from release time.
    mpp.priority = 0;
    chk("clear assertion",
        p::memorystatus_control(M::kCmdSetPriorityProperties, 2, M::kFlagSetPriorityAssertion,
                                reinterpret_cast<uint64_t>(&mpp), sizeof mpp)
                .err == 0);
    const int64_t released_at = child.memstat.idle_since_ns;
    chk("release stamped idle_since_ns", released_at > 0 && child.memstat.in_idle_band());
    chk("release restarts idle window",
        !p::reap_picked_idle_exit(2, host, released_at + 10000000000LL, 60000000000LL) &&
            calls == 3);
    // Deferred elevated-inactive (flags=0) leaves an already-idle daemon in IDLE until next transition.
    chk("deferred elevated inactive enable",
        p::memorystatus_control(M::kCmdElevatedInactiveEnable, 2, 0, 0, 0).err == 0);
    chk("deferred enable stays in idle band", child.memstat.in_idle_band());
    chk("deferred elevated inactive disable",
        p::memorystatus_control(M::kCmdElevatedInactiveDisable, 2, 0, 0, 0).err == 0);
    // Immediate elevated-inactive (flags=1) immediately moves to band 40 and spares reaping.
    chk("immediate elevated inactive enable",
        p::memorystatus_control(M::kCmdElevatedInactiveEnable, 2, 1, 0, 0).err == 0);
    chk("elevated inactive spares idle-exit",
        !child.memstat.in_idle_band() &&
            !p::reap_picked_idle_exit(2, host, released_at + 70000000000LL, 60000000000LL) &&
            calls == 3);
    // Deferred disable (flags=0) keeps band 40 until next transition; immediate (flags=1) drops to IDLE.
    chk("deferred elevated inactive disable from band 40",
        p::memorystatus_control(M::kCmdElevatedInactiveDisable, 2, 0, 0, 0).err == 0 &&
            !child.memstat.in_idle_band());
    chk("re-enable elevated inactive for immediate disable",
        p::memorystatus_control(M::kCmdElevatedInactiveEnable, 2, 1, 0, 0).err == 0);
    chk("immediate elevated inactive disable",
        p::memorystatus_control(M::kCmdElevatedInactiveDisable, 2, 1, 0, 0).err == 0 &&
            child.memstat.in_idle_band());
    // Non-root without entitlement gets EPERM; with com.apple.private.memorystatus succeeds.
    p::self().cred.euid = 501;
    chk("non-root without entitlement -> EPERM",
        p::memorystatus_control(M::kCmdSetProcessIsManaged, 2, 0, 0, 0).err ==
            idroid::darwin::EPERM_);
    // The memory limits: JavaScriptCore asks for its own and takes what is in the buffer if told 0.
    int32_t limits[7];
    auto get_limits = [&](int32_t pid, size_t size) {
      std::fill(std::begin(limits), std::end(limits), -7);
      return p::memorystatus_control(M::kCmdGetMemlimitProperties, pid, 0,
                                     reinterpret_cast<uint64_t>(limits), size).err;
    };
    auto set_limits = [&](int32_t active, int32_t active_attr, int32_t inactive, int32_t inactive_attr) {
      int32_t in[4] = {active, active_attr, inactive, inactive_attr};
      return p::memorystatus_control(M::kCmdSetMemlimitProperties, 2, 0,
                                     reinterpret_cast<uint64_t>(in), sizeof in).err;
    };
    auto limits_are = [&](int32_t active, int32_t active_attr, int32_t inactive, int32_t inactive_attr) {
      return get_limits(2, 16) == 0 && limits[0] == active && limits[1] == active_attr &&
             limits[2] == inactive && limits[3] == inactive_attr && limits[4] == -7;
    };
    chk("memory limits without entitlement -> EPERM",
        get_limits(2, 16) == idroid::darwin::EPERM_ && limits[0] == -7);
    g_grant_memstat_entitlement = true;
    chk("memory limits", limits_are(3072, 1, 3072, 1));
    chk("memory limits, second form", get_limits(2, 24) == 0 && limits[0] == 3072 && limits[2] == 3072 &&
                                          limits[4] == 0 && limits[5] == 0 && limits[6] == -7);
    chk("memory limits, bad requests -> EINVAL",
        get_limits(2, 12) == idroid::darwin::EINVAL_ && get_limits(0, 16) == idroid::darwin::EINVAL_ &&
            limits[0] == -7);
    chk("memory limits of nobody -> ESRCH", get_limits(77, 16) == idroid::darwin::ESRCH_);
    chk("memory limits, bad buffer -> EFAULT",
        p::memorystatus_control(M::kCmdGetMemlimitProperties, 2, 0, 8, 16).err == idroid::darwin::EFAULT_);
    chk("memory limits that were set", set_limits(500, 0, 200, 1) == 0 && limits_are(500, 0, 200, 1));
    chk("the system-wide limit stays fatal", set_limits(3072, 0, -1, 0) == 0 && limits_are(3072, 1, 3072, 1));
    chk("non-root with entitlement -> ok",
        p::memorystatus_control(M::kCmdGetProcessIsManaged, 2, 0, 0, 0).v0 == 1);
    g_grant_memstat_entitlement = false;
    p::self().cred.euid = 0;
    // Non-assertion SET_PRIORITY_PROPERTIES promotes effective priority and prevents reaping.
    mpp.priority = 80;
    chk("non-assertion promote to 80",
        p::memorystatus_control(M::kCmdSetPriorityProperties, 2, 0,
                                reinterpret_cast<uint64_t>(&mpp), sizeof mpp)
                .err == 0 &&
            child.memstat.current_effective_priority() == 80 &&
            !p::reap_picked_idle_exit(2, host, released_at + 70000000000LL, 60000000000LL) &&
            calls == 3);
    // Group priority update with combined flag bitmask promotes to 90 and prevents reaping until
    // a subsequent dirty->clean transition returns the process to IDLE.
    Grp grp = {1, 2, 90, 0, 0x99, 0, 0, "adid", {}};
    chk("grp set priority with combined flags",
        p::memorystatus_control(M::kCmdGrpSetProperties, 0, M::kFlagGrpSetPriority | 0x10u,
                                reinterpret_cast<uint64_t>(&grp), sizeof grp)
                .err == 0 &&
            child.memstat.effective_requested_priority() == 90 &&
            child.memstat.current_effective_priority() == 90 &&
            !p::reap_picked_idle_exit(2, host, released_at + 70000000000LL, 60000000000LL) &&
            calls == 3);
    // Dirty->clean transition via dirty_control returns it to IDLE and starts fresh aging.
    chk("dirty->clean returns to IDLE",
        p::dirty_control(2, D::kSet, 1).err == 0 && p::dirty_control(2, D::kSet, 0).err == 0 &&
            child.memstat.in_idle_band());
    const int64_t back_idle_at = std::max(child.dirty.clean_at_ns, child.memstat.idle_since_ns);
    chk("too soon after returning to IDLE",
        !p::reap_picked_idle_exit(2, host, back_idle_at + 10000000000LL, 60000000000LL) &&
            calls == 3);
    chk("reaped after full idle window",
        p::reap_picked_idle_exit(2, host, back_idle_at + 70000000000LL, 60000000000LL) &&
            calls == 4 && child.killed_by == p::kKilledByJetsam);
    // Managed suspended .appex (untracked by DirtyState) is reaped only when suspended + IDLE,
    // and spared when resumed, asserted, or when allow_early_appex is false (macOS).
    child.killed_by = 0;
    child.dirty = {};
    child.memstat = {};
    snprintf(child.path, sizeof child.path,
             "/System/Library/ExtensionKit/Extensions/CollectionsPoster.appex/CollectionsPoster");
    chk("managed appex setup",
        p::memorystatus_control(M::kCmdSetProcessIsManaged, 2, 1, 0, 0).err == 0);
    mpp.priority = 0;
    chk("managed appex demote to IDLE",
        p::memorystatus_control(M::kCmdSetPriorityProperties, 2, M::kFlagSetPriorityAssertion,
                                reinterpret_cast<uint64_t>(&mpp), sizeof mpp)
                .err == 0);
    const int64_t appex_idle = child.memstat.idle_since_ns;
    // Not suspended yet -> spared.
    chk("unsuspended managed appex spared",
        !p::reap_picked_idle_exit(2, host, appex_idle + 130000000000LL, 120000000000LL) &&
            calls == 4);
    // Suspended -> spared on macOS (allow_early_appex=false), reaped on iOS after idle window.
    child.hold.held = 1;
    child.held_since_ns = appex_idle;
    chk("managed appex spared when allow_early_appex=false",
        !p::reap_picked_idle_exit(2, host, appex_idle + 130000000000LL, 120000000000LL,
                                  /*allow_early_appex=*/false) &&
            calls == 4);
    chk("managed appex reaped on iOS after idle window",
        p::reap_picked_idle_exit(2, host, appex_idle + 130000000000LL, 120000000000LL,
                                 /*allow_early_appex=*/true) &&
            calls == 5 && child.killed_by == p::kKilledByJetsam);
    child.hold.held = 0;
    child.held_since_ns = 0;
    child.memstat = {};
    child.dirty = dirty_before;
    child.killed_by = 0;
    child.path[0] = 0;
    calls = 0;
    if (!ok || table.lock.s_.load()) {
      fprintf(stderr, "jetsam killed a daemon at work, missed an idle one or left the lock held\n");
      return 1;
    }
    puts("ok jetsam leaves a daemon that went to work after it was picked");
  }

  // With much swap in use, an idle daemon is shed once. One that launchd starts again at once is
  // left alone after that, until memory itself is low.
  {
    using D = p::DirtyState;
    constexpr int64_t kSec = 1000000000LL;
    const auto dirty_before = child.dirty;
    const auto memstat_before = child.memstat;
    const int64_t start = 1000000 * kSec;
    auto host_memory = [&](long avail_pct, long swap_free_kb = 4677402) {  // 8 GB, 50% of it in swap
      snprintf(fake_meminfo, sizeof fake_meminfo,
               "MemTotal: 7422412 kB\nMemAvailable: %ld kB\nSwapTotal: 8388608 kB\nSwapFree: %ld kB\n",
               7422412 * avail_pct / 100 + 1, swap_free_kb);
    };
    // The daemon starts at `at`, works for `busy` s and is idle from then on.
    auto started = [&](int64_t at, int busy = 0) {
      child.killed_by = 0;
      child.dirty = {};
      child.dirty.track(D::kTracked | D::kIdleExit, at);
      if (busy) {
        child.dirty.set(true, true, at);
        child.dirty.set(true, false, at + busy * kSec);
      }
    };
    // Seconds [from, to): the daemon comes back `back` s after each kill. Returns the kills.
    auto run = [&](int from, int to, int back, int busy = 0) {
      calls = 0;
      for (int s = from; s < to; ++s) {
        fake_now = start + s * kSec;
        const int before = calls;
        p::shed_under_pressure();
        if (calls != before) started(fake_now + back * kSec, busy);
      }
      return calls;
    };
    child.memstat = {};
    snprintf(child.path, sizeof child.path, "/usr/libexec/remindd");
    started(start);
    host_memory(18);
    const int grace = run(0, 60, 5);
    // Between the end of boot grace (60s) and normal idle-exit (90s)
    // only a clean opted-in daemon gets the shorter idle window.
    auto tight_swap = [&](long available) {
      snprintf(fake_meminfo, sizeof fake_meminfo,
               "MemTotal: 7504588 kB\nMemAvailable: %ld kB\nSwapTotal: 3752288 kB\nSwapFree: 800000 kB\n", available);
    };
    for (int i = 100; i < 260; ++i) {
      table.procs[i].used = true;
      table.procs[i].pid = table.procs[i].host_pid = 100000 + i;
    }
    tight_swap(1350900);  // 18% keeps the independent on-demand extension policy inactive.
    snprintf(child.path, sizeof child.path, "/usr/libexec/healthd");
    started(start);
    const int daemon = run(60, 75, 5);
    using M = p::MemoryStatus;
    child.killed_by = 0;
    child.dirty = {};
    child.memstat.state = M::kManaged | M::kEffectiveInit;
    child.memstat.effective_priority = M::kPrioIdle;
    child.memstat.idle_since_ns = child.held_since_ns = start;
    child.hold.held = 1;
    snprintf(child.path, sizeof child.path,
             "/System/Library/ExtensionKit/Extensions/CollectionsPoster.appex/CollectionsPoster");
    const int extension = run(75, 90, 5);
    child.hold.held = 0;
    child.held_since_ns = 0;
    child.memstat = {};
    for (int i = 100; i < 260; ++i) {
      table.procs[i].used = false;
      table.procs[i].pid = table.procs[i].host_pid = 0;
    }
    if (daemon != 1 || extension) {
      fprintf(stderr, "tight swap at 60-90s: daemon=%d managed extension=%d\n", daemon, extension);
      return 1;
    }
    puts("ok tight swap accelerates only the opted-in daemon at 60-90s");
    snprintf(child.path, sizeof child.path, "/usr/libexec/remindd");
    started(start);
    host_memory(18);
    const int high_swap = run(90, 1260, 5);
    host_memory(10);  // low, not yet severe (under 9% with this much memory)
    const int low = run(1260, 1261, 5);
    g_mac = true;
    const int low_mac = run(1290, 1291, 5);
    g_mac = false;
    host_memory(5);
    const int severe = run(1320, 1321, 5);
    // One that is asked for again only much later is not held to be in use.
    host_memory(18);
    snprintf(child.path, sizeof child.path, "/usr/libexec/dmd");
    started(start + 1330 * kSec);
    const int later = run(1350, 1750, 310);
    // One that comes straight back is in use even if its first work takes more than five minutes.
    snprintf(child.path, sizeof child.path, "/usr/libexec/searchpartyd");
    started(start + 1750 * kSec);
    const int busy = run(1770, 2770, 5, 305);
    // Idle-exit and the shedding for swap use share what they know. With more than 80 processes
    // idle-exit runs too: what it ended and what came straight back is not shed for swap use,
    for (int i = 100; i < 190; ++i) {
      table.procs[i].used = true;
      table.procs[i].pid = table.procs[i].host_pid = 100000 + i;
    }
    host_memory(40, 8388608);
    snprintf(child.path, sizeof child.path, "/usr/libexec/routined");
    started(start + 2770 * kSec);
    const int idle_exit = run(2771, 2900, 5);
    host_memory(18);
    const int then_swap = run(2900, 3300, 5);
    // and the other way round.
    snprintf(child.path, sizeof child.path, "/usr/libexec/duetexpertd");
    started(start + 3300 * kSec);
    const int swap = run(3301, 3315, 5);
    host_memory(40, 8388608);
    const int then_idle_exit = run(3315, 3900, 5);
    // A small swap device can be nearly full well before swap use reaches 45% of RAM.
    // Run the real reaper against synthetic counters, with kill wrapped above.
    for (int i = 190; i < 260; ++i) {
      table.procs[i].used = true;
      table.procs[i].pid = table.procs[i].host_pid = 100000 + i;
    }
    tight_swap(1250700);
    snprintf(child.path, sizeof child.path, "/usr/libexec/tipsd");
    started(start + 3900 * kSec);
    const int too_recent = run(3900, 3930, 5);
    const int small_swap = run(3930, 4010, 5);
    const int restarted = run(4010, 4140, 5);
    snprintf(child.path, sizeof child.path, "/usr/libexec/itunesstored");
    started(start + 4140 * kSec);
    child.dirty.flags &= ~D::kIdleExit;
    const int no_idle_exit = run(4140, 4210, 5);
    if (too_recent || small_swap != 1 || restarted || no_idle_exit) {
      fprintf(stderr, "small swap: recent=%d idle=%d restarted=%d not opted in=%d\n",
              too_recent, small_swap, restarted, no_idle_exit);
      return 1;
    }
    puts("ok tight swap permits earlier idle-exit once, only for opted-in daemons");
    for (int i = 100; i < 260; ++i) {
      table.procs[i].used = false;
      table.procs[i].pid = table.procs[i].host_pid = 0;
    }
    fake_now = 0;
    child.dirty = dirty_before;
    child.memstat = memstat_before;
    child.killed_by = 0;
    child.path[0] = 0;
    calls = 0;
    if (grace || high_swap != 1 || low != 1 || low_mac != 1 || severe != 1 || later != 2 || table.lock.s_.load()) {
      fprintf(stderr, "high swap: %d kills in the boot grace, %d of a daemon in use, %d with low memory, %d on a Mac, %d at severe, %d of a rare one\n",
              grace, high_swap, low, low_mac, severe, later);
      return 1;
    }
    puts("ok jetsam sheds a daemon that comes straight back only once for high swap use");
    if (busy != 1 || idle_exit != 1 || then_swap || swap != 1 || then_idle_exit) {
      fprintf(stderr, "in use: %d kills of one that is busy at first, %d by idle-exit and %d for swap use after it, %d for swap use and %d by idle-exit after it\n",
              busy, idle_exit, then_swap, swap, then_idle_exit);
      return 1;
    }
    puts("ok jetsam knows such a daemon by its start, and idle-exit and swap use spare the same ones");

    // An active early-shed .appex (tier 0, RunningBoard-managed without DirtyState::kTracked)
    // that respawns immediately after being shed is pinned by started_ns while pct >= low_pct,
    // and can still be shed once host memory drops below low_pct.
    snprintf(child.path, sizeof child.path,
             "/System/Library/PrivateFrameworks/PosterBoard.framework/PlugIns/"
             "MercuryPosterExtension.appex/MercuryPosterExtension");
    auto start_appex = [&](int64_t at) {
      child.killed_by = 0;
      child.dirty = {};
      child.memstat = {};
      child.started_ns = at;
    };
    auto run_appex = [&](int from, int to, int back) {
      calls = 0;
      for (int s = from; s < to; ++s) {
        fake_now = start + s * kSec;
        const int before = calls;
        p::shed_under_pressure();
        if (calls != before) start_appex(fake_now + back * kSec);
      }
      return calls;
    };
    // 6 GB host (5.33 GiB usable = 5585744 kB) at 15% avail (< ondemand_pct 16%, >= low_pct 12%)
    // with 35% swap used triggers tier-0 shedding via both ondemand_pct and swap_pressure_policy.
    snprintf(fake_meminfo, sizeof fake_meminfo,
             "MemTotal: 5585744 kB\nMemAvailable: %ld kB\nSwapTotal: 4194304 kB\nSwapFree: %ld kB\n",
             5585744L * 15 / 100 + 1, 4194304L - 5585744L * 35 / 100);
    start_appex(start + 3900 * kSec);
    const int appex_ondemand = run_appex(3901, 4500, 3);
    // Drop below low_pct (10% < 12%): even a pinned appex must be sheddable under real low memory.
    snprintf(fake_meminfo, sizeof fake_meminfo,
             "MemTotal: 5585744 kB\nMemAvailable: %ld kB\nSwapTotal: 4194304 kB\nSwapFree: %ld kB\n",
             5585744L * 10 / 100 + 1, 4194304L - 5585744L * 35 / 100);
    const int appex_low = run_appex(4500, 4501, 3);
    fake_now = 0;
    child.dirty = dirty_before;
    child.memstat = memstat_before;
    child.killed_by = 0;
    child.started_ns = 0;
    child.path[0] = 0;
    calls = 0;
    if (appex_ondemand != 1 || appex_low != 1 || table.lock.s_.load()) {
      fprintf(stderr, "appex respawn pin: ondemand=%d low=%d\n", appex_ondemand, appex_low);
      return 1;
    }
    puts("ok jetsam pins fast-respawning tier-0 appexes above low_pct");
  }

  // pid_suspend holds a running process once (XNU refuses a second), and pid_resume ends the
  // hold; a child held by POSIX_SPAWN_START_SUSPENDED is still let go by pid_resume.
  {
    using idroid::darwin::EPERM_;
    using idroid::darwin::ESRCH_;
    const uint32_t seq0 = child.hold.seq.load();
    const int first = p::pid_suspend_resume(child.pid, true).err;
    const int held = child.hold.held;
    const int second = p::pid_suspend_resume(child.pid, true).err;
    const int resumed = p::pid_suspend_resume(child.pid, false).err;
    const bool let_go = !child.hold.held && child.hold.seq.load() != seq0;
    child.suspend_count = 1;
    const uint32_t start0 = child.suspend_seq.load();
    const int started = p::pid_suspend_resume(child.pid, false).err;
    if (first || held != 1 || second != EPERM_ || resumed || !let_go || started ||
        child.suspend_count || child.suspend_seq.load() == start0 ||
        p::pid_suspend_resume(0, true).err != EPERM_ ||
        p::pid_suspend_resume(99999, true).err != ESRCH_ || table.lock.s_.load()) {
      fprintf(stderr, "pid_suspend: first=%d held=%d second=%d resumed=%d let_go=%d started=%d\n", first,
              held, second, resumed, let_go, started);
      return 1;
    }
  }
  puts("ok pid_suspend holds once and pid_resume lets go");

  // A kevent watcher reads its EVFILT_PROC targets in one batch (one lock hold per process
  // event, not one a knote): the batch must agree with event_state for each pid, including
  // an exited child and a pid that is gone (its status then from the knote's exit watch),
  // and leave the lock free.
  child.execs = 3;
  child.forks = 5;
  auto& dead = table.procs[2];
  dead.used = true;
  dead.pid = 7;
  dead.exited = true;
  dead.status = 0x0100;
  dead.forks = 1;
  p::ExitWatch gone_watch{nullptr, 1, 99, 0x0900};
  const int32_t pids[] = {2, 99, 7, 1, 2};
  p::EventState st[5];
  for (int i = 0; i < 5; ++i) st[i] = {pids[i], &gone_watch, 0xdead, 0xdead, -1, true, true};
  p::event_states(st, 5);
  for (int i = 0; i < 5; ++i) {
    uint32_t execs = 0, forks = 0;
    bool exited = false;
    int32_t status = -1;
    p::ExitWatch* w = &gone_watch;
    bool found = p::event_state(pids[i], &execs, &forks, &exited, &status, &w);
    if (st[i].found != found || st[i].status != status || st[i].watch != w ||
        (found && (st[i].execs != execs || st[i].forks != forks || st[i].exited != exited))) {
      fprintf(stderr, "event_states[%d] pid %d disagrees with event_state\n", i, pids[i]);
      return 1;
    }
  }
  if (st[1].found || st[1].status != 0x0900 || !st[2].exited || st[2].status != 0x0100 ||
      st[0].execs != 3 || st[4].forks != 5 || table.lock.s_.load()) {
    fprintf(stderr, "event_states batch wrong or lock held\n");
    return 1;
  }
  p::event_states(nullptr, 0);  // no EVFILT_PROC knotes: nothing read

  // EVFILT_SIGNAL: every count of a process in one read, matching signal_posts.
  dead.sig_posted[9] = 4;
  dead.sig_posted[31] = 2;
  uint32_t posts[32];
  for (auto& n : posts) n = 0xdead;
  p::signal_posts_all(7, posts);
  for (int s = 0; s < 32; ++s)
    if (posts[s] != (s ? p::signal_posts(7, s) : 0u)) {
      fprintf(stderr, "signal_posts_all[%d] = %u\n", s, posts[s]);
      return 1;
    }
  p::signal_posts_all(99, posts);
  for (uint32_t n : posts)
    if (n || table.lock.s_.load()) {
      fprintf(stderr, "signal_posts_all of a gone pid not zero\n");
      return 1;
    }
  puts("ok batched process event reads");

  // Targeted watcher wakeups: pid 1 sleeps on the table's word, any other process on its own.
  if (p::events_word() != &table.events) {
    fprintf(stderr, "pid 1 does not watch the table's word\n");
    return 1;
  }
  p::g_self = 1;
  const bool own_word = p::events_word() == &child.wake_seq;
  p::g_self = 0;
  // An EVFILT_PROC registration reads the target and subscribes this process (slot 0) in one
  // hold; a missing pid subscribes nothing.
  uint32_t execs = 0, forks = 0;
  bool exited = false;
  int32_t status = 0;
  p::ExitWatch dead_watch{nullptr, 1, 7, 0};
  p::ExitWatch* dw = &dead_watch;
  const bool watched = p::watch_proc(7, &execs, &forks, &exited, &status, &dw) && exited &&
                       status == 0x0100 && forks == 1;
  const bool missing = p::watch_proc(99, &execs, &forks, &exited, &status, &dw);
  if (!own_word || !watched || missing ||
      dead.watchers[0] != 1 || child.watchers[0] || table.lock.s_.load()) {
    fprintf(stderr, "watch_proc: own=%d watched=%d missing=%d bits=%llx\n", own_word, watched, missing,
            static_cast<unsigned long long>(dead.watchers[0]));
    return 1;
  }
  // A signal posted to a watched process wakes it alone (and pid 1, as every event).
  child.sig_watched = true;
  const uint32_t ev0 = table.events.load(), self0 = table.procs[0].wake_seq.load(),
                 child0 = child.wake_seq.load(), dead0 = dead.wake_seq.load();
  p::post_signal(2, 15);
  if (child.wake_seq.load() != child0 + 1 || table.events.load() != ev0 + 1 ||
      table.procs[0].wake_seq.load() != self0 || dead.wake_seq.load() != dead0) {
    fprintf(stderr, "post_signal woke the wrong watchers\n");
    return 1;
  }
  // A process event wakes the subscribers of the process it happens to, once each.
  {
    p::Wakes w;
    {
      idroid::shm::Hold h(table.lock);
      w.add_watchers(dead);
      w.add_watchers(dead);
      w.bump();
    }
    w.send();
  }
  if (table.procs[0].wake_seq.load() != self0 + 1 || child.wake_seq.load() != child0 + 1 ||
      dead.wake_seq.load() != dead0 || table.events.load() != ev0 + 2) {
    fprintf(stderr, "subscribers not woken once\n");
    return 1;
  }
  // Unsubscribing, and a slot taken by a new process, drop what its old occupant followed.
  p::unwatch_proc(7);
  const bool unwatched = dead.watchers[0] == 0;
  p::watch_proc(7, &execs, &forks, &exited, &status, &dw);
  child.watchers[0] = 1;
  p::reset_watch_slot(0);
  if (!unwatched || dead.watchers[0] || child.watchers[0] || table.lock.s_.load()) {
    fprintf(stderr, "subscriptions outlive unwatch or slot reuse\n");
    return 1;
  }
  puts("ok targeted process watcher wakeups");

  // SIGKILL through a process group: the victim never reports its exit, so its parent's
  // observer is woken now and treats it as exiting until it is found gone.
  child.pgid = 2;
  child.ppid = 1;
  child.parent_slot = 0;
  const uint32_t observer0 = table.procs[0].child_events.load();
  calls = 0;
  idroid::trap::Ctx kctx{};
  uint64_t group_kill[] = {static_cast<uint64_t>(static_cast<int64_t>(-2)), 9, 0};
  if (p::kill(kctx, group_kill).err || calls != 1 || target != child.host_pid || signo != SIGKILL ||
      !child.killed || table.procs[0].child_events.load() == observer0 || table.lock.s_.load()) {
    fprintf(stderr, "group SIGKILL: calls=%d killed=%d\n", calls, child.killed);
    return 1;
  }
  puts("ok group kill wakes the parent's observer");

  // Signal permission: a uid-501 process (pid 50) and a root-owned one (pid 60).
  static p::Table perm{};
  p::g = &perm;
  auto& sender = perm.procs[0];
  sender.used = true;
  sender.pid = sender.pgid = sender.sid = 50;
  sender.host_pid = 1000050;
  sender.cred = {501, 501, 501, 501, 501, 501};
  auto& other = perm.procs[1];
  other.used = true;
  other.pid = other.pgid = other.sid = 60;
  other.host_pid = 1000060;
  other.suspend_count = 1;
  other.sig_watched = true;
  int bad = 0;
  auto expect = [&](const char* what, int pid, int sig, int posix, int err, int host_calls) {
    calls = 0;
    idroid::trap::Ctx c{};
    uint64_t args[] = {static_cast<uint64_t>(static_cast<int64_t>(pid)), static_cast<uint64_t>(sig),
                       static_cast<uint64_t>(posix)};
    const int got = p::kill(c, args).err;
    if (got != err || calls != host_calls) {
      fprintf(stderr, "permission: %s: err %d (want %d), %d host calls (want %d)\n", what, got, err,
              calls, host_calls);
      bad = 1;
    }
  };
  auto require = [&](const char* what, bool ok) {
    if (!ok) {
      fprintf(stderr, "permission: %s\n", what);
      bad = 1;
    }
  };
  const int eperm = idroid::darwin::EPERM_, esrch = idroid::darwin::ESRCH_;

  expect("probe of a root process", 60, 0, 1, eperm, 0);
  expect("SIGKILL of a root process", 60, 9, 1, eperm, 0);
  expect("SIGCONT from another session", 60, kContinue, 1, eperm, 0);
  require("a refused signal was posted or resumed the target",
          !other.sig_posted[9] && !other.sig_posted[kContinue] && other.suspend_count == 1 &&
              !other.suspend_seq.load() && !other.killed);
  expect("group of refused members, POSIX", -60, 9, 1, eperm, 0);
  expect("group of refused members", -60, 9, 0, esrch, 0);
  expect("group SIGCONT from another session", -60, kContinue, 1, eperm, 0);
  require("a refused group signal touched a member",
          !other.sig_posted[9] && other.suspend_count == 1 && !other.killed);

  other.sid = sender.sid;
  expect("SIGTERM within a session", 60, 15, 1, eperm, 0);
  expect("SIGCONT within a session", 60, kContinue, 1, 0, 1);
  require("SIGCONT did not resume", !other.suspend_count);
  other.sid = 60;

  other.cred = {0, 501, 0, 0, 0, 0};
  expect("only the target's effective uid matches", 60, 9, 1, eperm, 0);
  other.cred = {0, 0, 501, 0, 0, 0};
  expect("saved uid matches", 60, 0, 1, 0, 0);
  other.cred = {501, 0, 0, 0, 0, 0};
  expect("real uid matches", 60, 15, 1, 0, 1);
  sender.cred = {501, 502, 502, 501, 501, 501};
  expect("sender's real uid matches", 60, 15, 1, 0, 1);
  sender.cred = {502, 501, 502, 501, 501, 501};
  expect("sender's effective uid matches", 60, 15, 1, 0, 1);
  sender.cred = {501, 501, 501, 501, 501, 501};
  other.cred = {0, 0, 0, 0, 0, 0};

  other.exited = true;
  expect("unreaped exited process", 60, 0, 1, 0, 0);
  // No signal of any number reaches it, from a sender refused while it ran or from root.
  const uint32_t term_posts = other.sig_posted[15], kill_posts = other.sig_posted[9];
  const uint32_t cont_posts = other.sig_posted[kContinue];
  other.suspend_count = 1;
  expect("SIGTERM to an exited process", 60, 15, 1, 0, 0);
  expect("SIGKILL to an exited process", 60, 9, 1, 0, 0);
  expect("SIGCONT to an exited process", 60, kContinue, 1, 0, 0);
  sender.cred = {0, 0, 0, 0, 0, 0};
  expect("root SIGKILL to an exited process", 60, 9, 1, 0, 0);
  sender.cred = {501, 501, 501, 501, 501, 501};
  require("an exited process was posted to, resumed or marked",
          other.sig_posted[15] == term_posts && other.sig_posted[9] == kill_posts &&
              other.sig_posted[kContinue] == cont_posts && other.suspend_count == 1 && !other.killed);
  other.suspend_count = 0;
  other.exited = false;

  // A group with a member the sender may signal: only that one is signalled.
  auto& peer = perm.procs[2];
  peer.used = true;
  peer.pid = 61;
  peer.pgid = 60;
  peer.sid = 61;
  peer.host_pid = 1000061;
  peer.cred = sender.cred;
  other.sig_posted[9] = 0;
  expect("mixed group", -60, 9, 0, 0, 1);
  require("mixed group signalled the wrong member",
          target == peer.host_pid && peer.killed && !other.killed && !other.sig_posted[9]);
  peer.killed = false;
  expect("mixed group, POSIX", -60, 9, 1, 0, 1);
  // The sender alone is allowed: the signal is its own to take.
  sender.pgid = 60;
  peer.used = false;
  expect("own group with only itself allowed", 0, 15, 1, 0, 1);
  sender.pgid = 50;

  // Pid 1 is signalled by itself only, and a group signal leaves it out.
  auto& init = perm.procs[3];
  init.used = true;
  init.pid = init.pgid = init.sid = 1;
  init.host_pid = 1000001;
  init.cred = sender.cred;
  expect("pid 1 from its own uid", 1, 0, 1, eperm, 0);
  sender.cred = {0, 0, 0, 0, 0, 0};
  expect("pid 1 from root", 1, 0, 1, eperm, 0);
  expect("pid 1 from root, SIGKILL", 1, 9, 1, eperm, 0);
  init.sid = sender.sid;
  expect("pid 1 SIGCONT within a session", 1, kContinue, 1, eperm, 0);
  init.pgid = 60;
  expect("root's group signal with pid 1 in the group", -60, 15, 1, 0, 1);
  require("group signal reached pid 1", target == other.host_pid);
  other.used = false;
  expect("group of pid 1 alone, POSIX", -60, 9, 1, eperm, 0);
  init.pgid = 1;

  // A group exists while an exited member is unreaped; a reservation is not yet a member.
  other.used = other.exited = true;
  expect("group of zombies, POSIX", -60, 9, 1, eperm, 0);
  expect("group of zombies", -60, 9, 0, esrch, 0);
  other.used = other.exited = false;  // reaped
  expect("group whose members were reaped", -60, 9, 1, esrch, 0);
  other.used = true;
  other.host_pid = 0;
  expect("group of one reservation", -60, 9, 1, esrch, 0);
  // Ctrl-Z can stop a child that its parent has not recorded yet: fg's SIGCONT to the group
  // reaches it when the parent goes on and does so. No other signal is kept, and a child that is
  // not stopped gets none: that SIGCONT was sent before the child was forked.
  for (const char how : {'r', 's', 'p'}) {  // running, stopped, a stop pending
    int ready[2];
    if (pipe(ready)) return 1;
    const pid_t host = fork();
    if (host < 0) {
      perror("fork");
      return 1;
    }
    if (host == 0) {
      prctl(PR_SET_PDEATHSIG, SIGKILL);
      if (how == 'p') {
        sigset_t set;
        sigemptyset(&set);
        sigaddset(&set, SIGTSTP);
        sigprocmask(SIG_BLOCK, &set, nullptr);
        raise(SIGTSTP);
      }
      (void)!write(ready[1], "", 1);
      if (how == 's') raise(SIGSTOP);
      for (;;) sleep(1);  // (bionic's pause() lets SIGTSTP through)
    }
    char byte;
    int status = 0;
    bool there = read(ready[0], &byte, 1) == 1;
    if (how == 's') there &= waitpid(host, &status, WUNTRACED) == host && WIFSTOPPED(status);
    close(ready[0]);
    close(ready[1]);
    require("the child is there", there);
    other.host_pid = 0;
    expect("SIGTERM to a group of one reservation", -60, 15, 1, esrch, 0);
    calls = 0;
    p::record_host_pid(other, host);
    require("a signal kept for a reservation", calls == 0);
    other.host_pid = 0;
    expect("SIGCONT to a group of one reservation", -60, kContinue, 1, esrch, 0);
    calls = 0;
    p::record_host_pid(other, host);
    if (how == 'r') require("no SIGCONT from before the child was forked", calls == 0);
    else require("the group's SIGCONT to a stopped new child", calls == 1 && target == host && signo == SIGCONT);
    calls = 0;
    p::record_host_pid(other, host);
    require("the group's SIGCONT, once", calls == 0);
    syscall(SYS_kill, host, SIGKILL);  // (kill() is this test's own)
    waitpid(host, nullptr, 0);
  }
  // The child can record itself first. It runs, but a Ctrl-Z may be pending that it blocks: fg's
  // SIGCONT ends that one too.
  for (const bool pending : {false, true}) {
    other.host_pid = 0;
    expect("SIGCONT to a group of one reservation", -60, kContinue, 1, esrch, 0);
    const pid_t host = fork();
    if (host < 0) {
      perror("fork");
      return 1;
    }
    if (host == 0) {
      idroid::shm::reset_after_fork();
      setpgid(0, 0);  // (SIGTSTP does not stop an orphaned group)
      sigset_t set;
      sigemptyset(&set);
      sigaddset(&set, SIGTSTP);
      sigprocmask(SIG_BLOCK, &set, nullptr);
      if (pending) raise(SIGTSTP);
      calls = 0;
      to_self = true;
      p::claim_reservation_or_exit(static_cast<int>(&other - perm.procs), other.pid);
      const bool ok = calls == pending && other.host_pid == getpid() && !other.cont_owed;
      sigprocmask(SIG_UNBLOCK, &set, nullptr);  // (stops here if the signal is still pending)
      _exit(ok ? 0 : 3);
    }
    int status = -1;
    waitpid(host, &status, WUNTRACED);
    if (WIFSTOPPED(status)) {
      syscall(SYS_kill, host, SIGKILL);
      waitpid(host, nullptr, 0);
    }
    if (status) fprintf(stderr, "child first, a stop %s: status %#x\n", pending ? "pending" : "not pending", status);
    require("a child that records itself first", status == 0);
    other.cont_owed = false;
  }
  other.host_pid = 1000060;
  expect("missing group", -4000, 0, 1, esrch, 0);

  // An identity the thread assumed counts for one process, not for a group.
  sender.cred = {501, 501, 501, 501, 501, 501};
  p::t_assumed_by = sender.pid;
  p::t_cred = {0, 0, 0, 0, 0, 0};
  expect("thread assumed root, one process", 60, 9, 1, 0, 1);
  expect("thread assumed root, group", -60, 9, 1, eperm, 0);
  require("may_signal and the thread's identity", p::may_signal(60, 9));
  sender.cred = {0, 0, 0, 0, 0, 0};
  p::t_cred = {501, 501, 501, 501, 501, 501};
  expect("thread assumed uid 501, one process", 60, 9, 1, eperm, 0);
  expect("thread assumed uid 501, group", -60, 9, 1, 0, 1);
  require("may_signal and the thread's identity", !p::may_signal(60, 9));
  p::t_assumed_by = 0;
  p::g_self = 3;
  expect("pid 1 signals itself", 1, 0, 1, 0, 0);
  p::g_self = 0;
  if (bad || perm.lock.s_.load()) return 1;
  puts("ok signal permission");

  // A deferred wake survives another thread beginning the poster's exit. The poster bumps a
  // sleeping watcher's word under the lock (as post_signal does) while a sibling thread
  // quiesces the process to exit: the unlock must not park it before it sends the wake.
  void* mem = mmap(nullptr, sizeof(p::Table), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) {
    fprintf(stderr, "shared table: %s\n", strerror(errno));
    return 1;
  }
  p::g = new (mem) p::Table{};
  auto& watched_proc = p::g->procs[3];
  watched_proc.used = true;
  watched_proc.pid = 30;
  watched_proc.sig_watched = true;
  const uint32_t seq = watched_proc.wake_seq.load();
  fflush(nullptr);
  pid_t poster = fork();
  if (poster < 0) return 1;
  if (poster == 0) {
    idroid::shm::reset_after_fork();
    static std::atomic<bool> bumped{false};
    pthread_t th;
    auto post = [](void*) -> void* {
      usleep(100 * 1000);  // the watcher (this test's parent) is asleep by now
      p::Wakes w;
      {
        idroid::shm::Hold h(p::g->lock);
        p::Proc& t = *p::by_pid(30);
        t.sig_posted[15]++;
        w.add(t);
        w.bump();
        bumped.store(true);
        usleep(20 * 1000);  // the main thread begins this process's exit meanwhile
      }
      w.send();
      return nullptr;
    };
    if (pthread_create(&th, nullptr, post, nullptr)) _exit(2);
    while (!bumped.load()) usleep(100);
    idroid::shm::quiesce_others();
    _exit(0);
  }
  const bool woken = idroid::shm::wait_raw(&watched_proc.wake_seq, seq, 2000LL * 1000 * 1000);
  int poster_status = -1;
  waitpid(poster, &poster_status, 0);
  if (!woken || watched_proc.wake_seq.load() != seq + 1 || watched_proc.sig_posted[15] != 1 ||
      !WIFEXITED(poster_status) || WEXITSTATUS(poster_status)) {
    fprintf(stderr, "deferred wake across a sibling's exit: woken=%d status=%#x\n", woken, poster_status);
    return 1;
  }
  puts("ok a deferred watcher wake survives a sibling thread's exit");
  return 0;
}
