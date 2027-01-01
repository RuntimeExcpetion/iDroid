// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once
#include <atomic>
#include <cstdint>
#include <poll.h>
#include <pthread.h>
#include <ucontext.h>

namespace idroid {

// Darwin arm64 siginfo_t, bsd/sys/signal.h. Shared by signal delivery and waitid.
struct DarwinSigInfo {
  int32_t signo;
  int32_t err;
  int32_t code;
  int32_t pid;
  uint32_t uid;
  int32_t status;
  uint64_t addr;
  uint64_t value;
  int64_t band;
  uint64_t pad[7];
};
static_assert(sizeof(DarwinSigInfo) == 104);

// At the base of every guest thread's 256 KiB-aligned alternate signal stack.
// [base, base + kAltStackOffset) sits below sigaltstack so signals can never overwrite
// the fast-svc scratch/context area even during the stack switch back to guest code.
struct ThreadHost {
  static constexpr uint64_t kMagic = 0x524f4944;  // "DIOR"
  static constexpr uint64_t kStackSize = 0x40000;
  static constexpr uint64_t kAltStackOffset = 0x2000;
  uint64_t magic;       // +0
  uint64_t host_x18;    // +8
  uint64_t tsd;         // +16: guest thread pointer (TPIDRRO_EL0 as the guest sees it)
  uint32_t thread_port; // +24
  uint32_t reply_port;  // +28
  uint64_t guest_tid;   // +32
  int32_t host_tid;     // +40
  int32_t in_handler;   // +44
  uint64_t host_tpidr;  // +48: bionic's TLS (entry.S)
  ucontext_t* in_call;  // +56: the guest's registers while the thread is in a system call, else null
  uint64_t tmp_x15;     // +64: fast-svc scratch for guest x15 (entry.S / trampoline)
  uint64_t tmp_x16;     // +72: fast-svc scratch for guest x16 (entry.S / trampoline)
  uint32_t pending_sigs;   // +80: per-thread pending Darwin signals (checked in entry.S)
  uint32_t guest_sigmask;  // +84: per-thread blocked Darwin signals (checked in entry.S)
  int32_t suspend_count;   // +88: the guest's thread_suspends and ikernel's holds (checked in entry.S)
  uint32_t traps;          // +92: how many it has made (trap.cpp: when to look at the quiescent counter)
  alignas(16) uint64_t fast_q[64];  // +96: saved guest q0..q31 (512 bytes)
  alignas(16) ucontext_t fast_uc;   // +608: guest register frame for userspace fast svc
  // Mach thread_suspend completion state from another thread of the process: whether the
  // thread stands still for suspends, with the guest registers it stands with. Futex words.
  int32_t stopped;
  ucontext_t* stopped_uc;
  int32_t call_state;  // 1 in a system call, 2 once a suspender took the call's registers
  // Per-thread guest POSIX signal state (Darwin 32-bit signal masks, bit dsig-1).
  uint32_t sigsuspend_restore_mask;
  uint32_t sigsuspend_temp_mask;
  uint8_t has_sigsuspend_restore;
  uint8_t on_altstack;
  uint8_t _sig_pad[2];
  uint64_t altstack_sp;
  uint64_t altstack_size;
  int32_t altstack_flags;
  uint8_t can_restart;
  uint8_t _altstack_pad[3];
  uint64_t restart_pc;
  uint64_t restart_x0;
  uint64_t restart_x16;
  uint64_t restart_pstate;
  // Stable IPC key of this thread's kThread port (restores send rights without leaking ports).
  uint64_t thread_port_key;
  // The FP/SIMD status and control registers at the last fast svc: entry.S saves them beside
  // fast_q, and thread_get_state reads both for flavor 17 (ARM_NEON_STATE64).
  uint32_t fast_fpsr;
  uint32_t fast_fpcr;
  // Mach thread_terminate: 1 asked (the thread ends where a suspended one would stand, unless
  // the caller takes it back), 2 the thread is ending. A futex word.
  int32_t terminating;
  // Started for a pthread (bsdthread_create, or a workqueue thread): XNU's thread_terminate
  // refuses it (KERN_DENIED). A thread of no pthread (thread_create_running's) and the main
  // thread can be ended.
  int32_t pthread_made;
  // Published during interruptible kernel futex waits (location wait and blocked Mach sends)
  // so signal delivery winning the race before FUTEX_WAIT invalidates the expected sequence.
  std::atomic<uint32_t>* location_wait;
  // Per-thread QoS / Mach policy state (qos_nice.h) and cached host nice delta.
  uint32_t qos_policy_state;
  int32_t nice_delta;
  int32_t nice_lock;
  // What the shared cache's reads of TPIDR_EL0 get: the thread's CPU and cluster
  // (cpu_topo.h cpu_register, loader.cpp patch_shared_cache_fast_svc).
  uint64_t cpu_register;
  // Held at PTHREAD_START_SUSPENDED before entering guest code (allows thread_set_mach_voucher).
  // startup_lock serializes the unstarted -> started transition with peer thread_set_mach_voucher.
  int32_t startup_lock;
  int32_t unstarted;
  // Per-thread POSIX cancellation flags (XNU bsd/sys/user.h uthread.uu_flag:
  // UT_NOTCANCELPT, UT_CANCEL, UT_CANCELED, UT_CANCELDISABLE). Atomic accesses.
  uint32_t cancel_flags;
  // How many of suspend_count are ikernel's own holds (thread_get_state, thread_terminate, exec);
  // the others are the guest's thread_suspends. Under RetiredHold.
  int32_t suspend_holds;
};
static_assert(__builtin_offsetof(ThreadHost, host_x18) == 8);
static_assert(__builtin_offsetof(ThreadHost, host_tpidr) == 48);
static_assert(__builtin_offsetof(ThreadHost, tmp_x15) == 64);
static_assert(__builtin_offsetof(ThreadHost, tmp_x16) == 72);
static_assert(__builtin_offsetof(ThreadHost, pending_sigs) == 80);
static_assert(__builtin_offsetof(ThreadHost, guest_sigmask) == 84);
static_assert(__builtin_offsetof(ThreadHost, suspend_count) == 88);
static_assert(__builtin_offsetof(ThreadHost, fast_q) == 96);
static_assert(__builtin_offsetof(ThreadHost, fast_uc) == 608);
static_assert(__builtin_offsetof(ThreadHost, fast_fpsr) == 5264);
static_assert(__builtin_offsetof(ucontext_t, uc_mcontext) == 176);
static_assert(__builtin_offsetof(mcontext_t, regs) == 8);
static_assert(__builtin_offsetof(mcontext_t, sp) == 256);
static_assert(__builtin_offsetof(mcontext_t, pc) == 264);
static_assert(__builtin_offsetof(mcontext_t, pstate) == 272);
static_assert(sizeof(ThreadHost) <= ThreadHost::kAltStackOffset);

// Sets up the calling host thread to run guest code: alternate stack with its
// ThreadHost, pointer-authentication keys off. Returns the block.
ThreadHost* thread_prepare();
// Whether thread_suspend_port / thread_resume_port can find this thread (the table holds 1024).
bool thread_registered(const ThreadHost* th);
// One live thread as task_threads sees it: copies, so that nothing points into a thread's block
// once the list is returned.
struct LiveThread {
  uint32_t port;  // the name the thread knows its port by
  uint64_t key;   // the stable IPC key of that port
};
// The threads of this process that can run guest code and have a port, at most `max`, for Mach
// task_threads. The caller makes the send rights from the keys; a thread that ended since is
// then simply not found by thread_info and the like.
uint32_t live_threads(LiveThread* out, uint32_t max);
// Whether a thread of this process goes by `port`: by the name it has now, or by the one in its
// TSD, which it has from its start and marks its locks with. The two differ once it has dropped
// the right to its own port and asked for it again (thread_self_trap).
bool live_thread_named(uint32_t port);
// The calling thread is about to end (pthread_exit follows): its block may be reused once
// it is gone.
void thread_retire();
void threads_retired_reset();  // in a forked child
ThreadHost* current_thread();  // valid inside the signal handler
ThreadHost* self_thread();     // valid on any host thread after thread_prepare
// Invokes `fn` on the live thread of this task named by `port` (holding retired-thread
// teardown while looking up a peer so its ThreadHost and host_tid stay live).
bool thread_with_port(uint32_t port, void (*fn)(ThreadHost* th, void* ctx), void* ctx);
// Same as thread_with_port, also passing the validated stable kThread port key.
bool thread_with_port_key(uint32_t port, void (*fn)(ThreadHost* th, uint64_t key, void* ctx), void* ctx);
// Invokes `fn` on every live thread of this task, none of which can go meanwhile.
void each_live_thread(void (*fn)(ThreadHost* th));
// Serializes leaving PTHREAD_START_SUSPENDED hold with peer thread_set_mach_voucher.
void thread_mark_started(ThreadHost* th);
// Marks a newly created thread as standing in a kernel startup call with its initial
// guest register frame (`th->fast_uc`) until it enters guest code, so peer thread_suspend
// and thread_get_state never time out while the thread waits in host startup paths.
void thread_startup_enter(ThreadHost* th);
void thread_startup_leave(ThreadHost* th);

// kill -PWR PID from outside: every thread of the process logs where its guest code is
// (the program counter and the frames' return addresses; in a system call, the call's).
// For a system that has stopped doing something: what each thread waits in.
inline constexpr int kDumpSignal = 30;  // SIGPWR, which no guest signal maps to

// Mach thread_suspend, thread_resume and thread_get_state on a thread of this process named
// by its thread port (in this process's space), as a garbage collector stops the world with
// them (Boehm GC's darwin_stop_world, in Unity's IL2CPP). KERN_* results. A thread suspended
// in guest code stands still in kSuspendSignal's handler; one in a system call stands with the
// call's guest registers and stops where the call returns to guest code, so it never stops
// inside the kernel holding a lock.
inline constexpr int kSuspendSignal = 63;  // a real-time signal no guest signal maps to
// thread_terminate's: as kSuspendSignal, and without SA_RESTART, so a wait the thread is
// blocked in inside a system call ends (the waits that would take a message or an event look
// at thread_ending() before they do).
inline constexpr int kTerminateSignal = 62;
// __pthread_markcancel's wake: without SA_RESTART, interrupts a target blocked inside a
// cancellation point so its syscall returns EINTR (analogous to XNU's thread_abort_safely).
inline constexpr int kCancelSignal = 61;
int thread_suspend_port(uint32_t port);
int thread_resume_port(uint32_t port);
// Marks the live thread of this task named by `port` for POSIX cancellation and wakes it if
// cancellation is enabled and it is currently inside a cancellation point. Returns false (ESRCH)
// if `port` does not name a live thread of this task.
bool thread_markcancel_port(uint32_t port);
// Mach thread_terminate on a thread of this process. As XNU, the thread's blocked wait is
// interrupted and it ends on its way back to user mode; another thread has stopped (it runs
// no more guest code and takes nothing more) before this returns KERN_SUCCESS, the caller's
// own ends after this call. KERN_TERMINATED if it is ending already, KERN_DENIED for a
// pthread's thread (as XNU), and KERN_FAILURE, with nothing changed, if it did not stop in a
// second (a wait that does not end when interrupted).
int thread_terminate_port(uint32_t port);
// This thread is being ended by thread_terminate: a wait should end without taking anything.
bool thread_ending();
// Safe points in host waits that do not return through call_leave.
void end_if_terminating();
// Request termination of all other guest threads. True once none remain.
bool stop_exec_siblings();
// ARM_THREAD_STATE64 (flavor 6, 68 words) or ARM_THREAD_STATE (1, unified: 70 words) into
// `out` (room for `*count` words); `*count` becomes the words written.
int thread_get_state_port(uint32_t port, uint32_t flavor, uint32_t* out, uint32_t* count);
// Mach thread_info on a thread of this process named by its thread port:
// THREAD_BASIC_INFO (3, 10 words), THREAD_IDENTIFIER_INFO (4, 6 words; leaves *count
// unchanged when >= 6, matching XNU), THREAD_EXTENDED_INFO (5, 28 words), or
// THREAD_SCHED_TIMESHARE_INFO (10, 5 words). `*count` is in/out in 32-bit words.
// User/system CPU times, run_state, suspend_count, thread_id/handle, and pth_name are
// sampled from the host thread; cpu_usage and sleep_time are currently zero placeholders
// and THREAD_EXTENDED_INFO priorities are fixed timeshare defaults (31/31/63).
int thread_info_port(uint32_t port, int32_t flavor, uint32_t* out, uint32_t* count);
void set_dispatchqueue_offset(uint64_t off);
bool try_heal_zero_x18_tsd_fault(ucontext_t* uc, uint64_t faddr, uint64_t tsd);
// True when a synchronous SIGSEGV at a null (or PAC-tagged null) PC came from guest execution
// rather than host code. `from_guest` comes from idroid_signal_entry checking whether the
// interrupted TPIDR_EL0 matched this thread's ThreadHost*.
bool is_guest_null_pc_fault(int sig, int si_code, uint64_t pc, uint64_t fault_addr,
                            const ThreadHost* th, uint64_t sp, uint64_t lr, bool from_guest);
// Where a system call returns to guest code: stops there while the thread is suspended.
void stop_if_suspended(ThreadHost* th, ucontext_t* uc);

// pid_suspend on this process, as RunningBoard freezes an app some seconds after it leaves the
// screen: in the process table (shared memory), since another process sets it. Every guest thread
// stops where it would next enter guest code, on its way out of a system call or as it starts, so
// none stops inside the kernel holding a lock. (One that computes without a system call goes on
// until it makes one.) Null before the process has its table entry.
struct TaskHold {
  int32_t held;
  std::atomic<uint32_t> seq;  // the futex word: bumped when the hold ends
};
// Read by the clock fast path in entry.S, so with a C name.
extern "C" {
inline TaskHold* g_task_hold = nullptr;
}
static_assert(__builtin_offsetof(TaskHold, held) == 0, "entry.S reads held at 0");
inline bool task_held() {
  return g_task_hold && __atomic_load_n(&g_task_hold->held, __ATOMIC_ACQUIRE) != 0;
}
// Waits out the hold; returns early in a thread that thread_terminate is ending.
void wait_task_hold();

// Guest POSIX signal disposition, mask, sigsuspend, sigaltstack, and sigreturn.
int guest_sigaction(int dsig, uint64_t nsa_addr, uint64_t osa_addr);
int guest_sigprocmask(ThreadHost* th, int how, uint64_t set_addr, uint64_t oset_addr);
int guest_sigsuspend(ThreadHost* th, uint32_t dmask);
// __sigwait(set, sig): takes a pending signal of the set at `set_addr`, sleeping until one
// comes, and writes its number to `sig_addr` (kernel/sigwait.h).
int guest_sigwait(ThreadHost* th, uint64_t set_addr, uint64_t sig_addr, bool cancelable = false);
int guest_masked_poll(ThreadHost* th, uint32_t dmask, pollfd* fds, nfds_t count, int timeout);
// Cancelable sleep / poll helpers that block kCancelSignal across the cancellation check and
// atomically unblock it in ppoll so no wake from __pthread_markcancel can be lost before sleep.
bool guest_cancelable_sleep(ThreadHost* th, const struct timespec* ts);
int guest_cancelable_poll(ThreadHost* th, pollfd* fds, nfds_t count, int timeout);
int guest_sigaltstack(ThreadHost* th, uint64_t nss_addr, uint64_t oss_addr);
bool guest_sigreturn(ThreadHost* th, ucontext_t* uc, uint64_t uctx_addr, int infostyle, int* err_out);
bool guest_signal_is_caught(int dsig);
// Whether a signal the process sends itself goes to the host, which holds it while it is blocked
// and otherwise runs its handler or takes its default action, as Darwin does. Not one the process
// ignores, which XNU forgets even where it is blocked (Linux would keep it, and ends a process on
// SIGIO), nor the signals of a fault, SIGEMT and SIGINFO, which ikernel keeps or Linux has not. And
// not one whose default is to stop: the host would stop the other threads wherever they are, also
// with a lock of the shared arena held, for which every other process then waits.
bool guest_signal_for_host(int dsig);
bool guest_signal_has_pending(ThreadHost* th);
// The signals pending for the thread and blocked (sigpending), as a Darwin 32-bit mask.
uint32_t guest_sigpending(ThreadHost* th);
bool guest_sigchld_autoreap();
void guest_signals_set_mask(ThreadHost* th, uint32_t dmask);
void guest_signals_reset_default(uint32_t dmask);
void guest_signals_on_fork(ThreadHost* th);
void guest_signals_on_exec(ThreadHost* th);

// pthread_create for every thread of the kernel's: it starts with kDumpSignal blocked (a
// thread that will run guest code takes it in thread_prepare).
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg);
// The same for a thread that will run guest code, which sets its own niceness (threads.cpp).
int create_guest_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg);

