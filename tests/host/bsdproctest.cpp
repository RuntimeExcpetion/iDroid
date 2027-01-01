// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of proc_info / proc_info_extended_id (kernel/bsd_proc.cpp):
// LISTPIDS, PIDINFO (bsdinfo, shortbsdinfo, pathinfo, uniqid, platform, coalition,
// taskinfo, listfds, vnodepathinfo), PIDFDINFO (vnode, pipe, socket error),
// PIDRUSAGE (flavors 0..6), LISTCOALITIONS, TERMINATE, the calls that take an audit token
// (SIGNAL, TERMINATE and their DELEGATE forms), DIRTYCONTROL, SET_DYLD_IMAGES, permission checks, truncation, and EFAULT handling.
//   scripts/test-host.sh
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/commpage.h"
#include "../../kernel/darwin.h"
#include "../../kernel/fileport.h"
#include "../../kernel/gpu.h"
#include "../../kernel/identity.h"
#include "../../kernel/kevent.h"
#include "../../kernel/loader.h"
#include "../../kernel/log.h"
#include "../../kernel/open_guard.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/trap.h"
#include "../../kernel/wifi.h"

namespace idroid {

char g_exe_path[1024] = "/sbin/launchd";
uint32_t g_log_mask = 0;
void logf(const char*, ...) {}

namespace shm {
void Lock::lock() {}
void Lock::unlock() {}
}  // namespace shm

static bool g_is_ios = true;
static proc::Cred g_caller_cred{501, 501, 501, 501, 501, 501};
static int32_t g_self_pid = 100;
static bool g_fail_copy_out = false;
static bool g_may_signal = true;
static bool g_entitled = false;
static int g_terminated_pid = 0;
static int g_killed_pid = 0, g_killed_sig = 0;
static int g_dirty_pid = 0, g_dirty_flavor = 0;
static uint32_t g_dirty_arg = 0;
static uint64_t g_dyld_addr = 0;
static uint32_t g_dyld_len = 0;
static int g_dyld_calls = 0;
static char g_root[128] = "/";  // a directory every host has
static char g_cwd[128] = "/var/mobile";

namespace identity {
bool ios() { return g_is_ios; }
}  // namespace identity

namespace commpage {
uint64_t frequency() { return 24000000; }
}  // namespace commpage

namespace loader {
uint32_t g_platform = 2;  // PLATFORM_IOS
const char* cache_region_path(const char* name, uint64_t, uint64_t, uint64_t&) { return name ? name : ""; }
}  // namespace loader

namespace darwin {
bool g_macos_ssv = false;
int err(int linux_errno) { return linux_errno; }
void stat_from_linux(const struct stat& in, stat64_* out) {
  *out = {};
  out->ino = in.st_ino;
}
}  // namespace darwin

namespace gpu {
bool is_host_pidfd(int) { return false; }
}  // namespace gpu

static int g_internal_fd = -1;

namespace fileport {
bool is_internal_fd(int fd) { return fd >= 0 && fd == g_internal_fd; }
}  // namespace fileport

namespace kevent {
bool is_internal_fd(int fd) { return fd == 901; }
}  // namespace kevent

namespace wifi {
bool is_internal_fd(int fd) { return fd == 902; }
}  // namespace wifi

namespace path {
const char* root() { return g_root; }
size_t root_len() { return strlen(g_root); }
const char* process_cwd() { return g_cwd; }
int resolve(const char* p, bool, char* out, char*, const char*, bool) {
  if (!p) return -1;
  snprintf(out, path::kMax, "%s%s", g_root, p);
  return 0;
}
int resolve_real(const char* p, bool follow, char* out, char*) { return resolve(p, follow, out, nullptr, nullptr, false); }
bool to_process_name(char*) { return true; }
const char* process_root() { return "/"; }
}  // namespace path

namespace proc {
Cred& cred() { return g_caller_cred; }
int32_t self_pid() { return g_self_pid; }
int ppid_of(int32_t pid) {
  if (pid == 100) return 1;
  if (pid == 200) return 100;
  return 0;
}
int32_t pgid_of(int32_t pid) { return pid; }
int host_pid_of(int32_t pid) {
  if (pid == 100 || pid == 200) return getpid();
  return 0;
}
bool image_of(int32_t pid, char* path, size_t cap, ExecImage* out) {
  if (!path_of(pid, path, cap)) return false;
  *out = {};
  if (pid == 200)
    for (unsigned i = 0; i < sizeof out->uuid; ++i) out->uuid[i] = i + 1;
  return true;
}
bool path_of(int32_t pid, char* out, size_t cap) {
  if (pid == 100) {
    snprintf(out, cap, "/Applications/TestApp.app/TestApp");
    return true;
  }
  if (pid == 200) {
    snprintf(out, cap, "/usr/libexec/otherd");
    return true;
  }
  if (pid == 300) {
    snprintf(out, cap, "/System/Library/ExtensionKit/Extensions/PhotosPosterProvider.appex/PhotosPosterProvider");
    return true;
  }
  if (pid == 400) {
    snprintf(out, cap, "/System/Library/Frameworks/WebKit.framework/com.apple.WebKit.WebContent.EnhancedSecurity");
    return true;
  }
  return false;
}
bool cred_of_pid(int32_t pid, Cred* out) {
  if (pid == 100) {
    *out = g_caller_cred;
    return true;
  }
  if (pid == 200) {
    *out = {502, 502, 502, 502, 502, 502};
    return true;
  }
  return false;
}
bool start_time_of(int32_t pid, int64_t* sec, int32_t* usec) {
  if (pid != 100) return false;
  *sec = 1700000000;
  *usec = 123456;
  return true;
}
uint64_t start_abstime_of(int32_t) { return 424242; }
uint64_t guest_vsize(int) { return 1ull << 30; }
bool is_image_fd(int) { return false; }
bool cwd_of(int32_t, char* out, size_t cap) {
  snprintf(out, cap, "/");
  return true;
}
bool root_of(int32_t, char* out, size_t cap) {
  snprintf(out, cap, "/");
  return true;
}
bool memory(int, Memory& m, bool) {
  m.locked = 4096;
  m.resident = 8192;
  m.peak = 16384;
  m.csw = 77;
  return true;
}
DiskIO disk_io(int) { return {1024, 2048}; }
int filter_pids(int type, uint32_t, int32_t (&out)[kMaxProcs]) {
  if (type == 1) {
    out[0] = 1;
    out[1] = 100;
    out[2] = 200;
    return 3;
  }
  return 0;
}
bool coalition_of_pid(int32_t, uint64_t (&ids)[2]) {
  ids[0] = 11;
  ids[1] = 22;
  return true;
}
int list_coalitions(int coal_type, bool, uint32_t, CoalitionEntry* out, int max_count) {
  if (max_count < 2) return 0;
  if (coal_type == -1) {
    out[0] = {11, 0, 1};
    out[1] = {22, 1, 2};
    return 2;
  }
  out[0] = {11, static_cast<uint32_t>(coal_type), 1};
  return 1;
}
bool may_signal(int32_t, int) { return g_may_signal; }
int terminate_process(int32_t pid) {
  g_terminated_pid = pid;
  return 0;
}
trap::Sys kill(trap::Ctx&, const uint64_t* a) {
  g_killed_pid = static_cast<int>(a[0]);
  g_killed_sig = static_cast<int>(a[1]);
  return g_may_signal ? trap::Sys::ok() : trap::Sys::fail(darwin::EPERM_);
}
trap::Sys dirty_control(int32_t pid, int flavor, uint32_t arg) {
  g_dirty_pid = pid;
  g_dirty_flavor = flavor;
  g_dirty_arg = arg;
  return trap::Sys::ok(7);
}
bool update_dyld_info(uint64_t addr, uint64_t len) {
  g_dyld_addr = addr;
  g_dyld_len = static_cast<uint32_t>(len);
  ++g_dyld_calls;
  return true;
}
}  // namespace proc

namespace trap {
Sys proc_info(Ctx&, const uint64_t* a);
Sys proc_info_extended_id(Ctx& c, const uint64_t* a);

int32_t volume_dev(const char*, uint64_t*, bool) { return -1; }
constexpr int32_t kVolume = 0x1000004;  // no device of the host's
darwin::stat64_ stat_of_file(const char*, struct stat st, int, bool) {
  darwin::stat64_ s{};
  s.dev = kVolume;
  s.ino = st.st_ino;
  return s;
}
bool is_open_receiver(int) { return false; }
bool net_is_internal_fd(int) { return false; }
bool entitlement(const char* path, const char* key, char*, size_t) {
  return g_entitled && !strcmp(path, "/sbin/launchd") && !strcmp(key, "com.apple.private.delegate-signals");
}
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (src < 4096) return false;
  memcpy(dst, reinterpret_cast<const void*>(src), n);
  return true;
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (g_fail_copy_out || !dst) return false;
  memcpy(reinterpret_cast<void*>(dst), src, n);
  return true;
}
}  // namespace trap

}  // namespace idroid

