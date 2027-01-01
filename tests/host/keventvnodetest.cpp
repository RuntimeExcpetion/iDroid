// SPDX-License-Identifier: GPL-3.0-or-later
// EVFILT_VNODE on a real file or folder: which NOTE_* a change is told as. A change of the mode or
// of an extended attribute is no new link (SQLite gives a database up at NOTE_LINK).
#include <fcntl.h>
#include <sys/epoll.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <string>

#include "../../kernel/kevent.cpp"

namespace idroid {
uint32_t g_log_mask;
void logf(const char*, ...) {}
ThreadHost* current_thread() { return nullptr; }
namespace commpage { uint64_t absolute_time() { return 0; } }
namespace darwin { int err(int e) { return e; } }
namespace trap {
bool icmp_poll_err_is_readable(int) { return false; }
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (!n) return true;
  if (!src) return false;
  iovec local{dst, n}, remote{reinterpret_cast<void*>(src), n};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (!n) return true;
  if (!dst) return false;
  iovec local{const_cast<void*>(src), n}, remote{reinterpret_cast<void*>(dst), n};
  return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
}
namespace proc {
int32_t self_pid() { return 1; }
void unwatch_exit(ExitWatch*) {}
bool event_state(int32_t, uint32_t*, uint32_t*, bool*, int32_t*, ExitWatch**) { return false; }
void post_signal(int32_t, int) {}
uint32_t signal_posts(int32_t, int) { return 0; }
void set_signal_watched(bool) {}
uint32_t watch_signal(int32_t) { return 0; }
// The process watcher's batched reads and EVFILT_PROC subscriptions (it never runs here).
bool watch_proc(int32_t, uint32_t*, uint32_t*, bool*, int32_t*, ExitWatch**) { return false; }
void unwatch_proc(int32_t) {}
void event_states(EventState*, int) {}
void signal_posts_all(int32_t, uint32_t (&out)[32]) {
  for (auto& n : out) n = 0;
}
}
namespace threads {
void workloop_request(uint64_t, int32_t) {}
void kevent_request(bool) {}
}
namespace ipc {
void set_ready_batch_hook(ReadyBatchHook) {}
uint64_t ready_hook_key(uint32_t) { return 0; }
uint64_t set_ready_hook(uint32_t, ReadyHook, uint64_t) { return 0; }
void clear_ready_hook(uint32_t, uint64_t) {}
uint64_t receive_into(uint32_t, uint64_t, uint64_t, uint32_t, uint32_t*, uint32_t*, bool*, uint64_t) {
  std::abort();
}

bool peek(uint32_t, uint32_t*, uint32_t*, uint64_t) { return false; }
}  // namespace ipc

namespace kevent {
// What SQLite asks for.
constexpr uint32_t kDatabase = NOTE_DELETE | NOTE_LINK | NOTE_RENAME | NOTE_REVOKE;

struct Watch {
  std::string path;
  int fd, kq;

