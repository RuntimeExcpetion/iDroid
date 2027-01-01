// SPDX-License-Identifier: GPL-3.0-or-later

// A stream socket's read and write knotes stay quiet until the connect, connectx or listen
// that releases its waiting entry, so that Linux's hangup on a socket with no peer never
// reaches the guest. A descriptor that arrives already connected -- one received over
// SCM_RIGHTS, or connected through a descriptor another process holds -- never gets that
// call here, so its filters must arm from the socket's own state or the guest waits for an
// event that never comes. A socket with no peer stays quiet, and so does the PF_SYSTEM
// control socket, whose host pair is connected before the guest connects.
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>

#include "../../kernel/kevent.cpp"

namespace idroid {
uint32_t g_log_mask;
// ILOG(kMissing, "kevent: arming edge fd %d failed: ...") is the only report of an edge the
// queue already holds; the case below counts those reports.
int g_arm_failures;
void logf(const char* fmt, ...) {
  if (strstr(fmt, "arming edge")) ++g_arm_failures;
}

ThreadHost* current_thread() { return nullptr; }
bool thread_ending() { return false; }
// signals.cpp's: no guest signal is pending for a thread here.
bool guest_signal_has_pending(ThreadHost*) { return false; }
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg) {
  return pthread_create(t, attr, main, arg);
}

namespace shm {
bool wait(std::atomic<uint32_t>*, uint32_t, int64_t, bool*) { return false; }
}  // namespace shm

namespace commpage {
uint64_t absolute_time() { return 0; }
}  // namespace commpage

namespace darwin {
int err(int e) { return e; }
}  // namespace darwin

namespace trap {
bool icmp_poll_err_is_readable(int) { return false; }
bool necp_has_route_watch() { return false; }
void necp_route_event() {}
void necp_route_tick() {}
// kevent() reads the change list and writes the events through these; the guest memory it
// copies is this process's own.
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (!n) return true;
  iovec local{dst, n}, remote{reinterpret_cast<void*>(src), n};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (!n) return true;
  iovec local{const_cast<void*>(src), n}, remote{reinterpret_cast<void*>(dst), n};
  return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
}  // namespace trap

namespace proc {
int32_t self_pid() { return 1; }
std::atomic<uint32_t>* events_word() { return nullptr; }
bool poll_children() { return false; }
void unwatch_exit(ExitWatch*) {}
bool event_state(int32_t, uint32_t*, uint32_t*, bool*, int32_t*, ExitWatch**) { return false; }
void post_signal(int32_t, int) {}
uint32_t signal_posts(int32_t, int) { return 0; }
void set_signal_watched(bool) {}
uint32_t watch_signal(int32_t) { return 0; }
bool watch_proc(int32_t, uint32_t*, uint32_t*, bool*, int32_t*, ExitWatch**) { return false; }
void unwatch_proc(int32_t) {}
void event_states(EventState*, int) {}
void signal_posts_all(int32_t, uint32_t (&out)[32]) {
  for (auto& n : out) n = 0;
}
}  // namespace proc

namespace threads {
void workloop_request(uint64_t, int32_t) {}
void kevent_request(bool) {}
}  // namespace threads

namespace ipc {
void set_ready_batch_hook(ReadyBatchHook) {}
uint64_t ready_hook_key(uint32_t) { return 1; }
uint64_t set_ready_hook(uint32_t, ReadyHook, uint64_t) { return 1; }
void clear_ready_hook(uint32_t, uint64_t) {}
uint64_t receive_into(uint32_t, uint64_t, uint64_t, uint32_t, uint32_t*, uint32_t*, bool*, uint64_t) {
  return 0;
}
bool peek(uint32_t, uint32_t*, uint32_t*, uint64_t) { return false; }
}  // namespace ipc

namespace kevent {
namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    ++g_failures;
    fprintf(stderr, "FAIL: %s\n", what);
  }
}