using namespace idroid;
namespace d = darwin;

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++g_failures;
  } else {
    printf("ok %s\n", what);
  }
}

trap::Sys call_proc(uint64_t call, uint64_t pid, uint64_t flavor, uint64_t arg, void* buf, uint64_t cap) {
  trap::Ctx ctx{};
  uint64_t a[6] = {call, pid, flavor, arg, reinterpret_cast<uint64_t>(buf), cap};
  return trap::proc_info(ctx, a);
}

void test_extended_id() {
  trap::Ctx ctx{};
  uint8_t buf[136] = {};
  uint64_t both[8] = {2, 100, 3, 3, 1, 0, reinterpret_cast<uint64_t>(buf), sizeof buf};
  check(trap::proc_info_extended_id(ctx, both).err == d::EINVAL_, "extended_id rejects both flags");

  uint64_t bad_ver[8] = {2, 100, 3, 1, 99, 0, reinterpret_cast<uint64_t>(buf), sizeof buf};
  check(trap::proc_info_extended_id(ctx, bad_ver).err == d::ESRCH_, "extended_id rejects mismatched idversion");

  uint64_t bad_uniq[8] = {2, 100, 3, 2, 999, 0, reinterpret_cast<uint64_t>(buf), sizeof buf};
  check(trap::proc_info_extended_id(ctx, bad_uniq).err == d::ESRCH_, "extended_id rejects mismatched uniqueid");

  uint64_t ok_call[8] = {2, 100, 3, 1, 1, 0, reinterpret_cast<uint64_t>(buf), sizeof buf};
  auto r = trap::proc_info_extended_id(ctx, ok_call);
  check(!r.err && r.v0 == 136, "extended_id forwards matching idversion");
}

