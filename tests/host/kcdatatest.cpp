// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of lightweight corpse kcdata storage and delivery (kernel/kcdata.cpp, kernel/ipc.cpp):
// verifies slot allocation/mapping/bounds, port_gone reclamation across slot reuse, host
// EXC_CORPSE_NOTIFY backtrace handler detection, and mach_exception_raise_backtrace delivery +
// IKOT_KCDATA port teardown.
//   scripts/test-host.sh
#include <pthread.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/commpage.h"
#include "../../kernel/ipc.h"
#include "../../kernel/kcdata.h"
#include "../../kernel/loader.h"
#include "../../kernel/memobj.h"
#include "../../kernel/mig.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"
#include "../../kernel/vm.h"

namespace idroid {
uint32_t g_log_mask = 0;
char g_exe_path[256] = "/usr/local/bin/kcdatatest";
bool thread_ending() { return false; }
bool guest_signal_has_pending(ThreadHost*) { return false; }
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
  abort();
}
extern "C" int idroid_guest_write(void* dst, const void* src, size_t n) {
  memcpy(dst, src, n);
  return 0;
}
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(t, attr, fn, arg);
}
namespace commpage {
uint64_t absolute_time() { return 0; }
}
namespace loader {
uint32_t g_platform = 2;
SharedCache g_cache{};
}  // namespace loader
namespace memobj {
void note_region(uint64_t, uint64_t) {}
void port_gone(uint64_t) {}
void task_gone(int) {}
}  // namespace memobj
namespace vm {
int map_anon(uint64_t* addr, uint64_t size, uint64_t, uint32_t, int) {
  void* p = calloc(1, size ? size : 1);
  if (!p) return 12;
  *addr = reinterpret_cast<uint64_t>(p);
  return 0;
}
int deallocate(uint64_t addr, uint64_t) {
  free(reinterpret_cast<void*>(addr));
  return 0;
}
}  // namespace vm
namespace proc {
Cred g_cred{};
Cred& cred() { return g_cred; }
int32_t asid() { return 100000; }
int self_pid() { return 100; }
int ppid_of(int) { return 1; }
bool dyld_info_of_pid(int, uint64_t*, uint64_t*) { return false; }
}  // namespace proc
namespace trap {
int32_t audit_auid_of(int32_t) { return -1; }
uint32_t received_persona(uint32_t sent) { return sent; }
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (n) memcpy(dst, reinterpret_cast<const void*>(src), n);
  return true;
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (n) memcpy(reinterpret_cast<void*>(dst), src, n);
  return true;
}
}  // namespace trap
namespace gpu {
void event_port_gone(uint64_t) {}
}
namespace fileport {
void collect() {}
void port_gone(uint64_t) {}
}
namespace iosurface {
void port_gone(uint32_t) {}
}
namespace mig {
bool parse(Request&) { return false; }
uint64_t serve(trap::Ctx&, Kobj, const Request&, uint8_t*, uint32_t, uint32_t* out_size,
               uint64_t* reply_notifier) {
  *out_size = 0;
  *reply_notifier = 0;
  return 0;
}
}  // namespace mig
}  // namespace idroid

using namespace idroid;

static int failures;

#define CHECK(cond, msg)                                      \
  do {                                                        \
    if (!(cond)) {                                            \
      fprintf(stderr, "FAIL line %d: %s\n", __LINE__, (msg)); \
      ++failures;                                             \
    }                                                         \
  } while (0)