// Darwin struct kevent64_s, for kevent64 (369) on an ordinary queue.
struct Event64 {
  uint64_t ident;
  int16_t filter;
  uint16_t flags;
  uint32_t fflags;
  int64_t data;
  uint64_t udata;
  uint64_t ext[2];
};
static_assert(sizeof(Event64) == 48);

int kevent64_call(int kq_fd, const Event64* changes, int nchanges, Event64* out, int nevents,
                  int64_t timeout_ms) {
  int64_t ts[2] = {timeout_ms / 1000, (timeout_ms % 1000) * 1000000ll};
  uint64_t args[8] = {
      static_cast<uint64_t>(kq_fd),
      reinterpret_cast<uint64_t>(changes),
      static_cast<uint64_t>(nchanges),
      reinterpret_cast<uint64_t>(out),
      static_cast<uint64_t>(nevents),
      0,
      timeout_ms >= 0 ? reinterpret_cast<uint64_t>(ts) : 0,
      0,
  };
  trap::Ctx ctx{};
  auto r = kevent(ctx, 369, args);
  return r.err ? -r.err : static_cast<int>(r.v0);
}

int new_kqueue() {
  auto kr = kqueue_create();
  check(!kr.err, "kqueue");
  return kr.err ? -1 : static_cast<int>(kr.v0);
}

int listener(sockaddr_in* addr) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  a.sin_port = 0;
  if (bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || listen(fd, 8) != 0) {
    close(fd);
    return -1;
  }
  socklen_t len = sizeof a;
  if (getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) != 0) {
    close(fd);
    return -1;
  }
  *addr = a;
  return fd;
}