void test_listpids() {
  g_is_ios = true;
  g_caller_cred = {501, 501, 501, 501, 501, 501};
  // Non-root iOS only sees itself.
  int32_t pids[8] = {};
  auto r = call_proc(1, 1, 0, 0, pids, sizeof pids);
  check(!r.err && r.v0 == 4 && pids[0] == 100, "non-root iOS LISTPIDS returns only caller");

  // Size query without buffer.
  auto q = call_proc(1, 1, 0, 0, nullptr, 0);
  check(!q.err && q.v0 == 256, "non-root iOS LISTPIDS size query");

  // Root sees filtered list, truncated cleanly to buffer capacity.
  g_caller_cred = {0, 0, 0, 0, 0, 0};
  int32_t small[2] = {};
  auto rr = call_proc(1, 1, 0, 0, small, sizeof small);
  check(!rr.err && rr.v0 == 8 && small[0] == 1 && small[1] == 100, "root LISTPIDS truncates to buffer");
  check(call_proc(1, 1, 0, 0, small, 2).err == d::ENOMEM_, "LISTPIDS bufsize < 4 returns ENOMEM");

  g_fail_copy_out = true;
  check(call_proc(1, 1, 0, 0, small, sizeof small).err == d::EFAULT_, "LISTPIDS EFAULT on bad buffer");
  g_fail_copy_out = false;
  g_caller_cred = {501, 501, 501, 501, 501, 501};
}