int main() {
  shm::init();
  ipc::init(1);
  kcdata::init();

  // 1. Validation of create() and map_into_self().
  uint8_t sample[64];
  for (size_t i = 0; i < sizeof sample; ++i) sample[i] = static_cast<uint8_t>(0xa0 + i);
  CHECK(kcdata::create(nullptr, 16) == 0, "create(nullptr) must fail");
  CHECK(kcdata::create(sample, 0) == 0, "create(size=0) must fail");
  CHECK(kcdata::create(sample, 128u << 10) == 0, "create(oversize) must fail");

  uint64_t slot = kcdata::create(sample, sizeof sample);
  CHECK(slot != 0, "create valid buffer");

  uint64_t mapped = 0, msize = 0;
  CHECK(kcdata::map_into_self(0, &mapped, &msize) == 4, "map slot 0 returns KERN_INVALID_ARGUMENT");
  CHECK(kcdata::map_into_self(slot, &mapped, &msize) == 0, "map valid slot succeeds");
  CHECK(mapped != 0 && msize == sizeof sample, "mapped address and size match");
  if (mapped) {
    CHECK(memcmp(reinterpret_cast<void*>(mapped), sample, sizeof sample) == 0, "mapped bytes match");
    // ReportCrashService mutates its mapped buffer in place; verify it is writable.
    reinterpret_cast<uint8_t*>(mapped)[0] ^= 0xff;
    vm::deallocate(mapped, vm::round_up(msize));
  }

  // Releasing via port_gone frees the slot and prevents further mapping.
  kcdata::port_gone(slot);
  CHECK(kcdata::map_into_self(slot, &mapped, &msize) == 4, "mapped freed slot fails");

  // 2. Generation-tagged handle rejects ABA reuse after same-sized slot recycling.
  uint8_t sample_a[64], sample_b[64];
  memset(sample_a, 0x11, sizeof sample_a);
  memset(sample_b, 0x22, sizeof sample_b);
  const uint64_t old_handle = kcdata::create(sample_a, sizeof sample_a);
  CHECK(old_handle != 0, "create initial slot for ABA test");
  kcdata::port_gone(old_handle);
  const uint64_t new_handle = kcdata::create(sample_b, sizeof sample_b);
  CHECK(new_handle != 0 && new_handle != old_handle, "reused slot gets distinct generation handle");
  CHECK((new_handle & 0xffffffffu) == (old_handle & 0xffffffffu), "same underlying slot index reused");
  CHECK(kcdata::map_into_self(old_handle, &mapped, &msize) == 4,
        "stale generation handle rejected after same-sized reuse");
  // Stale port_gone must not reclaim the live replacement slot.
  kcdata::port_gone(old_handle);
  CHECK(kcdata::map_into_self(new_handle, &mapped, &msize) == 0,
        "live replacement slot unaffected by stale port_gone");
  if (mapped) {
    CHECK(memcmp(reinterpret_cast<void*>(mapped), sample_b, sizeof sample_b) == 0,
          "replacement slot returns new buffer bytes");
    vm::deallocate(mapped, vm::round_up(msize));
  }
  kcdata::port_gone(new_handle);

  // 3. Slot reuse across more than kMaxSlots (32) allocations.
  for (int i = 0; i < 40; ++i) {
    uint64_t s = kcdata::create(sample, sizeof sample);
    CHECK(s != 0, "slot reuse allocation succeeds");
    kcdata::port_gone(s);
  }

  // 4. Host EXC_CORPSE_NOTIFY backtrace handler registration and delivery.
  CHECK(!ipc::has_corpse_backtrace_handler(), "no corpse handler registered initially");

  const uint32_t exc_port = ipc::port_allocate(1 /*MACH_PORT_RIGHT_RECEIVE*/);
  CHECK(exc_port != 0, "allocate exception receive port");
  CHECK(ipc::port_insert_right(exc_port, exc_port, 20 /*MACH_MSG_TYPE_MAKE_SEND*/) == 0,
        "make send right");

  // Registering without MACH_EXCEPTION_BACKTRACE_PREFERRED (0x20000000) does not enable delivery.
  constexpr uint32_t kMaskCorpse = 1u << 13;
  constexpr uint32_t kExcCodes = 0x80000000u;
  constexpr uint32_t kBacktracePreferred = 0x20000000u;
  constexpr uint32_t kBehaviorDefault = 1u;
  CHECK(ipc::exception_ports_set(ipc::ExcTarget::kHost, 0, -1, kMaskCorpse, exc_port,
                                 static_cast<int32_t>(kBehaviorDefault | kExcCodes), 6) == 0,
        "register plain host corpse handler");
  CHECK(!ipc::has_corpse_backtrace_handler(), "plain handler is not backtrace-preferred");

  // Registering with MACH_EXCEPTION_BACKTRACE_PREFERRED enables lightweight corpse delivery.
  CHECK(ipc::exception_ports_set(
            ipc::ExcTarget::kHost, 0, -1, kMaskCorpse, exc_port,
            static_cast<int32_t>(kBehaviorDefault | kExcCodes | kBacktracePreferred), 6) == 0,
        "register backtrace-preferred host corpse handler");
  CHECK(ipc::has_corpse_backtrace_handler(), "backtrace-preferred handler detected");

  uint64_t delivered_slot = kcdata::create(sample, sizeof sample);
  CHECK(delivered_slot != 0, "create slot for delivery");
  const int64_t want_code0 = (int64_t{11} << 24) | (int64_t{1} << 20) | 1;
  const int64_t want_code1 = 0xdeadbeef00ll;
  CHECK(ipc::deliver_corpse_backtrace(delivered_slot, want_code0, want_code1),
        "deliver_corpse_backtrace succeeds");

  // Receive the queued mach_exception_raise_backtrace message (msgh_id = 2409).
  alignas(8) uint8_t msg[256] = {};
  uint32_t out_size = 0;
  const uint64_t rcv_kr =
      ipc::receive_into(exc_port, 0, reinterpret_cast<uint64_t>(msg), sizeof msg, &out_size);
  CHECK(rcv_kr == 0, "receive corpse backtrace message");

  uint32_t msgh_bits = 0, msgh_id = 0, desc_cnt = 0, kc_port_name = 0;
  int32_t exc_type = 0;
  uint32_t code_cnt = 0;
  int64_t got_code0 = 0, got_code1 = 0;
  memcpy(&msgh_bits, msg + 0, 4);
  memcpy(&msgh_id, msg + 20, 4);
  memcpy(&desc_cnt, msg + 24, 4);
  memcpy(&kc_port_name, msg + 28, 4);
  // Complex header (24) + body_cnt (4) + 1 port descriptor (12) = 40; NDR (8) -> exc at 48.
  memcpy(&exc_type, msg + 48, 4);
  memcpy(&code_cnt, msg + 52, 4);
  memcpy(&got_code0, msg + 56, 8);
  memcpy(&got_code1, msg + 64, 8);
  CHECK((msgh_bits & 0x80000000u) != 0, "message has MACH_MSGH_BITS_COMPLEX");
  CHECK(msgh_id == 2409, "msgh_id == 2409 (mach_exception_raise_backtrace)");
  CHECK(desc_cnt == 1, "one port descriptor");
  CHECK(kc_port_name != 0, "kcdata port name materialized in receiver");
  CHECK(exc_type == 13, "exception == EXC_CORPSE_NOTIFY (13)");
  CHECK(code_cnt == 2 && got_code0 == want_code0 && got_code1 == want_code1,
        "exception codes match");

  uint64_t kdata = 0;
  const mig::Kobj kobj = ipc::kobject_of(kc_port_name, &kdata);
  CHECK(kobj == mig::Kobj::kKcdata && kdata == delivered_slot,
        "port is Kobj::kKcdata for delivered_slot");

  // Mapping via the received kdata handle succeeds while send right is alive.
  mapped = 0;
  msize = 0;
  CHECK(kcdata::map_into_self(kdata, &mapped, &msize) == 0, "map received kcdata slot");
  if (mapped) vm::deallocate(mapped, vm::round_up(msize));

  // Dropping the last send right to the IKOT_KCDATA port must invoke kcdata::port_gone().
  CHECK(ipc::port_deallocate(kc_port_name) == 0, "deallocate kcdata port send right");
  CHECK(kcdata::map_into_self(delivered_slot, &mapped, &msize) == 4,
        "kcdata slot reclaimed on port teardown");

  // 5. End-to-end kcdata::report_crash() encoding for unmapped SIGSEGV and protection SIGBUS.
  auto check_report_crash = [&](int32_t dsig, int64_t subcode, int64_t fault_addr) {
    kcdata::CrashInfo ci{};
    ci.darwin_sig = dsig;
    ci.exc_type = 1;  // EXC_BAD_ACCESS
    ci.code0 = subcode;
    ci.code1 = fault_addr;
    ci.fault_addr = static_cast<uint64_t>(fault_addr);
    ci.pc = 0x100004000ull;
    ci.thread_id = 4242;
    CHECK(kcdata::report_crash(ci), "report_crash delivers lightweight corpse");

    alignas(8) uint8_t rmsg[256] = {};
    uint32_t rsize = 0;
    CHECK(ipc::receive_into(exc_port, 0, reinterpret_cast<uint64_t>(rmsg), sizeof rmsg, &rsize) == 0,
          "receive report_crash message");
    uint32_t pname = 0;
    int64_t rc0 = 0, rc1 = 0;
    memcpy(&pname, rmsg + 28, 4);
    memcpy(&rc0, rmsg + 56, 8);
    memcpy(&rc1, rmsg + 64, 8);
    const int64_t expect_c0 = (static_cast<int64_t>(dsig) << 24) | (int64_t{1} << 20) | subcode;
    CHECK(rc0 == expect_c0 && rc1 == fault_addr, "report_crash EXC_CRASH wire codes match");

    uint64_t handle = 0;
    CHECK(ipc::kobject_of(pname, &handle) == mig::Kobj::kKcdata && handle != 0,
          "report_crash delivers IKOT_KCDATA port");
    uint64_t buf_addr = 0, buf_size = 0;
    CHECK(kcdata::map_into_self(handle, &buf_addr, &buf_size) == 0 && buf_size >= 32,
          "map report_crash kcdata buffer");
    if (buf_addr) {
      // Verify KCDATA_BUFFER_BEGIN_BTINFO magic and KCDATA_TYPE_BUFFER_END terminator, plus codes item.
      const uint8_t* p = reinterpret_cast<const uint8_t*>(buf_addr);
      uint32_t magic = 0;
      memcpy(&magic, p, 4);
      CHECK(magic == 0x46414E47u, "kcdata begins with KCDATA_BUFFER_BEGIN_BTINFO");
      bool saw_codes = false, saw_end = false;
      for (uint64_t off = 0; off + 16 <= buf_size;) {
        uint32_t itype = 0, isize = 0;
        memcpy(&itype, p + off, 4);
        memcpy(&isize, p + off + 4, 4);
        if (itype == 0xA09u && isize >= 16 && off + 32 <= buf_size) {
          int64_t kc_codes[2] = {};
          memcpy(kc_codes, p + off + 16, 16);
          CHECK(kc_codes[0] == expect_c0 && kc_codes[1] == fault_addr,
                "TASK_BTINFO_EXCEPTION_CODES matches EXC_CRASH encoding");
          saw_codes = true;
        }
        if (itype == 0xF19158EDu) {
          saw_end = true;
          break;
        }
        off += 16 + isize;
      }
      CHECK(saw_codes && saw_end, "kcdata contains exception codes and BUFFER_END");
      vm::deallocate(buf_addr, vm::round_up(buf_size));
    }
    CHECK(ipc::port_deallocate(pname) == 0, "release report_crash kcdata port");
  };
  check_report_crash(11 /*SIGSEGV*/, 1 /*KERN_INVALID_ADDRESS*/, 0xdeadbeef00ll);
  check_report_crash(10 /*SIGBUS*/, 2 /*KERN_PROTECTION_FAILURE*/, 0x100008000ll);

  // 6. Backtrace collection preserves caller LR when PC is null (or PAC-tagged null)
  //    and FP is null, misaligned, or unmapped, while avoiding bogus 0x0 or duplicate frames.
  auto check_backtrace = [&](const char* label, uint64_t pc, uint64_t lr, uint64_t fp,
                             const uint64_t* want, uint32_t want_count) {
    kcdata::CrashInfo ci{};
    ci.darwin_sig = 11;  // SIGSEGV
    ci.exc_type = 1;     // EXC_BAD_ACCESS
    ci.code0 = 1;
    ci.code1 = static_cast<int64_t>(pc);
    ci.fault_addr = pc;
    ci.pc = pc;
    ci.lr = lr;
    ci.fp = fp;
    ci.thread_id = 4243;
    CHECK(kcdata::report_crash(ci), label);

    alignas(8) uint8_t rmsg[256] = {};
    uint32_t rsize = 0;
    CHECK(ipc::receive_into(exc_port, 0, reinterpret_cast<uint64_t>(rmsg), sizeof rmsg, &rsize) == 0,
          "receive backtrace report_crash message");
    uint32_t pname = 0;
    memcpy(&pname, rmsg + 28, 4);
    uint64_t handle = 0;
    CHECK(ipc::kobject_of(pname, &handle) == mig::Kobj::kKcdata && handle != 0,
          "backtrace report_crash delivers IKOT_KCDATA port");
    uint64_t buf_addr = 0, buf_size = 0;
    CHECK(kcdata::map_into_self(handle, &buf_addr, &buf_size) == 0 && buf_size >= 32,
          "map backtrace kcdata buffer");
    if (buf_addr) {
      const uint8_t* p = reinterpret_cast<const uint8_t*>(buf_addr);
      uint32_t got_count = 0;
      uint64_t got_frames[8] = {};
      bool saw_bt = false;
      for (uint64_t off = 0; off + 16 <= buf_size;) {
        uint32_t itype = 0, isize = 0;
        uint64_t iflags = 0;
        memcpy(&itype, p + off, 4);
        memcpy(&isize, p + off + 4, 4);
        memcpy(&iflags, p + off + 8, 8);
        if ((itype & ~0xfu) == 0x20u && (iflags >> 32) == 0xA25u) {
          got_count = static_cast<uint32_t>(iflags & 0xffffffffu);
          if (got_count <= 8 && off + 16 + static_cast<uint64_t>(got_count) * 8 <= buf_size) {
            memcpy(got_frames, p + off + 16, static_cast<size_t>(got_count) * 8);
          }
          saw_bt = true;
        }
        if (itype == 0xF19158EDu) break;
        off += 16 + isize;
      }
      bool ok = (want_count == 0 ? !saw_bt : saw_bt) && got_count == want_count;
      for (uint32_t i = 0; ok && i < want_count; ++i) {
        if (got_frames[i] != want[i]) ok = false;
      }
      if (!ok) {
        fprintf(stderr, "  case '%s': got_count=%u want_count=%u got[0]=%#llx got[1]=%#llx\n",
                label, got_count, want_count,
                static_cast<unsigned long long>(got_frames[0]),
                static_cast<unsigned long long>(got_frames[1]));
      }
      CHECK(ok, label);
      vm::deallocate(buf_addr, vm::round_up(buf_size));
    }
    CHECK(ipc::port_deallocate(pname) == 0, "release backtrace kcdata port");
  };
  const uint64_t lr_only[] = {0x100004200ull};
  const uint64_t pc_and_lr[] = {0x100004100ull, 0x100004200ull};
  const uint64_t pc_only[] = {0x100004100ull};
  check_backtrace("null pc + null fp preserves lr", 0, 0x100004200ull, 0, lr_only, 1);
  check_backtrace("pac-tagged null pc + null fp omits 0x0 and preserves lr",
                  0x8000000000000000ull, 0x100004200ull, 0, lr_only, 1);
  check_backtrace("null pc + misaligned fp preserves lr", 0, 0x100004200ull, 0x100004003ull, lr_only, 1);
  check_backtrace("null pc + unmapped fp preserves lr", 0, 0x100004200ull, 0x100008000ull, lr_only, 1);
  check_backtrace("pac-tagged lr stripped on null pc", 0, 0x0012000100004200ull, 0, lr_only, 1);
  check_backtrace("valid pc + null fp keeps pc and lr", 0x100004100ull, 0x100004200ull, 0, pc_and_lr, 2);
  check_backtrace("valid pc equal to lr is not duplicated", 0x100004100ull, 0x100004100ull, 0, pc_only, 1);

  if (failures) {
    fprintf(stderr, "kcdatatest: %d failure(s)\n", failures);
    return 1;
  }
  printf("kcdatatest: all checks passed\n");
  return 0;
}
