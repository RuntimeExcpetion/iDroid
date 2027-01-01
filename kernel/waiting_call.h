// SPDX-License-Identifier: GPL-3.0-or-later

// Host calls that may wait on a guest's socket, for a close or dup2 of its descriptor.
#pragma once
#include <sys/types.h>
#include <cerrno>
#include <cstdint>

#include "pthread_cancel.h"
#include "shm.h"

namespace idroid::trap {

// A thread's call on a descriptor. All but fd is guarded by the number's lock (bsd.cpp Waits).
struct Wait {
  int fd;
  int32_t tid = 0;
  Wait* next = nullptr;
  bool ended = false;   // interrupted for a close or dup2
  bool out = false;     // and out of the host's call, waiting for what becomes of the number
  bool before = false;  // on what a close or dup2 that is under way takes from the number
  bool gone = false;    // the number has been closed or replaced
  bool spared = false;  // the dup2 it was interrupted for failed
};
enum class Interrupted { ByOther, Gone, GoOn };
// bsd.cpp (absent in host tests that link bsd_net.cpp alone).
void enter_wait(Wait& w) __attribute__((weak));
void leave_wait(Wait& w) __attribute__((weak));
// After an EINTR. For a close or dup2 it returns once that is done: Gone, or GoOn where the
// dup2 failed and the descriptor is what it was.
Interrupted interrupted(Wait& w) __attribute__((weak));

// Around such a call. Linux leaves a thread waiting on a socket whose descriptor another thread
// closes; XNU ends the wait. So the close interrupts the thread until it is out of the call, and
// closes then (bsd.cpp EndedCalls).
class WaitingCall {
 public:
  explicit WaitingCall(int fd) : w_{fd} {
    if (fd < 0 || !enter_wait) return;
    w_.tid = shm::tid();
    enter_wait(w_);
    in_ = true;
  }
  ~WaitingCall() { leave(); }
  // With the call's result and errno: whether to make the call again. If not, the call is no
  // longer listed, and errno is `gone` where a close ended the wait.
  bool again(ssize_t r, int gone = EBADF) {
    int error = errno;
    if (r < 0 && error == EINTR && in_) {
      const Interrupted why = interrupted(w_);
      if (why == Interrupted::GoOn) {
        drain();
        return true;
      }
      if (why == Interrupted::Gone) error = gone;
    }
    leave();
    errno = error;
    return false;
  }
  WaitingCall(const WaitingCall&) = delete;
  WaitingCall& operator=(const WaitingCall&) = delete;

 private:
  void leave() {
    if (!in_) return;
    in_ = false;
    leave_wait(w_);
    if (w_.ended || w_.spared) drain();
  }
  // No signal is sent any more; one that came too late is not to interrupt the next call.
  static void drain() {
    if (pthread_cancel::g_drain_cancel_signal) pthread_cancel::g_drain_cancel_signal();
  }
  Wait w_;
  bool in_ = false;
};

}  // namespace idroid::trap