void test_pidinfo() {
  check(call_proc(2, 999, 3, 0, nullptr, 0).err == d::ESRCH_, "PIDINFO unknown pid returns ESRCH");

  uint8_t bsd[136] = {};
  auto r = call_proc(2, 0, 3, 0, bsd, sizeof bsd);
  check(!r.err && r.v0 == 136, "PROC_PIDTBSDINFO succeeds");
  uint32_t pid = 0, ppid = 0;
  int64_t sec = 0;
  memcpy(&pid, bsd + 12, 4);
  memcpy(&ppid, bsd + 16, 4);
  memcpy(&sec, bsd + 120, 8);
  check(pid == 100 && ppid == 1 && sec == 1700000000, "PROC_PIDTBSDINFO fields match");
  check(strcmp(reinterpret_cast<const char*>(bsd + 48), "TestApp") == 0, "PROC_PIDTBSDINFO exe name matches");
  check(call_proc(2, 100, 3, 0, bsd, 16).err == d::ENOMEM_, "PROC_PIDTBSDINFO short buffer returns ENOMEM");

  uint8_t sbsd[64] = {};
  check(!call_proc(2, 100, 13, 0, sbsd, sizeof sbsd).err, "PROC_PIDT_SHORTBSDINFO succeeds");
  check(strcmp(reinterpret_cast<const char*>(sbsd + 16), "TestApp") == 0, "SHORTBSDINFO exe name matches");

  // Names >= 16 / >= 32 bytes must stay NUL-terminated inside pbi_comm[16], pbi_name[32],
  // and pbsi_comm[16] instead of bleeding into adjacent struct fields.
  uint8_t bsd300[136] = {};
  check(!call_proc(2, 300, 3, 0, bsd300, sizeof bsd300).err, "PROC_PIDTBSDINFO pid 300 succeeds");
  check(bsd300[48 + 15] == '\0' &&
            strcmp(reinterpret_cast<const char*>(bsd300 + 48), "PhotosPosterPro") == 0,
        "PROC_PIDTBSDINFO pbi_comm NUL-terminates 20-char name");
  check(strcmp(reinterpret_cast<const char*>(bsd300 + 64), "PhotosPosterProvider") == 0,
        "PROC_PIDTBSDINFO pbi_name keeps 20-char name");
  uint8_t sbsd300[64] = {};
  check(!call_proc(2, 300, 13, 0, sbsd300, sizeof sbsd300).err, "SHORTBSDINFO pid 300 succeeds");
  check(sbsd300[16 + 15] == '\0' &&
            strcmp(reinterpret_cast<const char*>(sbsd300 + 16), "PhotosPosterPro") == 0,
        "SHORTBSDINFO pbsi_comm NUL-terminates 20-char name");
  uint8_t bsd400[136] = {};
  check(!call_proc(2, 400, 3, 0, bsd400, sizeof bsd400).err, "PROC_PIDTBSDINFO pid 400 succeeds");
  check(bsd400[48 + 15] == '\0' && bsd400[64 + 31] == '\0' &&
            strcmp(reinterpret_cast<const char*>(bsd400 + 48), "com.apple.WebKi") == 0 &&
            strcmp(reinterpret_cast<const char*>(bsd400 + 64), "com.apple.WebKit.WebContent.Enh") == 0,
        "PROC_PIDTBSDINFO NUL-terminates pbi_comm and pbi_name for 44-char name");

  char pbuf[256] = {};
  auto pr = call_proc(2, 100, 11, 0, pbuf, sizeof pbuf);
  check(!pr.err && pr.v0 == 0 && strcmp(pbuf, "/Applications/TestApp.app/TestApp") == 0,
        "PROC_PIDPATHINFO returns path and 0");
  check(call_proc(2, 100, 11, 0, pbuf, 4).err == d::ENOMEM_, "PROC_PIDPATHINFO short buffer returns ENOMEM");

  uint8_t uniq[56] = {};
  check(!call_proc(2, 200, 17, 0, uniq, sizeof uniq).err, "PROC_PIDUNIQIDENTIFIERINFO succeeds");
  uint8_t combined[192] = {};
  check(!call_proc(2, 200, 18, 0, combined, sizeof combined).err, "BSDINFOWITHUNIQID succeeds");
  for (unsigned i = 0; i < 16; ++i)
    check(uniq[i] == i + 1 && combined[136 + i] == uniq[i], "both flavors report the target UUID");
  uint64_t uid64 = 0, puniq64 = 0;
  int32_t ver = 0;
  memcpy(&uid64, uniq + 16, 8);
  memcpy(&puniq64, uniq + 24, 8);
  memcpy(&ver, uniq + 32, 4);
  check(uid64 == 200 && puniq64 == 100 && ver == 1, "UNIQIDENTIFIERINFO fields match");

  uint32_t plat = 0;
  check(!call_proc(2, 100, 30, 0, &plat, sizeof plat).err && plat == 2, "PROC_PIDPLATFORMINFO returns platform");

  uint64_t coal[5] = {};
  check(!call_proc(2, 100, 20, 0, coal, sizeof coal).err && coal[0] == 11 && coal[1] == 22,
        "PROC_PIDCOALITIONINFO returns coalition ids");

  // Non-root iOS cannot inspect another process's task info or fds.
  g_is_ios = true;
  g_caller_cred = {501, 501, 501, 501, 501, 501};
  uint8_t task[96] = {};
  check(call_proc(2, 200, 4, 0, task, sizeof task).err == d::EPERM_, "non-root iOS TASKINFO on other pid EPERM");
  check(call_proc(2, 200, 1, 0, nullptr, 0).err == d::EPERM_, "non-root iOS LISTFDS on other pid EPERM");

  // Self taskinfo includes csw.
  auto tr = call_proc(2, 100, 4, 0, task, sizeof task);
  uint32_t csw = 0;
  memcpy(&csw, task + 80, 4);
  check(!tr.err && tr.v0 == 96 && csw == 77, "PROC_PIDTASKINFO populates pti_csw");

  // LISTFDS size query for self succeeds.
  auto lf = call_proc(2, 100, 1, 0, nullptr, 0);
  check(!lf.err && lf.v0 >= 8, "PROC_PIDLISTFDS size query returns visible fds");

  // VNODEPATHINFO fills cwd and root.
  uint8_t vnp[1176 * 2] = {};
  auto vr = call_proc(2, 100, 9, 0, vnp, sizeof vnp);
  check(!vr.err && strcmp(reinterpret_cast<const char*>(vnp + 152), "/var/mobile") == 0 &&
            strcmp(reinterpret_cast<const char*>(vnp + 1176 + 152), "/") == 0,
        "PROC_PIDVNODEPATHINFO populates cwd and root");
  int32_t dev = 0;
  memcpy(&dev, vnp + 1176, sizeof dev);
  check(dev == trap::kVolume, "PROC_PIDVNODEPATHINFO gives the device the guest's stat gives");

  // EFAULT handling.
  g_fail_copy_out = true;
  check(call_proc(2, 100, 3, 0, bsd, sizeof bsd).err == d::EFAULT_, "PIDINFO EFAULT on bad buffer");
  g_fail_copy_out = false;
  check(call_proc(2, 100, 24, 0, nullptr, 0).err == d::ESRCH_, "PIDINFO exit reason flavor returns ESRCH");
  check(call_proc(2, 100, 999, 0, nullptr, 0).err == d::ENOTSUP_, "PIDINFO unknown flavor returns ENOTSUP");
}

