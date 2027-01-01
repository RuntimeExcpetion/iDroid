// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of M_task_for_pid (kernel/mach.cpp, kernel/ipc.cpp): a task port acts as the task,
// so it is the task's own to take, and another task's only for the superuser. A task slot is
// used again by the next process, so a port named for a pid that is not the slot's process is
// no port at all.
//   scripts/test-host.sh
#include <pthread.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/ipc.h"
#include "../../kernel/threads.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"
#include "../../kernel/gen/trap_names.inc"

namespace idroid {
// main.cpp's, which the link does not compile.
char g_exe_path[1024];
bool g_carplay = false;
uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}
}  // namespace idroid

namespace idroid {
static int32_t g_self_pid = 0, g_other_pid = 0;
static int g_self_task = -1, g_other_task = -1;
namespace proc {
// Who is asking, and which task a pid belongs to: the two things mach.cpp's gate reads.
Cred g_cred{};
Cred& cred() { return g_cred; }
int32_t task_of_pid(int32_t pid) {
  if (pid == g_self_pid) return g_self_task;
  if (pid == g_other_pid) return g_other_task;
  return -1;
}
}  // namespace proc
namespace trap {
// The guest's memory as the kernel reaches it: the arena below is really mapped at the address
// the guest asked about, the way tests/host/msgtest.cpp does it.
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (!n) return true;
  if (!vm::range_in_guest(src, n)) return false;
  iovec local{dst, n}, remote{reinterpret_cast<void*>(src), n};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (!n) return true;
  if (!vm::range_in_guest(dst, n)) return false;
  iovec local{const_cast<void*>(src), n}, remote{reinterpret_cast<void*>(dst), n};
  return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
}  // namespace trap
}  // namespace idroid


// What kernel/ipc.cpp reaches in the rest of ikernel, as tests/host/msgtest.cpp stands in for it.
namespace idroid {
static thread_local bool g_ending;
bool thread_ending() { return g_ending; }
bool guest_signal_has_pending(ThreadHost*) { return false; }
int g_guest_write_fail_after = -1;
extern "C" int idroid_guest_write(void* dst, const void* src, size_t n) {
  if (g_guest_write_fail_after == 0) return -1;
  if (g_guest_write_fail_after > 0) --g_guest_write_fail_after;
  memcpy(dst, src, n);
  return 0;
}
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(t, attr, fn, arg);
}
namespace commpage {
uint64_t absolute_time() { return 0; }
int wait_until(uint64_t) { return 0; }
}
namespace gpu {
void event_port_gone(uint64_t) {}
bool is_watched_writable(uint64_t, uint64_t) { return false; }
void on_protect(uint64_t, uint64_t, int) {}
void on_unmap(uint64_t, uint64_t) {}
bool prepare_write(uint64_t, uint64_t) { return false; }
}
namespace fileport { void port_gone(uint64_t) {} }
namespace identity {
uint64_t get() { return 0; }
uint64_t ios() { return 0; }
uint64_t mac() { return 0; }
}
}

// What kernel/ipc.cpp and kernel/mach.cpp reach in the rest of ikernel, as
// tests/host/msgtest.cpp stands in for it: this test links them with shm.cpp and mig.cpp only.
namespace idroid {
struct LiveThread;
ThreadHost* self_thread() { return nullptr; }
uint32_t live_threads(LiveThread*, uint32_t) { return 0; }
uint32_t thread_suspend_port(uint32_t) { return 0; }
uint32_t thread_resume_port(uint32_t) { return 0; }
uint32_t thread_terminate_port(uint32_t) { return 0; }
int thread_get_state_port(uint32_t, uint32_t, uint32_t*, uint32_t*) { return 0; }
int thread_info_port(uint32_t, int32_t, uint32_t*, uint32_t*) { return 0; }
bool thread_with_port_key(uint32_t, void (*)(ThreadHost*, uint64_t, void*), void*) { return false; }
namespace threads {
bool qos_nice_apply_policy(uint32_t, qos_nice::PolicyAction) { return false; }
int spawn_state(const GuestState&, uint32_t) { return 0; }
}
namespace path { const char* shm_dir() { return "/tmp"; } }
namespace iosurface { void port_gone(uint32_t) {} }
namespace isa_compat {
void forget(uint64_t, uint64_t) {}
void note_copy(uint64_t, uint64_t, uint64_t) {}
}
namespace kcdata { int map_into_self(uint64_t, uint64_t*, uint64_t*) { return -1; } }
namespace iokit {
int serve(mig::Kobj, const mig::Request&, mig::ReplySpec&) { return -1; }
int user_client_trap(const uint64_t*) { return -1; }
}
namespace trap {
int32_t audit_auid_of(int32_t) { return -1; }
AuditIdentity audit_identity_of_pid(int32_t) { return {}; }
bool entitlement(const char*, const char*, char*, size_t) { return false; }
const char* mach_name(int) { return "?"; }
uint32_t received_persona(uint32_t sent) { return sent; }
void task_counters(int, uint8_t (&)[96], bool) {}
}
namespace proc {
int32_t asid() { return 0; }
bool cred_of_pid(int, Cred*) { return false; }
bool dyld_info_of_pid(int, uint64_t*, uint64_t*) { return false; }
bool host_mem_available_bytes(uint64_t*) { return false; }
int32_t host_pid_of(int32_t) { return -1; }
int host_pids(int*, int) { return 0; }
bool image_of(int, char*, size_t, ExecImage*) { return false; }
MemoryPressure memory_pressure() { return {}; }
uint32_t persona_of_pid(int32_t) { return 0; }
int32_t self_pid() { return 0; }
bool set_task_role_of_pid(int32_t, int) { return false; }
bool set_task_suppression_of_pid(int32_t, const TaskSuppressionPolicy&) { return false; }
bool task_role_of_pid(int32_t, int*) { return false; }
bool task_suppression_of_pid(int32_t, TaskSuppressionPolicy*) { return false; }
int task_suspend_resume(int, bool) { return 0; }
}
}
extern "C" uint64_t idroid_guest_load_acq(const void* p) { uint64_t v; memcpy(&v, p, sizeof v); return v; }
extern "C" void idroid_guest_store_rel(void* p, uint64_t v) { memcpy(p, &v, sizeof v); }

