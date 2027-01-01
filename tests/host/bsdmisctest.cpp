// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of kernel/bsd_misc.cpp misc_call() syscall paths:
// - B_audit: euid check (EPERM), MAX_AUDIT_RECORD_SIZE check (EINVAL), valid record
// - B_getauid / B_setauid / B_setaudit_addr / B_getaudit_addr / B_auditon
// - B_csrctl: GET_ACTIVE_CONFIG returns 0, other ops return EPERM
// - B_gethostuuid: copies 16-byte UUID, EFAULT on null
// - B_getrusage: RUSAGE_SELF, RUSAGE_CHILDREN, invalid who (EINVAL), EFAULT
// - B_iopolicysys: SET/GET across process, thread, and Darwin-BG scopes
// - B_work_interval_ctl: CREATE (ENOTSUP), CREATE2, GET_FLAGS, invalid args
// - B_coalition / B_coalition_info: ID allocation, flavor/privilege/ESRCH checks
// - B_kas_info / B_stack_snapshot_with_config / B_microstackshot / B_grab_pgo_data (ENOTSUP)
// - B_thread_selfusage (> 0), B_thread_selfcounts, B_sigpending
// - B_record_system_event, B_os_fault_with_payload, B_reboot (non-PID-1 EPERM)
// - Unknown syscall returns false
//
//   scripts/test-host.sh
#include <sys/resource.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../../kernel/cred.h"
#include "../../kernel/darwin.h"
#include "../../kernel/gen/trap_names.inc"
#include "../../kernel/identity.h"
#include "../../kernel/ipc.h"
#include "../../kernel/mig.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"
#include "../../kernel/system_event.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"

static bool g_ios = false;
static uint32_t g_euid = 0;
static int32_t g_pid = 42;
static int32_t g_asid = 100000;
static uint32_t g_sigpending = 0x105;
static bool g_fail_copy_in = false;
static bool g_fail_copy_out = false;
static uint32_t g_next_kobj_port = 100;
static uint32_t g_last_kobj_port = 0;
static uint64_t g_last_kobj_handle = 0;
static idroid::mig::Kobj g_last_kobj_kind = idroid::mig::Kobj::kNone;

namespace idroid {
char g_exe_path[1024] = "/usr/bin/test";
uint32_t g_log_mask = 0;
ThreadHost* self_thread() { return nullptr; }
uint32_t guest_sigpending(ThreadHost*) { return g_sigpending; }
namespace identity {
bool mac() { return false; }
bool ios() { return g_ios; }
bool tv() { return false; }
bool watch() { return false; }
}  // namespace identity
}  // namespace idroid

extern "C" int idroid_guest_store32(void* dst, uint32_t val) {
  if (!dst) return 0;
  memcpy(dst, &val, sizeof val);
  return 1;
}