void test_fdinfo() {
  check(call_proc(3, 100, 1, -1, nullptr, 0).err == d::EBADF_, "PIDFDINFO rejects negative fd");

  int pfd[2];
  if (pipe(pfd) != 0) {
    check(false, "pipe() succeeds for PIDFDINFO tests");
    return;
  }
  uint8_t pipe_info[24 + 160] = {};
  auto r = call_proc(3, 100, 6, pfd[0], pipe_info, sizeof pipe_info);
  uint32_t ftype = 0;
  memcpy(&ftype, pipe_info + 16, 4);
  check(!r.err && r.v0 == sizeof pipe_info && ftype == 6, "PROC_PIDFDPIPEINFO reports pipe");
  check(call_proc(3, 100, 3, pfd[0], nullptr, 0).err == d::ENOTSOCK_, "socket flavor on pipe returns ENOTSOCK");
  check(call_proc(3, 100, 1, pfd[0], nullptr, 0).err == d::EBADF_, "vnode flavor on pipe returns EBADF");

  g_internal_fd = pfd[0];
  check(call_proc(3, 100, 6, pfd[0], pipe_info, sizeof pipe_info).err == d::EBADF_,
        "PIDFDINFO hides open internal fd");
  g_internal_fd = -1;

  // Another process's file is held by a descriptor of ikernel's own, which is gone afterwards.
  const int file = open("/dev/null", O_RDONLY);  // an app may not read "/"
  const int next = dup(file);
  check(file >= 0 && next >= 0, "open() and dup() succeed for PIDFDINFO tests");
  close(next);
  g_caller_cred = {0, 0, 0, 0, 0, 0};
  uint8_t vnode_info[24 + 152] = {};
  r = call_proc(3, 200, 1, file, vnode_info, sizeof vnode_info);
  int32_t dev = 0;
  memcpy(&dev, vnode_info + 24, sizeof dev);
  check(!r.err && r.v0 == sizeof vnode_info && dev == trap::kVolume, "vnode flavor of another process");
  check(call_proc(3, 200, 1, pfd[0], nullptr, 0).err == d::EBADF_, "vnode flavor on another's pipe returns EBADF");
  check(fcntl(next, F_GETFD) < 0 && trap::g_pending_opens.empty(), "vnode flavor leaves no descriptor open");
  g_caller_cred = {501, 501, 501, 501, 501, 501};
  close(file);

  close(pfd[0]);
  close(pfd[1]);
}

