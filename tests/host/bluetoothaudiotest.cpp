// SPDX-License-Identifier: GPL-3.0-or-later

// Two guest roles with the kernel's fileport relay, no firmware or radio.
// Build the guest requests by ABI offset, independently of the kernel structs.
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../../kernel/bluetooth_audio.h"
#include "../../kernel/darwin.h"
#include "../../kernel/fileport.h"
#include "../../kernel/gen/trap_names.inc"
#include "../../kernel/ipc.h"
#include "../../kernel/log.h"
#include "../../kernel/shm.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"

namespace idroid {
bool thread_ending() { return false; }
extern "C" int idroid_guest_write(void* dst, const void* src, size_t n) {
  memcpy(dst, src, n);
  return 0;
}
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(t, attr, fn, arg);
}
namespace kevent {
void fd_duplicated(int, int) {}
void fd_gone(int) {}
}
namespace iosurface { void port_gone(uint32_t) {} }
namespace trap {
struct RecordedCloexec {
  int fd;
  int flags;
  int in_flight_depth;
};
static int g_in_flight_cloexec = 0;
static std::vector<RecordedCloexec> g_recorded_cloexec;
void begin_in_flight_cloexec() { ++g_in_flight_cloexec; }
void end_in_flight_cloexec() {
  assert(g_in_flight_cloexec > 0);
  --g_in_flight_cloexec;
}
void record_exec_cloexec(int fd) {
  g_recorded_cloexec.push_back({fd, fcntl(fd, F_GETFD), g_in_flight_cloexec});
}
void necp_duplicated(int, int, bool, bool) {}
void net_fd_closed(int fd) { bluetooth::audio::closed(fd); }
bool copy_in(void* to, uint64_t from, size_t size) {
  if (!from) return false;
  memcpy(to, reinterpret_cast<void*>(from), size);
  return true;
}
bool copy_out(uint64_t to, const void* from, size_t size) {
  if (!to) return false;
  memcpy(reinterpret_cast<void*>(to), from, size);
  return true;
}
}
namespace vm {
int map_anon(uint64_t* addr, uint64_t size, uint64_t, uint32_t, int prot) {
  void* p = mmap(nullptr, size, prot, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
  *addr = reinterpret_cast<uint64_t>(p);
  return p == MAP_FAILED;
}
int deallocate(uint64_t addr, uint64_t size) { return munmap(reinterpret_cast<void*>(addr), size); }
}
}  // namespace idroid

using namespace idroid;
using namespace idroid::gen;
namespace audio = idroid::bluetooth::audio;
namespace d = idroid::darwin;
using Id = std::array<uint8_t, 16>;
constexpr const char* server = "/usr/sbin/bluetoothd";
constexpr const char* client = "/usr/libexec/audiomxd";

// Deterministic EINTR fault injection for Channel::sync() send/recv (works under -static).
static std::atomic<int> g_inject_send_eintr{0};
static std::atomic<int> g_inject_recv_eintr{0};
static std::atomic<int> g_send_eintr_hits{0};
static std::atomic<int> g_recv_eintr_hits{0};

extern "C" ssize_t send(int fd, const void* buf, size_t len, int flags) {
  int left = g_inject_send_eintr.load(std::memory_order_acquire);
  if (left > 0 && g_inject_send_eintr.fetch_sub(1, std::memory_order_acq_rel) > 0) {
    g_send_eintr_hits.fetch_add(1, std::memory_order_acq_rel);
    errno = EINTR;
    return -1;
  }
  return syscall(SYS_sendto, fd, buf, len, flags, nullptr, 0);
}

extern "C" ssize_t recv(int fd, void* buf, size_t len, int flags) {
  int left = g_inject_recv_eintr.load(std::memory_order_acquire);
  if (left > 0 && g_inject_recv_eintr.fetch_sub(1, std::memory_order_acq_rel) > 0) {
    g_recv_eintr_hits.fetch_add(1, std::memory_order_acq_rel);
    errno = EINTR;
    return -1;
  }
  return syscall(SYS_recvfrom, fd, buf, len, flags, nullptr, 0);
}

