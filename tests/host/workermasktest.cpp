// SPDX-License-Identifier: GPL-3.0-or-later

// The signal mask of a workqueue thread. XNU starts one with all but the signals of a fault,
// SIGPIPE and SIGPROF blocked and closes them again each time it returns to the kernel, so that a
// program which blocks SIGTERM for a thread of its own in sigwait is not ended by a worker.
#include "../../kernel/threads.cpp"

#include <sys/mman.h>
#include <sys/wait.h>

#include <cstdio>

static std::atomic<int> g_entries{0};
static std::atomic<uint32_t> g_masks[4];

namespace idroid {
static thread_local ThreadHost* t_host;
ThreadHost* thread_prepare() { return t_host = new ThreadHost{}; }
ThreadHost* current_thread() { return t_host; }
void guest_signals_set_mask(ThreadHost* th, uint32_t mask) {
  if (th) th->guest_sigmask = mask;
  sigset_t term;  // the one signal that is sent here
  sigemptyset(&term);
  sigaddset(&term, SIGTERM);
  pthread_sigmask(mask & (1u << 14) ? SIG_BLOCK : SIG_UNBLOCK, &term, nullptr);
}

// What threads.cpp calls besides, with nothing to do here.
unsigned g_log_mask = 0;
void logf(const char*, ...) {}
void fatal(const char*, ...) { abort(); }
int create_guest_thread(pthread_t* t, const pthread_attr_t*, void* (*f)(void*), void* arg) {
  return pthread_create(t, nullptr, f, arg);
}
ThreadHost* self_thread() { return t_host; }
void end_if_terminating() {}
void thread_mark_started(ThreadHost*) {}
void thread_retire() {}
bool thread_registered(const ThreadHost*) { return true; }
void thread_startup_enter(ThreadHost*) {}
void thread_startup_leave(ThreadHost*) {}
void wait_task_hold() {}
namespace ipc {
uint32_t kobject_copyout_send(uint64_t, mig::Kobj) { return 1; }
void kobject_destroy(uint32_t) {}
void kobject_destroy_key(uint64_t) {}
uint64_t kobject_key(uint32_t, mig::Kobj) { return 1; }
uint32_t kobject_port(mig::Kobj, uint64_t) { return 1; }
int port_deallocate(uint32_t) { return 0; }
uint64_t semaphore_signal(uint32_t, bool) { return 0; }
int thread_set_voucher_by_key(uint64_t, uint32_t) { return 0; }
}  // namespace ipc
namespace kevent {
int workloop_collect(uint64_t, uint64_t, int, uint64_t, uint64_t, uint64_t, uint64_t*, bool, uint32_t) { return 0; }
void workloop_rebind_thread(uint64_t, uint32_t, uint32_t) {}
void workq_apply(uint64_t, int) {}
int workq_collect(uint64_t, int, uint64_t, uint64_t, uint64_t, uint64_t*, bool, bool*) { return 0; }
bool workq_pending(bool) { return false; }
}  // namespace kevent
namespace start_order {
bool goes_first() { return false; }
bool goes_last() { return false; }
}
namespace trap {
bool copy_out(uint64_t dst, const void* src, size_t n) { return memcpy(reinterpret_cast<void*>(dst), src, n); }
}  // namespace trap
namespace vm {
int deallocate(uint64_t, uint64_t) { return 0; }
int protect(uint64_t, uint64_t, int) { return 0; }
int map_anon(uint64_t* at, uint64_t size, uint64_t, uint32_t, int) {
  void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  *at = reinterpret_cast<uint64_t>(p);
  return p == MAP_FAILED;
}
}  // namespace vm
}  // namespace idroid
extern "C" void idroid_enter_guest_state(const uint64_t*) { abort(); }

// Where a worker would enter guest code: note its mask, open every signal as a work item may, and
// go back for the next request.
extern "C" void idroid_enter_guest_regs(const uint64_t*) {
  using namespace idroid;
  for (;;) {
    const int n = g_entries.load();
    if (n < 4) g_masks[n].store(t_host->guest_sigmask);
    g_entries.store(n + 1);  // main() reads the mask after this
    t_host->guest_sigmask = 0;
    trap::Ctx c{&t_host->fast_uc, t_host};
    const uint64_t back[8] = {4};  // WQOPS_THREAD_RETURN
    threads::workq_kernreturn(c, back);
  }
}

// A main thread that ended (pthread_exit) with SIGTERM open, the rest of the program blocking it:
// the signal waits, as nobody is left to take it.
static bool ended_main_takes_nothing() {
  const pid_t pid = fork();
  if (pid == 0) {
    using namespace idroid;
    guest_signals_set_mask(nullptr, 1u << 14);
    pthread_t t;
    pthread_create(&t, nullptr, [](void*) -> void* {
      usleep(200000);
      kill(getpid(), SIGTERM);
      usleep(200000);
      _exit(57);
    }, nullptr);
    guest_signals_set_mask(nullptr, 0);
    ucontext_t uc{};
    trap::Ctx c{&uc, nullptr};
    const uint64_t none[8] = {};
    threads::bsdthread_terminate(c, none);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  if (WIFEXITED(status) && WEXITSTATUS(status) == 57) return true;
  fprintf(stderr, "SIGTERM to a process whose main thread ended: status %#x\n", status);
  return false;
}

int main() {
  using namespace idroid;
  constexpr auto bit = [](int dsig) { return 1u << (dsig - 1); };
  constexpr uint32_t kOpen = bit(4) | bit(5) | bit(7) | bit(8) | bit(9) | bit(10) | bit(11) | bit(12) | bit(13) |
                             bit(17) | bit(27);
  constexpr uint32_t kBlocked = ~kOpen & 0x7fffffffu;
  auto request = [](int n) {
    // The one worker takes them all: a request that came before it is idle would start another.
    for (int i = 0; n > 1 && i < 5000; ++i) {
      {
        Hold h(threads::g_wq_lock);
        if (threads::g_idle) break;
      }
      usleep(1000);
    }
    ucontext_t uc{};
    trap::Ctx c{&uc, nullptr};
    const uint64_t queue[8] = {0x20, 0, 1, 0x40008ff};  // WQOPS_QUEUE_REQTHREADS
    threads::workq_kernreturn(c, queue);
    for (int i = 0; i < 5000 && g_entries.load() < n; ++i) usleep(1000);
    return g_entries.load() >= n;
  };
  shm::init();
  threads::g_reg.pthread_size = 0x4000;  // room for the TSD
  alarm(20);
  const bool parked = ended_main_takes_nothing();
  bool ok = request(1) && g_masks[0] == kBlocked;
  if (!ok) fprintf(stderr, "a new worker's mask %#x, expected %#x\n", g_masks[0].load(), kBlocked);
  if (!request(2) || g_masks[1] != kBlocked) {
    fprintf(stderr, "mask %#x after a return, expected %#x\n", g_masks[1].load(), kBlocked);
    ok = false;
  }
  if (!threads::allow_worker_signals(bit(9)) || threads::allow_worker_signals(bit(30)) || !request(3)) ok = false;
  // The return before the third request was made before the call above; the one after it is not.
  if (!request(4) || g_masks[3] != (kBlocked & ~bit(30))) {
    fprintf(stderr, "mask %#x with SIGUSR1 allowed, expected %#x\n", g_masks[3].load(), kBlocked & ~bit(30));
    ok = false;
  }
  puts(ok ? "ok a workqueue thread's signal mask" : "FAIL a workqueue thread's signal mask");
  puts(parked ? "ok a main thread that ended takes no signal" : "FAIL a main thread that ended takes no signal");
  return !(ok && parked);
}