// Installs the signal handlers (process-wide) and the seccomp filter that traps every
// `svc` issued from the guest range (inherited by new threads and forks).
void install_signal_handlers();
// --probe ADDR[:HITS[:REG:OFF[:OFF2]]] (hex address and offsets): log the registers when guest code reaches ADDR (in the programs
// --only names, or all). probes_arm() plants them once the image is mapped.
// Logs the return addresses of the guest frames from the frame record at fp outwards.
void log_guest_frames(uint64_t fp);
// Logs the reasons the process's libraries left for the crash reporter (their __crash_info).
void log_crash_messages();
void probe_add(uint64_t addr, int hits, int reg = -1, int64_t off = 0, int64_t off2 = INT64_MIN);
void probes_arm();
void probes_before_fork();
void probes_after_fork();
void poke_add(uint64_t addr, uint32_t insn);
void probes_enable(bool on);
bool probes_configured();
extern uint32_t g_probe_after;
void probe_tick();  // every trap: arms the probes at the program's 2000th
void install_seccomp();

}  // namespace idroid

// regs: x0..x7, sp, pc, x18
extern "C" void idroid_enter_guest_regs(const uint64_t* regs) __attribute__((noreturn));
// state: arm_thread_state64 (x0..x28, fp, lr, sp, pc, cpsr); x16 carries the branch to pc
extern "C" void idroid_enter_guest_state(const uint64_t* state) __attribute__((noreturn));
// Userspace fast-svc entry jumped to from rewritten svc #0x80 trampolines (entry.S).
extern "C" void idroid_fast_svc_entry();
// Store one word at a checked guest address, returning -1 on SIGSEGV/SIGBUS.
extern "C" int idroid_guest_store32(void* addr, uint32_t value);
// Fault-contained copy into or out of guest memory: returns 0, or -1 when an access faults.
extern "C" int idroid_guest_write(void* dst, const void* src, size_t n);
// Fault-contained 32-bit atomic compare-exchange on aligned guest memory (entry.S).
// Returns 1 on swap, 0 on mismatch (*expected updated), -1 on SIGSEGV/SIGBUS.
extern "C" int idroid_guest_cas32(uint32_t* addr, uint32_t* expected, uint32_t desired);
// Fault-contained load-acquire and store-release (1, 2, 4, or 8 bytes) on guest memory (entry.S).
// Return 0 on success, -1 on SIGSEGV/SIGBUS.
extern "C" int idroid_guest_load_acq(const void* addr, uint64_t* out, unsigned size);
extern "C" int idroid_guest_store_rel(void* addr, uint64_t val, unsigned size);
// Fault-contained compare-exchange of 1, 2, 4 or 8 aligned bytes, and of a pair of 4 or 8 bytes each
// (entry.S). Return 1 on swap, 0 on mismatch (*expected updated), -1 on SIGSEGV/SIGBUS.
extern "C" int idroid_guest_cas(void* addr, uint64_t* expected, uint64_t desired, unsigned size);
extern "C" int idroid_guest_cas_pair(void* addr, uint64_t* expected, const uint64_t* desired, unsigned size);
extern "C" char idroid_guest_word_fault_lo[];
extern "C" char idroid_guest_word_fault_hi[];
extern "C" char idroid_guest_word_recover[];
// Zero-window cancelable Linux syscall helper (entry.S): checks cancel_flags before `svc #0`
// and redirects kCancelSignal in [lo, hi) to idroid_cancel_syscall_eintr (-EINTR).
extern "C" long idroid_cancel_syscall(const uint32_t* cancel_flags, long num,
                                      long a0, long a1, long a2, long a3, long a4, long a5);
extern "C" char idroid_cancel_syscall_lo[];
extern "C" char idroid_cancel_syscall_hi[];
extern "C" char idroid_cancel_syscall_eintr[];