static uint64_t ptr(void* p) { return reinterpret_cast<uint64_t>(p); }

template <class T> static void put(uint8_t* p, size_t offset, T v) {
  memcpy(p + offset, &v, sizeof v);
}

template <class T> static T get(uint8_t* p, size_t offset) {
  T v;
  memcpy(&v, p + offset, sizeof v);
  return v;
}

static int invoke(const char* role, int n, uint64_t a = 0, uint64_t b = 0, uint64_t c = 0,
                  uint64_t d = 0, uint64_t e = 0) {
  uint64_t args[] = {a,b,c,d,e};
  trap::Sys result;
  assert(audio::call(role, n, args, &result));
  return result.err ? -result.err : static_cast<int>(result.v0);
}

static void drop(int fd) {
  audio::closed(fd);
  assert(close(fd) == 0);
}

static int connect(const char* role, unsigned port, const Id& id, Id key) {
  uint8_t req[72]{};
  put(req, 0, 1u);
  put(req, 8, UINT32_MAX);
  put(req, 12, uint16_t(port));
  put(req, 14, id);
  put(req, 32, ptr(&key));
  put(req, 40, 16u);
  return invoke(role, B___channel_open, ptr(req), sizeof req);
}

static uint8_t* rings(const char* role, int fd) {
  uint8_t data[384]{};
  assert(invoke(role, B___channel_get_info, fd, ptr(data), 383) == -d::EINVAL_);
  assert(invoke(role, B___channel_get_info, fd, ptr(data), 384) == 0);
  auto* mem = get<uint8_t*>(data, 288);
  assert(mem && get<unsigned>(mem, 4) >> 31);
  return mem;
}

static void transfer(const char* role, int fd, uint8_t* mem, bool transmit, uint32_t tag) {
  uint64_t base = get<uint64_t>(mem, transmit ? 368 : 384);
  auto* ring = mem + base;
  unsigned head = get<unsigned>(ring, 0), slots = get<unsigned>(ring, 12);
  assert(slots == 8 && head < slots);
  auto* desc = ring + get<uint64_t>(ring, 56);
  unsigned index = get<unsigned>(desc, 8 * head);
  auto* md = ring + get<uint64_t>(ring, 48) + index * get<uint16_t>(ring, 24);
  auto* buf = ring + get<uint64_t>(ring, 32) + get<unsigned>(md, 68) * get<unsigned>(ring, 16);
  if (transmit) {
    assert(head != get<unsigned>(ring, 4));
    put(buf, 0, tag);
    put(md, 32, 4u);
    put(md, 84, 4u);
  } else {
    pollfd p{fd, POLLIN, 0};
    assert(poll(&p, 1, 3000) == 1);
    assert(invoke(role, B___channel_sync, fd, 1) == 0);
    assert(head != get<unsigned>(ring, 4) && get<unsigned>(md, 32) == 4);
    assert(get<unsigned>(buf, 0) == tag);
  }
  put(ring, 0, (head + 1) % slots);
  if (transmit) {
    if (tag == 1) {
      put(md, 32, 2049u);
      assert(invoke(role, B___channel_sync, fd, 0) == -d::EINVAL_);
      put(md, 32, 4u);
    }
    assert(invoke(role, B___channel_sync, fd, 0) == 0);
  }
}