void test_rusage_coalitions_and_misc() {
  uint8_t ru[464] = {};
  check(call_proc(9, 100, -1, 0, ru, sizeof ru).err == d::EINVAL_, "PIDRUSAGE negative flavor EINVAL");
  check(call_proc(9, 100, 7, 0, ru, sizeof ru).err == d::EINVAL_, "PIDRUSAGE flavor>6 EINVAL");
  check(call_proc(9, 0, 0, 0, ru, sizeof ru).err == d::ESRCH_, "PIDRUSAGE pid=0 ESRCH");
  check(call_proc(9, 200, 4, 0, ru, sizeof ru).err == d::EPERM_, "PIDRUSAGE unauthorized EPERM");

  auto rr = call_proc(9, 100, 4, 0, ru, sizeof ru);
  uint64_t read_b = 0, write_b = 0, peak = 0;
  memcpy(&read_b, ru + 18 * 8, 8);
  memcpy(&write_b, ru + 19 * 8, 8);
  memcpy(&peak, ru + 30 * 8, 8);
  check(!rr.err && read_b == 1024 && write_b == 2048 && peak == 16384,
        "PIDRUSAGE v4 populates disk IO and peak footprint");

  // LISTCOALITIONS
  check(call_proc(0xb, 1, 0, 0, nullptr, 0).err == d::EPERM_, "non-root iOS LISTCOALITIONS EPERM");
  g_caller_cred = {0, 0, 0, 0, 0, 0};
  check(call_proc(0xb, 9, 0, 0, nullptr, 0).err == d::EINVAL_, "LISTCOALITIONS bad flavor EINVAL");
  proc::CoalitionEntry entries[4] = {};
  auto cr = call_proc(0xb, 1, 0, 0, entries, sizeof entries);
  check(!cr.err && cr.v0 == 2 * sizeof(proc::CoalitionEntry) && entries[0].id == 11,
        "LISTCOALITIONS returns entries");
  g_caller_cred = {501, 501, 501, 501, 501, 501};

  // TERMINATE
  check(call_proc(7, 0, 0, 0, nullptr, 0).err == d::EINVAL_, "TERMINATE pid=0 EINVAL");
  check(call_proc(7, 100, 0, 0, nullptr, 0).err == d::EPERM_, "TERMINATE self EPERM");
  check(call_proc(7, 999, 0, 0, nullptr, 0).err == d::ESRCH_, "TERMINATE unknown pid ESRCH");
  g_may_signal = false;
  check(call_proc(7, 200, 0, 0, nullptr, 0).err == d::EPERM_, "TERMINATE denied returns EPERM");
  g_may_signal = true;
  auto term = call_proc(7, 200, 0, 0, nullptr, 0);
  check(!term.err && term.v0 == SIGKILL && g_terminated_pid == 200, "TERMINATE returns SIGKILL and terminates");

  // DIRTYCONTROL & SET_DYLD_IMAGES
  auto dc = call_proc(8, 100, 2, 1, nullptr, 0);
  check(!dc.err && dc.v0 == 7 && g_dirty_pid == 100 && g_dirty_flavor == 2 && g_dirty_arg == 1,
        "DIRTYCONTROL forwards arguments");
  check(call_proc(0xf, 200, 0, 0, nullptr, 0).err == d::EINVAL_, "SET_DYLD_IMAGES rejects other pid");
  check(!call_proc(0xf, 100, 0, 0, reinterpret_cast<void*>(0x1234000), 64).err &&
            g_dyld_calls == 1 && g_dyld_addr == 0x1234000 && g_dyld_len == 64,
        "SET_DYLD_IMAGES records address and length");

  check(call_proc(99, 0, 0, 0, nullptr, 0).err == d::ENOTSUP_, "unknown proc_info call returns ENOTSUP");
}