// A descriptor arrives connected from elsewhere: SCM_RIGHTS hands another process a
// descriptor for the same socket, that process connects, and nothing here releases the
// waiting entry. Registering afterwards must deliver, level-triggered and EV_CLEAR alike.
void stale_entry_arms_after_connect_elsewhere() {
  int kq = new_kqueue();
  if (kq < 0) return;
  sockaddr_in addr{};
  int ls = listener(&addr);
  check(ls >= 0, "connect elsewhere: listener");
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  check(fd >= 0, "connect elsewhere: socket");
  socket_waiting(fd);
  int alias = dup(fd);
  check(alias >= 0, "connect elsewhere: alias");
  check(connect(alias, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0,
        "connect elsewhere: connect through the alias");

  Event64 read_level{static_cast<uint64_t>(fd), EVFILT_READ, EV_ADD, 0, 0, 0, {}};
  check(kevent64_call(kq, &read_level, 1, nullptr, 0, 0) == 0, "connect elsewhere: add read");
  Event64 write_edge{static_cast<uint64_t>(fd), EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, 0, {}};
  check(kevent64_call(kq, &write_edge, 1, nullptr, 0, 0) == 0, "connect elsewhere: add write");
  Event64 ev[2]{};
  int n = kevent64_call(kq, nullptr, 0, ev, 2, 1000);
  check(n >= 1 && ev[0].filter == EVFILT_WRITE, "connect elsewhere: writable");
  int peer = accept(ls, nullptr, nullptr);
  check(peer >= 0, "connect elsewhere: accept");
  check(write(peer, "xyz", 3) == 3, "connect elsewhere: peer writes");
  n = kevent64_call(kq, nullptr, 0, ev, 2, 1000);
  check(n == 1 && ev[0].filter == EVFILT_READ && ev[0].data == 3,
        "connect elsewhere: readable");
  close(peer);
  close(alias);
  fd_closed(fd);
  close(fd);
  close(ls);
}

// The same stale entry, with the socket listening through the alias: the SO_ACCEPTCONN
// branch of the predicate, which nothing covered before.
void stale_entry_arms_after_listen_elsewhere() {
  int kq = new_kqueue();
  if (kq < 0) return;
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  check(fd >= 0, "listen elsewhere: socket");
  socket_waiting(fd);
  int alias = dup(fd);
  check(alias >= 0, "listen elsewhere: alias");
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  check(bind(alias, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0,
        "listen elsewhere: bind");
  check(listen(alias, 8) == 0, "listen elsewhere: listen");
  socklen_t len = sizeof addr;
  check(getsockname(alias, reinterpret_cast<sockaddr*>(&addr), &len) == 0,
        "listen elsewhere: name");

  Event64 read_level{static_cast<uint64_t>(fd), EVFILT_READ, EV_ADD, 0, 0, 0, {}};
  check(kevent64_call(kq, &read_level, 1, nullptr, 0, 0) == 0, "listen elsewhere: add read");
  Event64 ev[2]{};
  int client = socket(AF_INET, SOCK_STREAM, 0);
  check(client >= 0, "listen elsewhere: client socket");
  check(connect(client, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0,
        "listen elsewhere: client connects");
  int n = kevent64_call(kq, nullptr, 0, ev, 2, 1000);
  check(n == 1 && ev[0].filter == EVFILT_READ, "listen elsewhere: readable");
  close(client);
  close(alias);
  fd_closed(fd);
  close(fd);
}

// bsd_net backs a PF_SYSTEM control socket with an already-connected datagram pair and waits
// for the guest's connect. Arming from the host peer exposed EVFILT_WRITE before that
// connect, and an EV_CLEAR consumer then lost the edge the connect makes; the entry keeps it
// quiet until socket_connecting.
void control_socket_stays_quiet() {
  int kq = new_kqueue();
  if (kq < 0) return;
  int sv[2];
  check(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0, "control: pair");
  socket_waiting(sv[0]);

  Event64 write_edge{static_cast<uint64_t>(sv[0]), EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, 0, {}};
  check(kevent64_call(kq, &write_edge, 1, nullptr, 0, 0) == 0, "control: add write");
  Event64 ev[2]{};
  check(kevent64_call(kq, nullptr, 0, ev, 1, 100) == 0, "control: quiet before guest connect");
  socket_connecting(sv[0]);
  int n = kevent64_call(kq, nullptr, 0, ev, 1, 1000);
  check(n == 1 && ev[0].filter == EVFILT_WRITE, "control: writable after guest connect");

  fd_closed(sv[0]);
  close(sv[0]);
  close(sv[1]);
}

// The filters exist to keep an unconnected stream socket quiet. One with no peer must still
// report nothing, and the connect that follows must arm it.
void unconnected_socket_stays_quiet() {
  int kq = new_kqueue();
  if (kq < 0) return;
  sockaddr_in addr{};
  int ls = listener(&addr);
  check(ls >= 0, "quiet: listener");
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  check(fd >= 0, "quiet: socket");
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
  socket_waiting(fd);
  Event64 read_edge{static_cast<uint64_t>(fd), EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, 0, {}};
  Event64 write_edge{static_cast<uint64_t>(fd), EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, 0, {}};
  check(kevent64_call(kq, &read_edge, 1, nullptr, 0, 0) == 0, "quiet: add read");
  check(kevent64_call(kq, &write_edge, 1, nullptr, 0, 0) == 0, "quiet: add write");
  Event64 ev[2]{};
  check(kevent64_call(kq, nullptr, 0, ev, 2, 100) == 0, "quiet: nothing before connect");

  int rc = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
  check(rc == 0 || errno == EINPROGRESS, "quiet: connect");
  socket_connecting(fd);
  int n = kevent64_call(kq, nullptr, 0, ev, 2, 1000);
  check(n >= 1 && ev[0].filter == EVFILT_WRITE, "quiet: writable after connect");
  int peer = accept(ls, nullptr, nullptr);
  check(peer >= 0, "quiet: accept");
  check(write(peer, "xyz", 3) == 3, "quiet: peer writes");
  n = kevent64_call(kq, nullptr, 0, ev, 2, 1000);
  check(n == 1 && ev[0].filter == EVFILT_READ && ev[0].data == 3, "quiet: readable after connect");
  close(peer);
  fd_closed(fd);
  close(fd);
  close(ls);
}

// The other order: the edge is registered once the socket already has a peer, and the connect
// that releases the waiting entry comes after it. arm_waiting() then arms the same knote a
// second time, which asks epoll for a descriptor it already holds: EEXIST, and a logged arming
// failure for a watch that is still live.
void connect_after_arming_registers_once() {
  int kq = new_kqueue();
  if (kq < 0) return;
  sockaddr_in addr{};
  int ls = listener(&addr);
  check(ls >= 0, "arming once: listener");
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  check(fd >= 0, "arming once: socket");
  socket_waiting(fd);
  int alias = dup(fd);
  check(alias >= 0, "arming once: alias");
  check(connect(alias, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0,
        "arming once: connect through the alias");

  Event64 write_edge{static_cast<uint64_t>(fd), EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, 0, {}};
  check(kevent64_call(kq, &write_edge, 1, nullptr, 0, 0) == 0, "arming once: add write");
  Event64 ev[2]{};
  int n = kevent64_call(kq, nullptr, 0, ev, 2, 1000);
  check(n == 1 && ev[0].filter == EVFILT_WRITE, "arming once: writable before the connect");

  int before = g_arm_failures;
  g_log_mask = static_cast<uint32_t>(Log::kMissing);
  socket_connecting(fd);
  g_log_mask = 0;
  check(g_arm_failures == before, "arming once: no second registration");

  int peer = accept(ls, nullptr, nullptr);
  check(peer >= 0, "arming once: accept");
  check(write(peer, "xyz", 3) == 3, "arming once: peer writes");
  Event64 read_edge{static_cast<uint64_t>(fd), EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, 0, {}};
  check(kevent64_call(kq, &read_edge, 1, nullptr, 0, 0) == 0, "arming once: add read");
  n = kevent64_call(kq, nullptr, 0, ev, 2, 1000);
  check(n == 1 && ev[0].filter == EVFILT_READ && ev[0].data == 3,
        "arming once: readable after the connect");
  close(peer);
  close(alias);
  fd_closed(fd);
  close(fd);
  close(ls);
}

// A connected datagram socket learns of a closed port as an error that the next call takes
// (XNU's "temporary udp error"): readable, but not at its end, and neither is the datagram that
// comes later. A stream socket's reset and a pipe without a reader are the end.
void datagram_error_is_no_end(uint16_t add) {
  int kq = new_kqueue();
  if (kq < 0) return;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t len = sizeof addr;
  int peer = socket(AF_INET, SOCK_DGRAM, 0);
  check(bind(peer, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0 &&
            getsockname(peer, reinterpret_cast<sockaddr*>(&addr), &len) == 0,
        "datagram error: peer");
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
  check(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0, "datagram error: connect");
  close(peer);  // the port is closed now, and fd has another one
  Event64 read_on{static_cast<uint64_t>(fd), EVFILT_READ, add, 0, 0, 0, {}};
  check(kevent64_call(kq, &read_on, 1, nullptr, 0, 0) == 0, "datagram error: add read");
  check(send(fd, "a", 1, 0) == 1, "datagram error: send");
  Event64 ev[2]{};
  int n = kevent64_call(kq, nullptr, 0, ev, 2, 1000);
  check(n == 1 && ev[0].filter == EVFILT_READ, "datagram error: told");
  check(!(ev[0].flags & EV_EOF), "datagram error: not the end");
  // The error is still pending: the other filters tell of it as well, and leave it to recv.
  for (int16_t filter : {EVFILT_WRITE, EVFILT_EXCEPT}) {
    int other = new_kqueue();
    if (other < 0) return;
    Event64 on{static_cast<uint64_t>(fd), filter, add, 0, 0, 0, {}};
    n = kevent64_call(other, &on, 1, ev, 2, 1000);
    check(n == 1 && ev[0].filter == filter && !(ev[0].flags & EV_EOF),
          filter == EVFILT_WRITE ? "datagram error: write, not the end" : "datagram error: except, not the end");
  }
  char buf[8];
  check(recv(fd, buf, sizeof buf, 0) < 0 && errno == ECONNREFUSED, "datagram error: taken");

  sockaddr_in self{};
  len = sizeof self;
  peer = socket(AF_INET, SOCK_DGRAM, 0);
  check(bind(peer, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0 &&
            getsockname(fd, reinterpret_cast<sockaddr*>(&self), &len) == 0 &&
            sendto(peer, "xyz", 3, 0, reinterpret_cast<sockaddr*>(&self), len) == 3,
        "datagram error: the port is open again");
  n = kevent64_call(kq, nullptr, 0, ev, 2, 1000);
  check(n == 1 && ev[0].filter == EVFILT_READ && ev[0].data == 3, "datagram error: datagram");
  check(!(ev[0].flags & EV_EOF), "datagram error: the datagram is not the end");
  fd_closed(fd);
  close(fd);
  close(peer);
}

// EVFILT_SOCK, which Network.framework waits on, says nothing of such an error.
void datagram_error_does_not_disconnect(uint16_t add) {
  constexpr uint32_t kAll = kConnected | kDisconnected | kReadClosed | kWriteClosed;
  int kq = new_kqueue();
  if (kq < 0) return;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t len = sizeof addr;
  int peer = socket(AF_INET, SOCK_DGRAM, 0);
  check(bind(peer, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0 &&
            getsockname(peer, reinterpret_cast<sockaddr*>(&addr), &len) == 0,
        "datagram state: peer");
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
  check(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0, "datagram state: connect");
  close(peer);  // the port is closed now, and fd has another one
  socket_connecting(fd);
  Event64 on{static_cast<uint64_t>(fd), EVFILT_SOCK, add, kAll, 0, 0, {}};
  Event64 ev[2]{};
  int n = kevent64_call(kq, &on, 1, ev, 2, 1000);
  check(n == 1 && ev[0].fflags == kConnected, "datagram state: connected");
  check(send(fd, "a", 1, 0) == 1, "datagram state: send");
  timespec from{}, till{};
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &from);
  n = kevent64_call(kq, nullptr, 0, ev, 2, 300);
  clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &till);
  check(n == 0, "datagram state: a closed port does not disconnect it");
  check((till.tv_sec - from.tv_sec) * 1000 + (till.tv_nsec - from.tv_nsec) / 1000000 < 100,
        "datagram state: the pending error keeps no thread busy");
  char buf[8];
  check(recv(fd, buf, sizeof buf, 0) < 0 && errno == ECONNREFUSED, "datagram state: the error is recv's");
  // Set anew, the filter still tells of an end that comes later.
  check(kevent64_call(kq, &on, 1, nullptr, 0, 0) == 0, "datagram state: set anew");
  shutdown(fd, SHUT_RDWR);
  n = kevent64_call(kq, nullptr, 0, ev, 2, 1000);
  check(n == 1 && (ev[0].fflags & kReadClosed) && (ev[0].fflags & kWriteClosed),
        "datagram state: shut down");
  fd_closed(fd);
  close(fd);
}

// A shutdown between the error's activation and its delivery is the end, whether the error is
// still pending or recv has taken it.
void shutdown_after_datagram_error(bool taken) {
  int kq = new_kqueue();
  if (kq < 0) return;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t len = sizeof addr;
  int peer = socket(AF_INET, SOCK_DGRAM, 0);
  check(bind(peer, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0 &&
            getsockname(peer, reinterpret_cast<sockaddr*>(&addr), &len) == 0,
        "datagram shutdown: peer");
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
  check(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0, "datagram shutdown: connect");
  close(peer);
  Event64 read_on{static_cast<uint64_t>(fd), EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, 0, {}};
  check(kevent64_call(kq, &read_on, 1, nullptr, 0, 0) == 0, "datagram shutdown: add read");
  check(send(fd, "a", 1, 0) == 1, "datagram shutdown: send");
  usleep(200000);  // the error activates the filter
  char buf[8];
  if (taken) check(recv(fd, buf, sizeof buf, 0) < 0 && errno == ECONNREFUSED, "datagram shutdown: taken");
  shutdown(fd, SHUT_RDWR);
  Event64 ev[2]{};
  int n = kevent64_call(kq, nullptr, 0, ev, 2, 1000);
  check(n == 1 && ev[0].filter == EVFILT_READ && (ev[0].flags & EV_EOF),
        taken ? "datagram shutdown: the end, the error taken" : "datagram shutdown: the end, the error pending");
  fd_closed(fd);
  close(fd);
}

void stream_error_is_the_end() {
  int kq = new_kqueue();
  if (kq < 0) return;
  sockaddr_in addr{};
  int ls = listener(&addr);
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  check(connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0, "stream error: connect");
  int peer = accept(ls, nullptr, nullptr);
  Event64 read_on{static_cast<uint64_t>(fd), EVFILT_READ, EV_ADD, 0, 0, 0, {}};
  check(kevent64_call(kq, &read_on, 1, nullptr, 0, 0) == 0, "stream error: add read");
  linger reset{1, 0};
  setsockopt(peer, SOL_SOCKET, SO_LINGER, &reset, sizeof reset);
  close(peer);
  Event64 ev[2]{};
  int n = kevent64_call(kq, nullptr, 0, ev, 2, 1000);
  check(n == 1 && (ev[0].flags & EV_EOF), "stream error: a reset is the end");
  int other = new_kqueue();
  if (other < 0) return;
  Event64 except_on{static_cast<uint64_t>(fd), EVFILT_EXCEPT, EV_ADD, 0, 0, 0, {}};
  n = kevent64_call(other, &except_on, 1, ev, 2, 1000);
  check(n == 1 && (ev[0].flags & EV_EOF), "stream error: except, a reset is the end");
  int state = new_kqueue();
  if (state < 0) return;
  socket_connecting(fd);
  Event64 state_on{static_cast<uint64_t>(fd), EVFILT_SOCK, EV_ADD, kDisconnected, 0, 0, {}};
  n = kevent64_call(state, &state_on, 1, ev, 2, 1000);
  check(n == 1 && ev[0].fflags == kDisconnected, "stream error: a reset disconnects");
  fd_closed(fd);
  close(fd);
  close(ls);

  // Nobody listens at the address any more.
  fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
  int r = connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
  check(r < 0 && (errno == EINPROGRESS || errno == ECONNREFUSED), "stream error: connect again");
  int refused = new_kqueue();
  if (refused < 0) return;
  Event64 connected_on{static_cast<uint64_t>(fd), EVFILT_WRITE, EV_ADD, 0, 0, 0, {}};
  n = kevent64_call(refused, &connected_on, 1, ev, 2, 1000);
  check(n == 1 && (ev[0].flags & EV_EOF), "stream error: a refused connect is the end");
  fd_closed(fd);
  close(fd);

  int p[2];
  check(pipe(p) == 0, "pipe error: pipe");
  Event64 write_on{static_cast<uint64_t>(p[1]), EVFILT_WRITE, EV_ADD, 0, 0, 0, {}};
  close(p[0]);
  n = kevent64_call(kq, &write_on, 1, ev, 2, 1000);
  check(n == 1 && ev[0].filter == EVFILT_WRITE && (ev[0].flags & EV_EOF),
        "pipe error: no reader is the end");
  fd_closed(p[1]);
  close(p[1]);
}

}  // namespace

bool waiting_socket_filters() {
  stale_entry_arms_after_connect_elsewhere();
  stale_entry_arms_after_listen_elsewhere();
  control_socket_stays_quiet();
  unconnected_socket_stays_quiet();
  connect_after_arming_registers_once();
  datagram_error_is_no_end(EV_ADD);
  datagram_error_is_no_end(EV_ADD | EV_CLEAR);
  datagram_error_does_not_disconnect(EV_ADD);
  datagram_error_does_not_disconnect(EV_ADD | EV_CLEAR);
  shutdown_after_datagram_error(false);
  shutdown_after_datagram_error(true);
  stream_error_is_the_end();
  return g_failures == 0;
}
}  // namespace kevent
}  // namespace idroid

int main() {
  alarm(30);
  if (!idroid::kevent::waiting_socket_filters()) {
    puts("keventwaitingtest: FAIL");
    return 1;
  }
  puts("keventwaitingtest: all ok");
  return 0;
}