static Id round_trip(int controller, Id provider, Id previous, int pid) {
  Id instance{};
  assert(invoke(server, B___nexus_create, controller, ptr(&provider), 16, ptr(&instance), 16) == 0);
  assert(instance != previous && instance != Id{});
  Id keys[2]{{1}, {2}};
  for (unsigned i = 0; i < 2; ++i) {
    uint8_t binding[56]{};
    put(binding, 0, instance);
    put(binding, 16, uint16_t(i));
    put(binding, 20, 4u);
    put(binding, 40, ptr(&keys[i]));
    put(binding, 48, 16u);
    assert(invoke(server, B___nexus_set_opt, controller, 21, ptr(binding), 56) == 0);
  }
  assert(connect(server, 1, previous, keys[1]) == -d::EACCES_);
  assert(connect(client, 0, instance, keys[1]) == -d::EACCES_);
  assert(connect(client, 1, instance, keys[1]) == -d::ENOTSUP_);

  trap::g_recorded_cloexec.clear();
  int fd = connect(server, 1, instance, keys[1]);
  assert(fd >= 0);
  assert(fcntl(fd, F_GETFD) == FD_CLOEXEC);
  assert(trap::g_in_flight_cloexec == 0);
  assert(trap::g_recorded_cloexec.size() == 1 &&
         trap::g_recorded_cloexec[0].fd == fd &&
         trap::g_recorded_cloexec[0].flags == FD_CLOEXEC &&
         trap::g_recorded_cloexec[0].in_flight_depth > 0);
  uint8_t* mem = rings(server, fd);
  assert(invoke(server, B___channel_sync, fd, 3) == -d::EINVAL_);
  int task = ipc::task_create_for_spawn(pid, ipc::current_task());
  assert(task >= 0);
  fileport::before_fork();
  pid_t child = fork();
  if (!child) audio::reset_after_fork();
  fileport::after_fork(child == 0);
  assert(child >= 0);
  if (!child) {
    // Simulate CLOEXEC_DEFAULT before opening the client's own channel.
    assert(invoke(server, B___channel_sync, fd, 0) == -d::EBADF_);
    assert(invoke(server, B___nexus_destroy, controller, ptr(&instance), 16) == -d::EBADF_);
    drop(fd);
    drop(controller);
    ipc::become_task(task);
    trap::g_recorded_cloexec.clear();
    fd = connect(client, 0, instance, keys[0]);
    assert(fd >= 0);
    assert(fcntl(fd, F_GETFD) == FD_CLOEXEC);
    assert(trap::g_recorded_cloexec.size() == 1 &&
           trap::g_recorded_cloexec[0].fd == fd &&
           trap::g_recorded_cloexec[0].flags == FD_CLOEXEC);
    mem = rings(client, fd);
    for (unsigned i = 1; i <= 24; ++i) {
      transfer(client, fd, mem, true, i);
      transfer(client, fd, mem, false, i + 42);
    }
    drop(fd);
    _exit(0);
  }
  for (unsigned i = 1; i <= 24; ++i) {
    transfer(server, fd, mem, false, i);
    transfer(server, fd, mem, true, i + 42);
  }
  int status = 0;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  drop(fd);
  // Closing the server channel without destroying the nexus must release pipe->receiver so
  // a client gets ENOENT (never a dead peer) and the server can reopen on the same instance.
  assert(connect(client, 0, instance, keys[0]) == -d::ENOENT_);
  fd = connect(server, 1, instance, keys[1]);
  assert(fd >= 0);
  mem = rings(server, fd);
  task = ipc::task_create_for_spawn(pid + 10, ipc::current_task());
  assert(task >= 0);
  fileport::before_fork();
  child = fork();
  if (!child) audio::reset_after_fork();
  fileport::after_fork(child == 0);
  assert(child >= 0);
  if (!child) {
    drop(fd);
    drop(controller);
    ipc::become_task(task);
    fd = connect(client, 0, instance, keys[0]);
    assert(fd >= 0);
    mem = rings(client, fd);
    transfer(client, fd, mem, true, 99);
    drop(fd);
    _exit(0);
  }
  transfer(server, fd, mem, false, 99);
  status = 0;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  drop(fd);
  assert(invoke(server, B___nexus_destroy, controller, ptr(&instance), 16) == 0);
  assert(connect(server, 1, instance, keys[1]) == -d::EACCES_);
  return instance;
}

