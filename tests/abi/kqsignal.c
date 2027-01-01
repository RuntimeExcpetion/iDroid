// SPDX-License-Identifier: GPL-3.0-or-later

// A signal ends a kevent wait with EINTR, SA_RESTART or not. An event loop on one thread
// (tokio's current-thread runtime, which `uv run` uses) learns that its child exited only
// from what its SIGCHLD handler writes to a descriptor the kqueue watches: that handler
// runs only once the wait has ended.
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include "abi.h"

static volatile sig_atomic_t seen;
static volatile int wake_fd = -1;
static mach_port_t waiter;  // the main thread, which waits in kevent
static int go[2];           // a byte here lets the child exit

static void caught(int sig) {
  int saved = errno;
  seen = sig;
  if (wake_fd >= 0) {
    char b = 1;
    (void)write(wake_fd, &b, 1);
  }
  errno = saved;
}

static void handle(int sig, int flags) {
  struct sigaction action = {.sa_handler = caught, .sa_flags = flags};
  sigemptyset(&action.sa_mask);
  sigaction(sig, &action, NULL);
}

// Waits (5 s at most) until the thread sleeps in the kernel, as pthread_cancel.c does.
static int wait_asleep(mach_port_t thread) {
  int waiting = 0;
  for (int i = 0; i < 1000 && waiting < 3; ++i) {
    struct thread_basic_info info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(thread, THREAD_BASIC_INFO, (thread_info_t)&info, &count) == KERN_SUCCESS &&
        info.run_state == TH_STATE_WAITING)
      ++waiting;
    else
      waiting = 0;
    usleep(5000);
  }
  return waiting >= 3;
}

// Once the main thread sleeps: sends the process SIGALRM (`arg` set), or lets the child exit.
// This thread blocks every signal, so the main thread is the one that takes it.
static void* when_asleep(void* arg) {
  sigset_t all;
  sigfillset(&all);
  pthread_sigmask(SIG_BLOCK, &all, NULL);
  (void)wait_asleep(waiter);
  if (arg) kill(getpid(), SIGALRM);
  else (void)write(go[1], "x", 1);
  return NULL;
}

// Waits up to 2 s for an event, registering `fd` for reading first when it is not -1.
static int wait_event(int kq, int fd, struct kevent* got) {
  struct kevent change;
  EV_SET(&change, fd, EVFILT_READ, EV_ADD, 0, 0, NULL);
  struct timespec limit = {2, 0};
  memset(got, 0, sizeof *got);
  return kevent(kq, fd >= 0 ? &change : NULL, fd >= 0 ? 1 : 0, got, 1, &limit);
}

// A wait with nothing to report, which the helper ends once it sleeps: what kevent returned,
// and whether the handler of `sig` has run.
static void interrupted_wait(const char* key, int kq, int fd, int alarm, int sig) {
  pthread_t helper;
  if (pthread_create(&helper, NULL, when_asleep, alarm ? (void*)1 : NULL)) {
    if (!alarm) (void)write(go[1], "x", 1);  // the child exits all the same
    REC(key, "no thread");
    return;
  }
  struct kevent got;
  int r = wait_event(kq, fd, &got);
  int e = r < 0 ? errno : 0;
  pthread_join(helper, NULL);
  REC(key, "result=%d errno=%d caught=%d", r, e, seen == sig);
  seen = 0;
}

int main(void) {
  waiter = mach_thread_self();
  int kq = kqueue();
  int p[2];
  if (kq < 0 || pipe(p)) return 1;

  // SIGALRM sent to the process, with SA_RESTART and without.
  handle(SIGALRM, SA_RESTART);
  interrupted_wait("signal restart", kq, p[0], 1, SIGALRM);
  handle(SIGALRM, 0);
  interrupted_wait("signal", kq, -1, 1, SIGALRM);

  // A child that exits, waited for as an event loop does: the SIGCHLD handler writes to a
  // socket the kqueue watches, and the next wait finds it readable.
  int s[2];
  if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) || pipe(go)) return 1;
  wake_fd = s[1];
  handle(SIGCHLD, SA_RESTART);
  pid_t child = fork();
  if (child < 0) return 1;
  if (!child) {
    char c;
    (void)read(go[0], &c, 1);
    _exit(0);
  }
  interrupted_wait("child", kq, s[0], 0, SIGCHLD);
  struct kevent got;
  int r = wait_event(kq, -1, &got);
  REC("child wake", "result=%d readable=%d", r,
      r == 1 && got.filter == EVFILT_READ && (int)got.ident == s[0]);
  waitpid(child, NULL, 0);
  wake_fd = -1;
  close(s[0]);  // its knote goes with it
  close(s[1]);
  close(go[0]);
  close(go[1]);

  // A blocked signal does not end the wait; it is taken once it is unblocked.
  sigset_t mask, old;
  sigemptyset(&mask);
  sigaddset(&mask, SIGUSR1);
  handle(SIGUSR1, 0);
  sigprocmask(SIG_BLOCK, &mask, &old);
  if (kill(getpid(), SIGUSR1)) return 1;
  struct timespec brief = {0, 100000000};
  r = kevent(kq, NULL, 0, &got, 1, &brief);
  REC("blocked", "result=%d caught=%d", r, seen == SIGUSR1);
  sigprocmask(SIG_SETMASK, &old, NULL);
  REC("unblocked", "caught=%d", seen == SIGUSR1);
  mach_port_deallocate(mach_task_self(), waiter);
  ABI_END();
  return 0;
}