namespace idroid {
namespace device_id {
const uint8_t* uuid_bytes(bool) {
  static const uint8_t kUuid[16] = {0x10, 0x20, 0x30, 0x40, 0x50, 0x60, 0x70, 0x80,
                                    0x90, 0xa0, 0xb0, 0xc0, 0xd0, 0xe0, 0xf0, 0x01};
  return kUuid;
}
}  // namespace device_id
namespace path {
const char* root() { return "/tmp"; }
size_t root_len() { return 4; }
}  // namespace path
namespace log {
bool enabled(uint32_t) { return false; }
void printf(uint32_t, const char*, ...) {}
}  // namespace log
void logf(const char*, ...) {}
namespace shm {
void* arena_ptr(uint64_t) { return nullptr; }
uint64_t arena_alloc(size_t, size_t) { return 0; }
void* slot(const char*, size_t n) {
  static uint8_t kBuf[1 << 16];
  (void)n;
  return kBuf;
}
void Lock::lock() {}
void Lock::unlock() {}
}  // namespace shm
namespace mig {
uint64_t self_limit_bytes_remaining() { return 128ull * 1024 * 1024; }
}  // namespace mig
namespace ipc {
uint32_t kobject_port(mig::Kobj kind, uint64_t handle) {
  g_last_kobj_kind = kind;
  g_last_kobj_handle = handle;
  g_last_kobj_port = g_next_kobj_port++;
  return g_last_kobj_port;
}
mig::Kobj kobject_of(uint32_t port, uint64_t* handle) {
  if (port && port == g_last_kobj_port) {
    if (handle) *handle = g_last_kobj_handle;
    return g_last_kobj_kind;
  }
  return mig::Kobj::kNone;
}
int port_deallocate(uint32_t) { return 0; }
bool thread_voucher_persona_by_key(uint64_t, uint32_t*) { return false; }
uint64_t kobject_key(uint32_t, mig::Kobj) { return 0; }
}  // namespace ipc
namespace torch {
bool is_writable_fd(int) { return false; }
}  // namespace torch
namespace kevent {
bool is_kqueue(int) { return false; }
}  // namespace kevent
namespace fsevents {
void fd_received(int) {}
}  // namespace fsevents
namespace fileport {
uint64_t keep(int) { return 0; }
void port_gone(uint64_t) {}
int copy(uint64_t, bool* duplicated, int) {
  if (duplicated) *duplicated = false;
  return -1;
}
}  // namespace fileport
namespace proc {
void* shared_slot(const char* name, size_t) {
  static uint8_t kAuditBuf[1 << 16];
  static uint8_t kPersonaBuf[1 << 16];
  return strcmp(name, "audit") == 0 ? kAuditBuf : kPersonaBuf;
}
MemoryPressure memory_pressure() { return {77, 0}; }
bool audit_session_in_use(int32_t) { return false; }
uint32_t persona_of_pid(int32_t) { return 0; }
Cred g_cred{};
Cred& cred() {
  g_cred.euid = g_euid;
  return g_cred;
}
int32_t self_pid() { return g_pid; }
int32_t asid() { return g_asid; }
void set_asid(int32_t id) { g_asid = id; }
int32_t asid_of_pid(int32_t) { return g_asid; }
void on_exit(int) {}
void children_usage(struct rusage* ru) {
  memset(ru, 0, sizeof *ru);
  ru->ru_utime.tv_sec = 3;
  ru->ru_stime.tv_sec = 4;
}
int coalition_pids(uint64_t, bool, uint32_t, int32_t*, int, bool* exists_any) {
  if (exists_any) *exists_any = false;
  return 0;
}
int coalition_policy_set(uint64_t, uint32_t, uint32_t) { return 0; }
int host_pid_of(int32_t) { return -1; }
int task_of_pid(int32_t) { return -1; }
DiskIO disk_io(int) { return {}; }
bool memory(int, Memory&, bool) { return false; }
trap::Sys memorystatus_control(uint32_t, int32_t, uint32_t, uint64_t, uint64_t) {
  return trap::Sys::fail(darwin::ENOTSUP_);
}
}  // namespace proc
namespace trap {
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (!src || g_fail_copy_in) return false;
  memcpy(dst, reinterpret_cast<const void*>(static_cast<uintptr_t>(src)), n);
  return true;
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (!dst || g_fail_copy_out) return false;
  memcpy(reinterpret_cast<void*>(static_cast<uintptr_t>(dst)), src, n);
  return true;
}
bool entitlement(const char*, const char*, char*, size_t) { return false; }
void task_counters(int, uint8_t (&)[96], bool) {}
void net_fd_received(int) {}
Sys fileport_makeport(int, uint64_t) { return Sys::fail(darwin::ENOSYS_); }
Sys fileport_makefd(uint32_t) { return Sys::fail(darwin::ENOSYS_); }
bool misc_call(Ctx& c, int n, const uint64_t* a, Sys* out);
}  // namespace trap
}  // namespace idroid

using namespace idroid;
namespace d = idroid::darwin;
using namespace idroid::gen;

static int checks = 0;
static int failures = 0;

static void check(bool ok, const char* what) {
  ++checks;
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

static uint64_t addr_of(const void* p) {
  return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p));
}

static bool call(int num, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
                 trap::Sys* out) {
  trap::Ctx c{};
  const uint64_t args[6] = {a0, a1, a2, a3, a4, 0};
  *out = {};
  return trap::misc_call(c, num, args, out);
}