static void stage_tx(uint8_t* mem, unsigned slot, uint32_t len, uint32_t tag) {
  auto* ring = mem + get<uint64_t>(mem, 368);
  auto* desc = ring + get<uint64_t>(ring, 56);
  unsigned index = get<unsigned>(desc, 8 * slot);
  auto* md = ring + get<uint64_t>(ring, 48) + index * get<uint16_t>(ring, 24);
  auto* buf = ring + get<uint64_t>(ring, 32) + get<unsigned>(md, 68) * get<unsigned>(ring, 16);
  put(buf, 0, tag);
  put(md, 32, len);
  put(md, 80, 0u);
  put(md, 84, len);
}

static void check_partial_sync(int controller, Id provider, Id previous, int pid) {
  Id instance{};
  assert(invoke(server, B___nexus_create, controller, ptr(&provider), 16, ptr(&instance), 16) == 0);
  assert(instance != previous && instance != Id{});
  Id keys[2]{{3}, {4}};
  for (unsigned i = 0; i < 2; ++i) {
    uint8_t binding[56]{};
    put(binding, 0, instance);
    put(binding, 16, uint16_t(i));
    put(binding, 20, 4u);
    put(binding, 40, ptr(&keys[i]));
    put(binding, 48, 16u);
    assert(invoke(server, B___nexus_set_opt, controller, 21, ptr(binding), 56) == 0);
  }
  int sfd = connect(server, 1, instance, keys[1]);
  assert(sfd >= 0);
  int small_buf = 8192;
  setsockopt(sfd, SOL_SOCKET, SO_RCVBUF, &small_buf, sizeof small_buf);
  uint8_t* smem = rings(server, sfd);
  int gate[2];
  assert(pipe(gate) == 0);
  int task = ipc::task_create_for_spawn(pid, ipc::current_task());
  assert(task >= 0);
  fileport::before_fork();
  pid_t child = fork();
  if (!child) audio::reset_after_fork();
  fileport::after_fork(child == 0);
  assert(child >= 0);
  if (!child) {
    close(gate[0]);
    drop(sfd);
    drop(controller);
    ipc::become_task(task);
    int cfd = connect(client, 0, instance, keys[0]);
    assert(cfd >= 0);
    setsockopt(cfd, SOL_SOCKET, SO_SNDBUF, &small_buf, sizeof small_buf);
    uint8_t* cmem = rings(client, cfd);
    // Queue 2 TX slots: slot 0 valid, slot 1 invalid length -> partial TX must flush cursor.
    auto* tx = cmem + get<uint64_t>(cmem, 368);
    unsigned slots = get<unsigned>(tx, 12);
    unsigned head = get<unsigned>(tx, 0);
    assert(head == 0 && slots == 8);
    stage_tx(cmem, 0, 4u, 0x11111111u);
    stage_tx(cmem, 1, 2049u, 0x22222222u);
    put(tx, 0, 2u);
    assert(invoke(client, B___channel_sync, cfd, 0) == -d::EINVAL_);
    assert(get<unsigned>(tx, 4) == 0u && get<unsigned>(tx, 8) == 1u);
    stage_tx(cmem, 1, 4u, 0x22222222u);
    assert(invoke(client, B___channel_sync, cfd, 0) == 0);
    assert(get<unsigned>(tx, 4) == 1u && get<unsigned>(tx, 8) == 2u);
    // Let the server verify those two packets arrived once each, then stop reading.
    uint8_t done = 1;
    assert(write(gate[1], &done, 1) == 1);
    // Exercise backpressure: fill the seqpacket buffer until EAGAIN and verify cursor
    // advances by the exact number of packets transmitted before EAGAIN.
    unsigned cur = 2u, sent = 0;
    bool hit_eagain = false;
    for (unsigned round = 0; round < 2048; ++round) {
      unsigned s0 = cur % slots, s1 = (cur + 1) % slots;
      stage_tx(cmem, s0, 2048u, 0xA0000000u + sent);
      stage_tx(cmem, s1, 2048u, 0xA0000000u + sent + 1);
      put(tx, 0, (cur + 2) % slots);
      int rc = invoke(client, B___channel_sync, cfd, 0);
      unsigned ktail = get<unsigned>(tx, 8);
      unsigned moved = (ktail + slots - cur) % slots;
      assert(get<unsigned>(tx, 4) == (ktail + slots - 1) % slots);
      if (rc == 0) {
        assert(moved == 2);
        sent += 2;
        cur = ktail;
        continue;
      }
      assert(rc == -d::EAGAIN_);
      assert(moved <= 1);
      sent += moved;
      cur = ktail;
      hit_eagain = true;
      break;
    }
    assert(hit_eagain && sent > 0);
    // Tell the server how many packets our TX cursor reports transmitted, then stop sending.
    uint32_t tx_sent = sent;
    assert(write(gate[1], &tx_sent, sizeof tx_sent) == sizeof tx_sent);
    close(gate[1]);
    pollfd p{cfd, POLLIN | POLLHUP, 0};
    assert(poll(&p, 1, 3000) == 1 && (p.revents & POLLIN));
    // Give the server's close() a moment to pair with the queued packet in one sync(1).
    for (int i = 0; i < 100; ++i) {
      pollfd h{cfd, POLLHUP, 0};
      if (poll(&h, 1, 5) > 0 && (h.revents & POLLHUP)) break;
    }
    auto* rx = cmem + get<uint64_t>(cmem, 384);
    assert(invoke(client, B___channel_sync, cfd, 1) == -d::EPIPE_);
    assert(get<unsigned>(rx, 4) == 1u && get<unsigned>(rx, 8) == 0u);
    auto* rdesc = rx + get<uint64_t>(rx, 56);
    unsigned ridx = get<unsigned>(rdesc, 0);
    auto* rmd = rx + get<uint64_t>(rx, 48) + ridx * get<uint16_t>(rx, 24);
    auto* rbuf = rx + get<uint64_t>(rx, 32) + get<unsigned>(rmd, 68) * get<unsigned>(rx, 16);
    assert(get<unsigned>(rmd, 32) == 4u && get<unsigned>(rbuf, 0) == 0x33333333u);
    // Releasing the received slot must also advance ktail even when recv hits EPIPE.
    put(rx, 0, 1u);
    assert(invoke(client, B___channel_sync, cfd, 1) == -d::EPIPE_);
    assert(get<unsigned>(rx, 4) == 1u && get<unsigned>(rx, 8) == 1u);
    drop(cfd);
    _exit(0);
  }
  close(gate[1]);
  uint8_t step = 0;
  assert(read(gate[0], &step, 1) == 1);
  // Drain the first two packets and confirm slot 0 was not duplicated on retry.
  auto* srx = smem + get<uint64_t>(smem, 384);
  unsigned sslots = get<unsigned>(srx, 12);
  unsigned sread = 0;
  uint32_t expected[2] = {0x11111111u, 0x22222222u};
  while (sread < 2) {
    pollfd p{sfd, POLLIN, 0};
    assert(poll(&p, 1, 3000) == 1);
    assert(invoke(server, B___channel_sync, sfd, 1) == 0);
    unsigned rhead = get<unsigned>(srx, 0), khead = get<unsigned>(srx, 4);
    while (rhead != khead && sread < 2) {
      auto* sdesc = srx + get<uint64_t>(srx, 56);
      unsigned idx = get<unsigned>(sdesc, 8 * rhead);
      auto* smd = srx + get<uint64_t>(srx, 48) + idx * get<uint16_t>(srx, 24);
      auto* sbuf = srx + get<uint64_t>(srx, 32) + get<unsigned>(smd, 68) * get<unsigned>(srx, 16);
      assert(get<unsigned>(smd, 32) == 4u && get<unsigned>(sbuf, 0) == expected[sread]);
      rhead = (rhead + 1) % sslots;
      ++sread;
    }
    put(srx, 0, rhead);
    assert(invoke(server, B___channel_sync, sfd, 1) == 0);
  }
  // Wait until the child fills the socket buffer, then drain every queued packet and
  // confirm the server received the exact count the child's TX cursor reported. Draining
  // also empties sfd's receive queue so drop(sfd) sends clean EOF rather than ECONNRESET.
  uint32_t expected_sent = 0;
  assert(read(gate[0], &expected_sent, sizeof expected_sent) == sizeof expected_sent);
  close(gate[0]);
  unsigned drained = 0;
  for (;;) {
    assert(invoke(server, B___channel_sync, sfd, 1) == 0);
    unsigned rhead = get<unsigned>(srx, 0), khead = get<unsigned>(srx, 4);
    if (rhead == khead) {
      pollfd p{sfd, POLLIN, 0};
      int wait_ms = drained < expected_sent ? 3000 : 20;
      int pr = poll(&p, 1, wait_ms);
      if (pr == 0) break;
      assert(pr == 1 && (p.revents & POLLIN));
      continue;
    }
    while (rhead != khead) {
      auto* sdesc = srx + get<uint64_t>(srx, 56);
      unsigned idx = get<unsigned>(sdesc, 8 * rhead);
      auto* smd = srx + get<uint64_t>(srx, 48) + idx * get<uint16_t>(srx, 24);
      auto* sbuf = srx + get<uint64_t>(srx, 32) + get<unsigned>(smd, 68) * get<unsigned>(srx, 16);
      assert(get<unsigned>(smd, 32) == 2048u && get<unsigned>(sbuf, 0) == 0xA0000000u + drained);
      rhead = (rhead + 1) % sslots;
      ++drained;
    }
    put(srx, 0, rhead);
  }
  assert(drained == expected_sent);
  auto* stx = smem + get<uint64_t>(smem, 368);
  stage_tx(smem, 0, 4u, 0x33333333u);
  put(stx, 0, 1u);
  assert(invoke(server, B___channel_sync, sfd, 0) == 0);
  drop(sfd);
  int status = 0;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  assert(invoke(server, B___nexus_destroy, controller, ptr(&instance), 16) == 0);
}