using namespace idroid;
using namespace idroid::trap;

// mach's two answers (kernel/mach.cpp).
static constexpr uint64_t KERN_SUCCESS = 0, KERN_FAILURE = 5;

static int failures;
static void check(bool ok, const char* what) {
  if (!ok) { fprintf(stderr, "FAIL %s\n", what); ++failures; }
  else { printf("ok %s\n", what); }
}

// Guest memory for the out-parameter, the way tests/host/msgtest.cpp finds it.
static uint64_t guest_word() {
  const uint64_t hints[] = {vm::kGuestLo, 0x200000000ull, 0x300000000ull};
  for (uint64_t hint : hints) {
    void* p = mmap(reinterpret_cast<void*>(hint), 4096, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) continue;
    if (vm::range_in_guest(reinterpret_cast<uint64_t>(p), 4096)) return reinterpret_cast<uint64_t>(p);
    munmap(p, 4096);
  }
  return 0;
}

// What M_task_for_pid answered, and the name it wrote.
static uint64_t task_for_pid(uint32_t pid, uint32_t* name) {
  const uint64_t out = guest_word();
  if (!out) { *name = 0xdeadbeefu; return ~uint64_t{0}; }
  // The trap writes the name into this word, so it starts at a value no port has: a denial that
  // returns without writing is then visible, instead of reading a page that was already zero.
  *reinterpret_cast<uint32_t*>(out) = 0xffffffffu;
  uint64_t a[3] = {0, pid, out};
  Ctx c{nullptr, nullptr};
  const uint64_t kr = mach(c, gen::M_task_for_pid, a);
  *name = *reinterpret_cast<uint32_t*>(out);
  return kr;
}

int main() {
  shm::init();
  g_self_pid = static_cast<int32_t>(getpid());
  ipc::init(g_self_pid);
  g_self_task = ipc::current_task();
  check(g_self_task >= 0, "the test process has a task of its own");

  g_other_pid = g_self_pid + 1000;
  g_other_task = ipc::task_create_for_spawn(g_other_pid, g_self_task);
  check(g_other_task >= 0, "a second process's task exists");

  uint32_t name = 0;
  proc::g_cred.euid = 501;

  uint64_t kr = task_for_pid(static_cast<uint32_t>(g_self_pid), &name);
  check(kr == KERN_SUCCESS && name != 0 && name != 0xffffffffu,
        "a process takes its own task port");

  kr = task_for_pid(static_cast<uint32_t>(g_other_pid), &name);
  check(kr == KERN_FAILURE && name == 0,
        "another process's task port is refused to an ordinary user");

  proc::g_cred.euid = 0;
  kr = task_for_pid(static_cast<uint32_t>(g_other_pid), &name);
  check(kr == KERN_SUCCESS && name != 0 && name != 0xffffffffu,
        "the superuser takes another process's task port");

  proc::g_cred.euid = 501;
  check(ipc::task_port_name(g_other_task, g_self_pid) == 0,
        "a task port is not named for a pid the slot does not hold");
  check(ipc::task_port_name(g_other_task, -1) == 0,
        "a task port is not named without a pid");

  if (failures) { fprintf(stderr, "%d taskport checks failed\n", failures); return 1; }
  printf("all taskport checks passed\n");
  return 0;
}