void test_audit_tokens() {
  enum { kSignal = 0x11, kTerminate = 0x12, kDelegateSignal = 0x13, kDelegateTerminate = 0x14 };
  struct Token { uint32_t val[8]; };
  auto token = [](uint32_t pid) { return Token{{0, 0, 0, 0, 0, pid, 0, 1}}; };
  Token self = token(100), other = token(200), gone = token(999), stale = token(200);
  stale.val[7] = 2;
  g_terminated_pid = g_killed_pid = 0;

  auto r = call_proc(kSignal, 0, 15, 0, &other, sizeof other);
  check(!r.err && r.v0 == 0 && g_killed_pid == 200 && g_killed_sig == 15, "SIGNAL_AUDITTOKEN sends the signal");
  g_killed_pid = 0;
  check(call_proc(kSignal, 0, 15, 0, nullptr, sizeof other).err == d::EINVAL_, "SIGNAL_AUDITTOKEN no buffer");
  check(call_proc(kSignal, 0, 15, 0, &other, 31).err == d::EINVAL_, "SIGNAL_AUDITTOKEN size");
  check(call_proc(kSignal, 0, 15, 0, reinterpret_cast<void*>(8), 32).err == d::EFAULT_, "SIGNAL_AUDITTOKEN EFAULT");
  check(call_proc(kSignal, 0, 0, 0, &other, sizeof other).err == d::EINVAL_, "SIGNAL_AUDITTOKEN signal 0");
  check(call_proc(kSignal, 0, 32, 0, &other, sizeof other).err == d::EINVAL_, "SIGNAL_AUDITTOKEN signal 32");
  check(call_proc(kSignal, 0, 15, 0, &gone, sizeof gone).err == d::ESRCH_, "SIGNAL_AUDITTOKEN unknown pid");
  check(call_proc(kSignal, 0, 15, 0, &stale, sizeof stale).err == d::ESRCH_, "SIGNAL_AUDITTOKEN other idversion");
  check(g_killed_pid == 0, "a refused SIGNAL_AUDITTOKEN sends nothing");

  check(call_proc(kTerminate, 0, 0, 0, &self, sizeof self).err == d::EPERM_, "TERMINATE_AUDITTOKEN self");
  check(call_proc(kTerminate, 0, 0, 0, &stale, sizeof stale).err == d::ESRCH_, "TERMINATE_AUDITTOKEN other idversion");
  g_may_signal = false;
  check(call_proc(kTerminate, 0, 0, 0, &other, sizeof other).err == d::EPERM_, "TERMINATE_AUDITTOKEN denied");
  g_may_signal = true;
  check(g_terminated_pid == 0, "a refused TERMINATE_AUDITTOKEN ends nothing");
  r = call_proc(kTerminate, 0, 0, 0, &other, sizeof other);
  check(!r.err && r.v0 == SIGKILL && g_terminated_pid == 200, "TERMINATE_AUDITTOKEN returns its signal");

  // The process that asked, then the target.
  g_terminated_pid = 0;
  Token pair[2] = {self, other}, asked_by_gone[2] = {gone, other}, of_gone[2] = {self, gone};
  check(call_proc(kDelegateSignal, 0, 15, 0, pair, sizeof pair).err == d::EPERM_, "DELEGATE_SIGNAL needs the entitlement");
  check(call_proc(kDelegateTerminate, 0, 0, 0, pair, sizeof pair).err == d::EPERM_,
        "DELEGATE_TERMINATE needs the entitlement");
  check(g_killed_pid == 0 && g_terminated_pid == 0, "a refused delegate call does nothing");
  g_entitled = true;
  check(call_proc(kDelegateSignal, 0, 15, 0, pair, sizeof(Token)).err == d::EINVAL_, "DELEGATE_SIGNAL takes two tokens");
  check(call_proc(kDelegateTerminate, 0, 0, 0, asked_by_gone, sizeof pair).err == d::ESRCH_,
        "DELEGATE_TERMINATE for a process that is gone");
  check(call_proc(kDelegateTerminate, 0, 0, 0, of_gone, sizeof pair).err == d::ESRCH_, "DELEGATE_TERMINATE unknown pid");
  r = call_proc(kDelegateSignal, 0, 1, 0, pair, sizeof pair);
  check(!r.err && r.v0 == 0 && g_killed_pid == 200 && g_killed_sig == 1, "DELEGATE_SIGNAL signals the target");
  r = call_proc(kDelegateTerminate, 0, 0, 0, pair, sizeof pair);
  check(!r.err && r.v0 == SIGKILL && g_terminated_pid == 200, "DELEGATE_TERMINATE ends the target");
  g_entitled = false;
}

}  // namespace

int main() {
  test_extended_id();
  test_listpids();
  test_pidinfo();
  test_fdinfo();
  test_rusage_coalitions_and_misc();
  test_audit_tokens();
  if (g_failures) {
    fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
  }
  puts("all bsdproc tests passed");
  return 0;
}