static void check_eintr_retry(int controller, Id provider, const Id& previous, int pid) {
  Id instance{};
  assert(invoke(server, B___nexus_create, controller, ptr(&provider), 16, ptr(&instance), 16) == 0);
  assert(instance != Id{} && instance != previous);
  Id keys[2]{};
  for (unsigned port = 0; port < 2; ++port) {
    keys[port][0] = static_cast<uint8_t>(port + 21);
    uint8_t binding[56]{};
    put(binding, 0, instance);
    put(binding, 16, uint16_t(port));
    put(binding, 20, 4u);
    put(binding, 40, ptr(&keys[port]));
    put(binding, 48, 16u);
    assert(invoke(server, B___nexus_set_opt, controller, 21, ptr(binding), 56) == 0);
  }
  int sfd = connect(server, 1, instance, keys[1]);
  assert(sfd >= 0);
  uint8_t* smem = rings(server, sfd);
  int task = ipc::task_create_for_spawn(pid, ipc::current_task());
  assert(task >= 0);
  fileport::before_fork();
  pid_t child = fork();
  if (!child) audio::reset_after_fork();
  fileport::after_fork(child == 0);
  assert(child >= 0);
  if (!child) {
    drop(sfd);
    drop(controller);
    ipc::become_task(task);
    int cfd = connect(client, 0, instance, keys[0]);
    assert(cfd >= 0);
    uint8_t* cmem = rings(client, cfd);
    auto* tx = cmem + get<uint64_t>(cmem, 368);
    stage_tx(cmem, 0, 4u, 0xE1770001u);
    put(tx, 0, 1u);
    g_send_eintr_hits.store(0, std::memory_order_release);
    g_inject_send_eintr.store(2, std::memory_order_release);
    assert(invoke(client, B___channel_sync, cfd, 0) == 0);
    assert(g_send_eintr_hits.load(std::memory_order_acquire) == 2);
    assert(get<unsigned>(tx, 4) == 0u && get<unsigned>(tx, 8) == 1u);
    drop(cfd);
    _exit(0);
  }
  pollfd p{sfd, POLLIN, 0};
  assert(poll(&p, 1, 3000) == 1 && (p.revents & POLLIN));
  auto* srx = smem + get<uint64_t>(smem, 384);
  g_recv_eintr_hits.store(0, std::memory_order_release);
  g_inject_recv_eintr.store(2, std::memory_order_release);
  assert(invoke(server, B___channel_sync, sfd, 1) == 0);
  assert(g_recv_eintr_hits.load(std::memory_order_acquire) == 2);
  assert(get<unsigned>(srx, 4) == 1u && get<unsigned>(srx, 8) == 0u);
  auto* sdesc = srx + get<uint64_t>(srx, 56);
  unsigned idx = get<unsigned>(sdesc, 0);
  auto* smd = srx + get<uint64_t>(srx, 48) + idx * get<uint16_t>(srx, 24);
  auto* sbuf = srx + get<uint64_t>(srx, 32) + get<unsigned>(smd, 68) * get<unsigned>(srx, 16);
  assert(get<unsigned>(smd, 32) == 4u && get<unsigned>(sbuf, 0) == 0xE1770001u);
  int status = 0;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
  drop(sfd);
  assert(invoke(server, B___nexus_destroy, controller, ptr(&instance), 16) == 0);
}