  explicit Watch(uint32_t fflags, bool folder = false) {
    const char* tmp = getenv("TMPDIR");
    path = std::string(tmp && *tmp ? tmp : access("/data/local/tmp", W_OK) ? "/tmp" : "/data/local/tmp") +
           "/keventvnode-XXXXXX";
    if (folder) fd = mkdtemp(path.data()) ? open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC) : -1;
    else fd = mkostemp(path.data(), O_CLOEXEC);
    if (fd < 0) { perror("a new file"); exit(1); }
    KevHold hold;
    kq = workq_kq();
    if (change(fflags)) { puts("cannot watch"); exit(1); }
  }
  ~Watch() {
    KevHold hold;
    while (g_kqs[kq].knote_head) drop(g_kqs[kq].knote_head - 1);
    close(fd);
    remove(path.c_str());
    unlink((path + ".2").c_str());
  }
  int change(uint32_t fflags) {
    Kev c{};
    c.ident = static_cast<uint64_t>(fd);
    c.filter = EVFILT_VNODE;
    c.flags = EV_ADD | EV_CLEAR;
    c.fflags = fflags;
    return apply(kq, c);
  }
  // inotify queues its event before the call that caused it returns: no wait is needed.
  uint32_t notes() {
    KevHold hold;
    drain_vnode_events();
    Kev event{};
    return collect(kq, &event, 1, nullptr, 0, false) == 1 ? event.fflags : 0;
  }
};

bool check(const char* what, uint32_t got, uint32_t want) {
  printf("%s: %#x%s\n", what, got, got == want ? "" : " FAIL");
  if (got != want) printf("  want %#x\n", want);
  return got == want;
}

bool test_vnode() {
  bool ok = true;
  // The watches hang on it. The helper thread that waits there is not started: notes() reads.
  g_epoll = epoll_create1(EPOLL_CLOEXEC);
  {
    Watch w(kDatabase);
    ok &= check("chmod", (chmod(w.path.c_str(), 0640), w.notes()), 0);
    ok &= check("times", (futimens(w.fd, nullptr), w.notes()), 0);
    if (!fsetxattr(w.fd, "user.idroid.owner", "12345678", 8, 0))
      ok &= check("owner", w.notes(), 0);
    if (!link(w.path.c_str(), (w.path + ".2").c_str())) {  // Android refuses an app this
      ok &= check("link", w.notes(), NOTE_LINK);
      ok &= check("chmod of two links", (chmod(w.path.c_str(), 0600), w.notes()), 0);
      ok &= check("one link less", (unlink((w.path + ".2").c_str()), w.notes()), NOTE_LINK);
    }
    ok &= check("rename", (rename(w.path.c_str(), (w.path + ".2").c_str()), w.notes()), NOTE_RENAME);
    ok &= check("remove", (unlink((w.path + ".2").c_str()), w.notes()), NOTE_DELETE | NOTE_LINK);
  }
  {
    Watch w(NOTE_ATTRIB | NOTE_LINK);
    ok &= check("chmod, attributes asked for", (chmod(w.path.c_str(), 0640), w.notes()), NOTE_ATTRIB);
  }
  {
    Watch w(NOTE_DELETE);
    ok &= check("chmod, removal asked for", (chmod(w.path.c_str(), 0640), w.notes()), 0);
    ok &= check("removal alone", (unlink(w.path.c_str()), w.notes()), NOTE_DELETE);
  }
  {
    Watch w(NOTE_RENAME);
    chmod(w.path.c_str(), 0640);
    { KevHold hold; w.change(kDatabase); }
    ok &= check("other notes asked for later", (chmod(w.path.c_str(), 0600), w.notes()), 0);
  }
  {
    Watch w(NOTE_RENAME);
    if (!link(w.path.c_str(), (w.path + ".2").c_str())) {
      { KevHold hold; w.change(kDatabase); }
      ok &= check("chmod, linked before links were asked for", (chmod(w.path.c_str(), 0600), w.notes()), 0);
      ok &= check("that link removed", (unlink((w.path + ".2").c_str()), w.notes()), NOTE_LINK);
    }
  }
  {
    Watch w(NOTE_LINK);
    if (!link(w.path.c_str(), (w.path + ".2").c_str())) {  // its event is still queued
      { KevHold hold; w.change(kDatabase); }
      ok &= check("linked just before a change of the watch", w.notes(), NOTE_LINK);
    }
  }
  {
    // Its name is another file's by the time it is watched, and it has a second one.
    Watch w(0);
    const std::string kept = w.path + ".2", next = w.path + ".3";
    if (!link(w.path.c_str(), kept.c_str())) {
      close(open(next.c_str(), O_CREAT | O_WRONLY | O_CLOEXEC, 0600));
      rename(next.c_str(), w.path.c_str());
      { KevHold hold; drop(g_kqs[w.kq].knote_head - 1); w.change(kDatabase); }
      ok &= check("name replaced before the watch", w.notes(), 0);
      ok &= check("then its last name removed", (unlink(kept.c_str()), w.notes() & NOTE_DELETE), NOTE_DELETE);
    }
  }
  {
    // A symbolic link that leads nowhere, as iOS's /var/db/timezone/localtime does on the host.
    Watch w(0);
    const std::string name = w.path + ".2";
    if (symlink("/nowhere/else", name.c_str())) { perror("symlink"); return false; }
    const int file = w.fd;
    w.fd = open(name.c_str(), O_PATH | O_NOFOLLOW | O_CLOEXEC);
    { KevHold hold; w.change(kDatabase); }
    ok &= check("a symbolic link removed", (unlink(name.c_str()), w.notes()), NOTE_DELETE | NOTE_LINK);
    close(file);
  }
  constexpr uint32_t kChanged = NOTE_WRITE | NOTE_EXTEND;
  {
    Watch w(kChanged);
    auto reopen = [&] { return open(w.path.c_str(), O_RDWR | O_CLOEXEC); };
    ok &= check("opened for writing, not written", (close(reopen()), w.notes()), 0);
    const int other = reopen();
    ok &= check("written", (write(other, "x", 1), w.notes()), kChanged);
    ok &= check("the writer closes", (close(other), w.notes()), 0);
  }
  {
    // A program that logs into a folder it watches must not wake itself for ever.
    Watch w(kChanged | NOTE_ATTRIB | NOTE_LINK, true);
    const std::string a = w.path + "/a", b = w.path + "/b";
    const int fd = open(a.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
    ok &= check("folder: a file made in it", w.notes(), kChanged);
    ok &= check("folder: that file written", (write(fd, "x", 1), w.notes()), 0);
    ok &= check("folder: and closed", (close(fd), w.notes()), 0);
    ok &= check("folder: chmod of the file", (chmod(a.c_str(), 0600), w.notes()), 0);
    ok &= check("folder: the file renamed", (rename(a.c_str(), b.c_str()), w.notes()), kChanged);
    ok &= check("folder: the file removed", (unlink(b.c_str()), w.notes()), kChanged);
    ok &= check("folder: its own chmod", (fchmod(w.fd, 0750), w.notes()), NOTE_ATTRIB);
  }
  return ok;
}
}  // namespace kevent
}  // namespace idroid

int main() {
  alarm(20);
  if (!idroid::kevent::test_vnode()) return 1;
  puts("keventvnodetest: all ok");
  return 0;
}