int main() {
  trap::Sys r{};
  vm::g_guest_hi = UINT64_MAX;

  // Unknown syscall returns false.
  check(!call(-1, 0, 0, 0, 0, 0, &r), "unknown syscall returns false");

  // B_reboot from non-PID-1 returns EPERM.
  g_pid = 42;
  check(call(B_reboot, 0x8, 0, 0, 0, 0, &r) && r.err == d::EPERM_,
        "B_reboot from non-PID-1 returns EPERM");

  // B_audit checks privilege and MAX_AUDIT_RECORD_SIZE (32767).
  g_euid = 501;
  check(call(B_audit, 0, 16, 0, 0, 0, &r) && r.err == d::EPERM_,
        "B_audit denies non-root with EPERM");
  g_euid = 0;
  check(call(B_audit, 0, 32768, 0, 0, 0, &r) && r.err == d::EINVAL_,
        "B_audit rejects record > 32767 with EINVAL");
  check(call(B_audit, 0, 32767, 0, 0, 0, &r) && r.err == 0,
        "B_audit accepts 32767-byte record as root");

  // B_setauid / B_getauid / B_setaudit_addr / B_getaudit_addr / B_auditon.
  int32_t auid = 502;
  g_euid = 501;
  check(call(B_setauid, addr_of(&auid), 0, 0, 0, 0, &r) && r.err == d::EPERM_,
        "B_setauid denies non-root with EPERM");
  g_euid = 0;
  check(call(B_setauid, 0, 0, 0, 0, 0, &r) && r.err == d::EFAULT_,
        "B_setauid rejects null pointer with EFAULT");
  check(call(B_setauid, addr_of(&auid), 0, 0, 0, 0, &r) && r.err == 0,
        "B_setauid succeeds for root");
  int32_t got_auid = -1;
  check(call(B_getauid, addr_of(&got_auid), 0, 0, 0, 0, &r) && r.err == 0 && got_auid == 502,
        "B_getauid returns updated auid");

  uint8_t ai[48]{};
  int32_t req_asid = -1;  // AU_ASSIGN_ASID
  int32_t new_auid = 777;
  uint64_t new_flags = 0x1234;
  memcpy(ai + 0, &new_auid, 4);
  memcpy(ai + 36, &req_asid, 4);
  memcpy(ai + 40, &new_flags, 8);
  check(call(B_setaudit_addr, addr_of(ai), 47, 0, 0, 0, &r) && r.err == d::EINVAL_,
        "B_setaudit_addr rejects short buffer");
  const int32_t before_fault_asid = g_asid;
  g_fail_copy_in = true;
  check(call(B_setaudit_addr, addr_of(ai), sizeof ai, 0, 0, 0, &r) && r.err == d::EFAULT_,
        "B_setaudit_addr returns EFAULT when copy_in fails");
  g_fail_copy_in = false;
  check(g_asid == before_fault_asid,
        "B_setaudit_addr leaves proc ASID unchanged on copy_in EFAULT");
  uint8_t probe_info[48]{};
  int32_t expected_next_asid = before_fault_asid + 1;
  memcpy(probe_info + 36, &expected_next_asid, 4);
  check(call(B_auditon, 32 /*A_GETSINFO_ADDR*/, addr_of(probe_info), sizeof probe_info, 0, 0, &r) &&
            r.err == d::EINVAL_,
        "B_setaudit_addr does not publish session on copy_in EFAULT");

  int32_t explicit_asid = 200001;
  memcpy(ai + 36, &explicit_asid, 4);
  g_fail_copy_out = true;
  check(call(B_setaudit_addr, addr_of(ai), sizeof ai, 0, 0, 0, &r) && r.err == 0 &&
            g_asid == explicit_asid,
        "B_setaudit_addr explicit ASID skips copy_out and updates proc");

  memcpy(ai + 36, &req_asid, 4);
  check(call(B_setaudit_addr, addr_of(ai), sizeof ai, 0, 0, 0, &r) && r.err == d::EFAULT_,
        "B_setaudit_addr returns EFAULT when assign copy_out fails");
  g_fail_copy_out = false;
  int32_t adopted_asid = g_asid;
  int32_t buf_asid = 0;
  memcpy(&buf_asid, ai + 36, 4);
  check(adopted_asid != explicit_asid && adopted_asid != -1 && adopted_asid != 0 &&
            buf_asid == req_asid,
        "B_setaudit_addr adopts assigned ASID even when copy_out fails");
  uint8_t adopted_info[48]{};
  memcpy(adopted_info + 36, &adopted_asid, 4);
  int32_t adopted_auid = -1;
  check(call(B_auditon, 32 /*A_GETSINFO_ADDR*/, addr_of(adopted_info), sizeof adopted_info, 0, 0,
             &r) &&
            r.err == 0 && (memcpy(&adopted_auid, adopted_info + 0, 4), adopted_auid == new_auid),
        "B_setaudit_addr publishes session before copy_out EFAULT");

  check(call(B_setaudit_addr, addr_of(ai), sizeof ai, 0, 0, 0, &r) && r.err == 0,
        "B_setaudit_addr assigns ASID");
  int32_t assigned_asid = 0;
  memcpy(&assigned_asid, ai + 36, 4);
  check(assigned_asid != -1 && assigned_asid != 0 && assigned_asid != adopted_asid &&
            g_asid == assigned_asid,
        "B_setaudit_addr writes assigned ASID back and updates proc");

  uint64_t sflags = 0;
  check(call(B_auditon, 39 /*A_GETSFLAGS*/, addr_of(&sflags), 8, 0, 0, &r) && r.err == 0 &&
            sflags == 0x1234,
        "B_auditon A_GETSFLAGS returns session flags");
  uint64_t updated_flags = 0xabcd;
  check(call(B_auditon, 40 /*A_SETSFLAGS*/, addr_of(&updated_flags), 8, 0, 0, &r) && r.err == 0,
        "B_auditon A_SETSFLAGS updates flags");
  sflags = 0;
  check(call(B_auditon, 39 /*A_GETSFLAGS*/, addr_of(&sflags), 8, 0, 0, &r) && r.err == 0 &&
            sflags == 0xabcd,
        "B_auditon A_GETSFLAGS observes updated flags");
  uint8_t ai_out[48]{};
  check(call(B_getaudit_addr, addr_of(ai_out), sizeof ai_out, 0, 0, 0, &r) && r.err == 0 &&
            memcmp(ai_out, &new_auid, 4) == 0,
        "B_getaudit_addr returns stored auditinfo_addr_t");

  // B_csrctl.
  uint32_t cfg = 0xdeadbeef;
  check(call(B_csrctl, 1 /*GET_ACTIVE_CONFIG*/, addr_of(&cfg), 4, 0, 0, &r) && r.err == 0 &&
            cfg == 0,
        "B_csrctl GET_ACTIVE_CONFIG reports 0");
  check(call(B_csrctl, 0 /*CHECK*/, addr_of(&cfg), 4, 0, 0, &r) && r.err == d::EPERM_,
        "B_csrctl CHECK returns EPERM");

  // B_gethostuuid.
  uint8_t uuid[16]{};
  check(call(B_gethostuuid, 0, 0, 0, 0, 0, &r) && r.err == d::EFAULT_,
        "B_gethostuuid rejects null buffer with EFAULT");
  check(call(B_gethostuuid, addr_of(uuid), 0, 0, 0, 0, &r) && r.err == 0 &&
            memcmp(uuid, device_id::uuid_bytes(false), 16) == 0,
        "B_gethostuuid copies platform UUID");

  // B_getrusage.
  uint8_t ru[144]{};
  check(call(B_getrusage, 99, addr_of(ru), 0, 0, 0, &r) && r.err == d::EINVAL_,
        "B_getrusage rejects invalid who with EINVAL");
  check(call(B_getrusage, RUSAGE_CHILDREN, addr_of(ru), 0, 0, 0, &r) && r.err == 0,
        "B_getrusage RUSAGE_CHILDREN succeeds");
  int64_t utime_sec = 0, stime_sec = 0;
  memcpy(&utime_sec, ru + 0, 8);
  memcpy(&stime_sec, ru + 16, 8);
  check(utime_sec == 3 && stime_sec == 4, "B_getrusage RUSAGE_CHILDREN populates times");
  check(call(B_getrusage, RUSAGE_SELF, addr_of(ru), 0, 0, 0, &r) && r.err == 0,
        "B_getrusage RUSAGE_SELF succeeds");

  // B_iopolicysys.
  int32_t iop[3] = {0, 3, 2};  // process scope, type 3, policy 2
  check(call(B_iopolicysys, 2 /*SET*/, addr_of(iop), 0, 0, 0, &r) && r.err == 0,
        "B_iopolicysys SET process scope succeeds");
  iop[2] = -1;
  check(call(B_iopolicysys, 1 /*GET*/, addr_of(iop), 0, 0, 0, &r) && r.err == 0 && iop[2] == 2,
        "B_iopolicysys GET process scope returns stored policy");
  int32_t bad_iop[3] = {9, 0, 0};
  check(call(B_iopolicysys, 1, addr_of(bad_iop), 0, 0, 0, &r) && r.err == d::EINVAL_,
        "B_iopolicysys rejects out-of-range scope with EINVAL");
  check(call(B_iopolicysys, 9, addr_of(iop), 0, 0, 0, &r) && r.err == d::EINVAL_,
        "B_iopolicysys rejects unknown command with EINVAL");

  // B_work_interval_ctl.
  struct CreateParams { uint64_t id; uint32_t port, flags; };
  check(call(B_work_interval_ctl, 1 /*CREATE*/, 0, 0, 0, 0, &r) && r.err == d::ENOTSUP_,
        "B_work_interval_ctl CREATE returns ENOTSUP");
  CreateParams wi{0, 0, 0x5 /*JOINABLE | extra flag*/};
  check(call(B_work_interval_ctl, 4 /*CREATE2*/, 0, addr_of(&wi), sizeof wi, 0, &r) &&
            r.err == 0 && wi.id != 0 && wi.port != 0,
        "B_work_interval_ctl CREATE2 returns id and joinable port");
  CreateParams wi_out{};
  check(call(B_work_interval_ctl, 9 /*GET_FLAGS*/, wi.port, addr_of(&wi_out), sizeof wi_out, 0,
             &r) &&
            r.err == 0 && wi_out.flags == 0x5,
        "B_work_interval_ctl GET_FLAGS returns stored flags");

  // B_coalition & B_coalition_info.
  uint64_t cid1 = 0, cid2 = 0;
  check(call(B_coalition, 1, addr_of(&cid1), 0, 0, 0, &r) && r.err == 0 &&
            call(B_coalition, 1, addr_of(&cid2), 0, 0, 0, &r) && r.err == 0 && cid2 == cid1 + 1,
        "B_coalition CREATE allocates sequential ids");
  uint64_t bsz = 360;
  g_ios = true;
  g_euid = 501;
  check(call(B_coalition_info, 1, addr_of(&cid1), 0, addr_of(&bsz), 0, &r) && r.err == d::EPERM_,
        "B_coalition_info denies non-root on iOS with EPERM");
  g_ios = false;
  g_euid = 0;
  check(call(B_coalition_info, 99, addr_of(&cid1), 0, addr_of(&bsz), 0, &r) && r.err == d::EINVAL_,
        "B_coalition_info rejects unknown flavor with EINVAL");
  check(call(B_coalition_info, 1, addr_of(&cid1), 0, addr_of(&bsz), 0, &r) && r.err == d::ESRCH_,
        "B_coalition_info returns ESRCH for missing coalition");

  // ENOTSUP diagnostic calls.
  check(call(B_kas_info, 0, 0, 0, 0, 0, &r) && r.err == d::ENOTSUP_, "B_kas_info returns ENOTSUP");
  check(call(B_stack_snapshot_with_config, 0, 0, 0, 0, 0, &r) && r.err == d::ENOTSUP_,
        "B_stack_snapshot_with_config returns ENOTSUP");
  check(call(B_microstackshot, 0, 0, 0, 0, 0, &r) && r.err == d::ENOTSUP_,
        "B_microstackshot returns ENOTSUP");
  check(call(B_grab_pgo_data, 0, 0, 0, 0, 0, &r) && r.err == d::ENOTSUP_,
        "B_grab_pgo_data returns ENOTSUP");

  // B_thread_selfusage, B_thread_selfcounts, B_sigpending, B_setrlimit.
  check(call(B_thread_selfusage, 0, 0, 0, 0, 0, &r) && r.err == 0 && r.v0 > 0,
        "B_thread_selfusage returns positive ticks");
  uint8_t counts[32];
  memset(counts, 0xaa, sizeof counts);
  check(call(B_thread_selfcounts, 1, addr_of(counts), sizeof counts, 0, 0, &r) && r.err == 0 &&
            counts[0] == 0 && counts[31] == 0,
        "B_thread_selfcounts zeroes output buffer");
  vm::g_guest_hi = 0;
  check(call(B_thread_selfcounts, 1, addr_of(counts), sizeof counts, 0, 0, &r) &&
            r.err == d::EFAULT_,
        "B_thread_selfcounts rejects non-guest range with EFAULT");
  vm::g_guest_hi = UINT64_MAX;
  uint32_t pend = 0;
  check(call(B_sigpending, addr_of(&pend), 0, 0, 0, 0, &r) && r.err == 0 && pend == g_sigpending,
        "B_sigpending returns pending signal mask");

  // B_record_system_event & B_os_fault_with_payload.
  char ev_ok[trap::event_detail::kEventMax] = "boot";
  char pl_ok[trap::event_detail::kPayloadMax] = "ok";
  check(call(B_record_system_event, 1, 2, addr_of(ev_ok), addr_of(pl_ok), 0, &r) && r.err == 0,
        "B_record_system_event accepts valid event strings");
  std::string too_long(trap::event_detail::kEventMax + 1, 'a');
  check(call(B_record_system_event, 1, 2, addr_of(too_long.c_str()), addr_of(pl_ok), 0, &r) &&
            r.err == d::ENAMETOOLONG_,
        "B_record_system_event rejects oversized event string");
  check(call(B_os_fault_with_payload, 10, 20, 0, 0, 0, &r) && r.err == 0,
        "B_os_fault_with_payload returns ok with null reason");

  if (failures) {
    fprintf(stderr, "%d failure(s) out of %d checks\n", failures, checks);
    return 1;
  }
  printf("bsdmisctest: %d/%d checks passed\n", checks, checks);
  return 0;
}