int main() {
  rlimit was, now;
  assert(fileport::raise_open_files(was, now));
  shm::init();
  log_init();
  ipc::init(100);
  fileport::init(false);
  uint64_t none[5]{};
  trap::Sys result;
  assert(!audio::call(server, B___nexus_open, none, &result));
  audio::init();
  assert(!audio::call("/tmp/bluetoothd", B___nexus_open, none, &result));
  uint32_t init[4] = {1};
  trap::g_recorded_cloexec.clear();
  assert(invoke(server, B___nexus_open, ptr(init), 8) == -d::EINVAL_);
  assert(trap::g_in_flight_cloexec == 0 && trap::g_recorded_cloexec.empty());
  int controller = invoke(server, B___nexus_open, ptr(init), sizeof init);
  assert(controller >= 0);
  assert(fcntl(controller, F_GETFD) == FD_CLOEXEC);
  assert(trap::g_in_flight_cloexec == 0);
  assert(trap::g_recorded_cloexec.size() == 1 &&
         trap::g_recorded_cloexec[0].fd == controller &&
         trap::g_recorded_cloexec[0].flags == FD_CLOEXEC &&
         trap::g_recorded_cloexec[0].in_flight_depth > 0);
  uint32_t reg[64] = {1, 0x41f};
  reg[38] = reg[39] = 1;
  reg[40] = reg[41] = 8;
  Id provider{};
  assert(invoke(server, B___nexus_register, controller, ptr(reg), sizeof reg, ptr(&provider), 16) == -d::ENOTSUP_);
  reg[42] = 2048;
  assert(invoke(server, B___nexus_register, controller + 100, ptr(reg), sizeof reg, ptr(&provider), 16)
         == -d::EBADF_);
  assert(invoke(server, B___nexus_register, controller, ptr(reg), sizeof reg, ptr(&provider), 16) == 0);
  Id first = round_trip(controller, provider, {}, 101);
  Id second = round_trip(controller, provider, first, 102);
  check_partial_sync(controller, provider, second, 103);
  check_eintr_retry(controller, provider, second, 104);
  assert(invoke(server, B___nexus_deregister, controller, ptr(&provider), 16) == 0);
  drop(controller);
  assert(invoke(server, B___nexus_register, controller, ptr(reg), sizeof reg, ptr(&provider), 16)
         == -d::EBADF_);
  puts("bluetoothaudiotest: ok");
  fflush(stdout);
  _exit(0);
}
