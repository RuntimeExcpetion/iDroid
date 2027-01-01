// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of System V message queues (kernel/sysv_msg.cpp): queue creation and
// permissions, send/receive ordering and msgtyp selection, MSG_NOERROR truncation,
// queue byte/count limits, IPC_STAT/IPC_SET/IPC_RMID, EFAULT, blocking senders and
// receivers (including removal), and table capacity.
//   scripts/test-host.sh
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

#include "../../kernel/darwin.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/signals.h"
#include "../../kernel/sysv_msg.h"

namespace idroid {
unsigned g_log_mask = 0;
static proc::Cred g_cred{1000, 1000, 1000, 1000, 1000, 1000};
static int32_t g_pid = 100;
static bool g_proc_ending = false;
static bool g_thread_ending = false;
static bool g_fail_copy_in = false;
static bool g_fail_copy_out = false;
static std::atomic<bool> g_sig_pending{false};
static ThreadHost g_thread{};

bool thread_ending() { return g_thread_ending; }
ThreadHost* current_thread() { return &g_thread; }
bool guest_signal_has_pending(ThreadHost*) { return g_sig_pending.load(std::memory_order_relaxed); }

namespace proc {
Cred& cred() { return g_cred; }
int32_t self_pid() { return g_pid; }
bool ending() { return g_proc_ending; }
}  // namespace proc

namespace trap {
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (g_fail_copy_in || !src) return false;
  memcpy(dst, reinterpret_cast<const void*>(src), n);
  return true;
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (g_fail_copy_out || !dst) return false;
  memcpy(reinterpret_cast<void*>(dst), src, n);
  return true;
}
}  // namespace trap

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

using namespace idroid;
namespace d = darwin;
namespace sm = sysv_msg;

namespace {

constexpr int kCreate = 01000, kExclusive = 02000, kNowait = 04000, kNoerror = 010000;
enum Command { Remove, Set, Stat };

#pragma pack(push, 4)
struct Info {
  uint32_t uid, gid, cuid, cgid;
  uint16_t mode, seq;
  int32_t key;
  int32_t first, last;
  uint64_t cbytes, qnum, qbytes;
  int32_t lspid, lrpid;
  int64_t stime;
  int32_t pad1;
  int64_t rtime;
  int32_t pad2;
  int64_t ctime;
  int32_t pad3;
  int32_t pad4[4];
};
#pragma pack(pop)
static_assert(sizeof(Info) == 116);

struct Msg {
  int64_t type;
  char text[16384];
};

int g_failures = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++g_failures;
  } else {
    printf("ok %s\n", what);
  }
}

void reset_identity(uint32_t uid = 1000, uint32_t gid = 1000, int32_t pid = 100) {
  g_cred = {uid, uid, uid, gid, gid, gid};
  g_pid = pid;
  g_proc_ending = false;
  g_thread_ending = false;
  g_fail_copy_in = false;
  g_fail_copy_out = false;
  g_sig_pending.store(false, std::memory_order_relaxed);
  __atomic_store_n(&g_thread.location_wait, nullptr, __ATOMIC_RELEASE);
}

void wait_for_waiter(ThreadHost& th) {
  for (int i = 0; i < 200 && !__atomic_load_n(&th.location_wait, __ATOMIC_ACQUIRE); ++i)
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
}

uint64_t ptr(const void* p) { return reinterpret_cast<uint64_t>(p); }

void test_get_and_permissions() {
  reset_identity(1000, 1000, 101);
  check(sm::get(0x1111, 0600).err == d::ENOENT_, "get missing key returns ENOENT");
  auto p1 = sm::get(0, 0600);
  auto p2 = sm::get(0, 0600);
  check(!p1.err && !p2.err && p1.v0 != p2.v0, "IPC_PRIVATE creates distinct queues");

  auto r = sm::get(0x2001, kCreate | kExclusive | 0640);
  check(!r.err, "get creates keyed queue");
  int id = static_cast<int>(r.v0);
  check(sm::get(0x2001, kCreate | kExclusive | 0600).err == d::EEXIST_,
        "IPC_CREAT|IPC_EXCL fails with EEXIST");
  check(sm::get(0x2001, 0400).v0 == static_cast<uint64_t>(id),
        "get with read flags opens existing queue");

  reset_identity(2000, 1000, 102);
  check(!sm::get(0x2001, 0400).err, "group member can open read-only");
  check(sm::get(0x2001, 0600).err == d::EACCES_, "group member denied write access");
  Info group_st{};
  check(!sm::control(id, Stat, ptr(&group_st)).err, "group member can IPC_STAT");
  check(sm::control(id, Remove, 0).err == d::EPERM_, "non-owner denied IPC_RMID");

  reset_identity(0, 0, 1);
  Info st{};
  check(!sm::control(id, Stat, ptr(&st)).err && st.mode == 0640,
        "root can stat the queue");

  reset_identity(1000, 1000, 101);
  check(!sm::control(id, Remove, 0).err, "owner removes queue");
  check(!sm::control(static_cast<int>(p1.v0), Remove, 0).err, "remove p1");
  check(!sm::control(static_cast<int>(p2.v0), Remove, 0).err, "remove p2");
  check(sm::control(id, Stat, ptr(&st)).err == d::EINVAL_, "stale id returns EINVAL");
}

void test_send_receive_and_types() {
  reset_identity(1000, 1000, 200);
  int id = static_cast<int>(sm::get(0x2002, kCreate | 0600).v0);
  Msg in{}, out{};

  in.type = 0;
  strcpy(in.text, "bad");
  check(sm::send(id, ptr(&in), 3, 0).err == d::EINVAL_, "type 0 send returns EINVAL");

  in.type = 10;
  strcpy(in.text, "hello");
  check(!sm::send(id, ptr(&in), 5, 0).err, "send type 10");
  in.type = 20;
  strcpy(in.text, "world!");
  check(!sm::send(id, ptr(&in), 6, 0).err, "send type 20");
  in.type = 15;
  strcpy(in.text, "mid");
  check(!sm::send(id, ptr(&in), 3, 0).err, "send type 15");

  Info st{};
  check(!sm::control(id, Stat, ptr(&st)).err && st.qnum == 3 && st.cbytes == 14 &&
            st.lspid == 200 && st.key == 0x2002,
        "IPC_STAT reports queue contents");

  memset(&out, 0, sizeof out);
  check(sm::receive(id, ptr(&out), sizeof out.text, 0, 0).v0 == 5 && out.type == 10 &&
            memcmp(out.text, "hello", 5) == 0,
        "receive type 0 returns first message");

  memset(&out, 0, sizeof out);
  check(sm::receive(id, ptr(&out), sizeof out.text, 15, 0).v0 == 3 && out.type == 15 &&
            memcmp(out.text, "mid", 3) == 0,
        "receive positive type selects that type");

  memset(&out, 0, sizeof out);
  check(sm::receive(id, ptr(&out), 3, 0, 0).err == d::E2BIG_, "small buffer without MSG_NOERROR is E2BIG");

  memset(&out, 0, sizeof out);
  check(sm::receive(id, ptr(&out), 3, -100, kNoerror).v0 == 3 && out.type == 20 &&
            memcmp(out.text, "wor", 3) == 0,
        "negative type picks lowest eligible type and truncates with MSG_NOERROR");

  check(sm::receive(id, ptr(&out), sizeof out.text, 0, kNowait).err == d::ENOMSG_,
        "empty queue with IPC_NOWAIT returns ENOMSG");

  // EFAULT paths.
  in.type = 1;
  g_fail_copy_in = true;
  check(sm::send(id, ptr(&in), 1, 0).err == d::EFAULT_, "send copy_in EFAULT");
  g_fail_copy_in = false;
  check(!sm::send(id, ptr(&in), 1, 0).err, "send one byte");
  g_fail_copy_out = true;
  check(sm::receive(id, ptr(&out), 10, 0, 0).err == d::EFAULT_, "receive copy_out EFAULT");
  g_fail_copy_out = false;
  check(sm::receive(id, ptr(&out), 10, 0, kNowait).err == d::ENOMSG_,
        "failed receive consumes the message");

  // Negative selectors take the first eligible message in queue order (XNU), not the
  // numerically smallest type.
  in.type = 20;
  strcpy(in.text, "twenty");
  check(!sm::send(id, ptr(&in), 6, 0).err, "send type 20 for selector test");
  in.type = 10;
  strcpy(in.text, "ten");
  check(!sm::send(id, ptr(&in), 3, 0).err, "send type 10 after type 20");
  memset(&out, 0, sizeof out);
  check(sm::receive(id, ptr(&out), sizeof out.text, -30, 0).v0 == 6 && out.type == 20,
        "negative selector takes the first eligible message");
  check(sm::receive(id, ptr(&out), sizeof out.text, 0, 0).v0 == 3 && out.type == 10,
        "remaining message is received next");

  // Queue byte limit and nowait.
  Info set{};
  set.uid = 1000;
  set.gid = 1000;
  set.mode = 0600;
  set.qbytes = 4;
  check(!sm::control(id, Set, ptr(&set)).err, "IPC_SET lowers qbytes");
  in.type = 2;
  strcpy(in.text, "12345");
  check(sm::send(id, ptr(&in), 5, kNowait).err == d::EINVAL_,
        "message larger than qbytes returns EINVAL");
  check(!sm::send(id, ptr(&in), 4, 0).err, "send fills queue to qbytes");
  check(sm::send(id, ptr(&in), 1, kNowait).err == d::EAGAIN_, "full queue returns EAGAIN");

  check(sm::control(id, Remove, 0).err == 0, "remove queue with queued message");
  check(sm::control(id, Stat, ptr(&st)).err == d::EINVAL_, "removed queue is gone");
}

void test_control_faults() {
  reset_identity(1000, 1000, 210);
  int id = static_cast<int>(sm::get(0x2003, kCreate | 0600).v0);

  g_fail_copy_out = true;
  Info st{};
  check(sm::control(id, Stat, ptr(&st)).err == d::EFAULT_, "IPC_STAT EFAULT");
  g_fail_copy_out = false;

  Info set{};
  set.uid = 1000;
  set.gid = 1234;
  set.mode = 0666;
  set.qbytes = 1024;
  g_fail_copy_in = true;
  check(sm::control(id, Set, ptr(&set)).err == d::EFAULT_, "IPC_SET EFAULT");
  g_fail_copy_in = false;
  check(!sm::control(id, Set, ptr(&set)).err, "IPC_SET reduces qbytes");
  Info got{};
  check(!sm::control(id, Stat, ptr(&got)).err && got.gid == 1234 && got.mode == 0666 &&
            got.qbytes == 1024,
        "IPC_SET updated permission and qbytes");

  set.qbytes = 2048;
  check(sm::control(id, Set, ptr(&set)).err == d::EPERM_,
        "unprivileged owner cannot increase qbytes");
  set.qbytes = 0;
  check(sm::control(id, Set, ptr(&set)).err == d::EINVAL_, "IPC_SET zero qbytes is EINVAL");
  reset_identity(0, 0, 1);
  set.qbytes = 4096;
  check(!sm::control(id, Set, ptr(&set)).err, "root may raise qbytes");
  check(!sm::control(id, Stat, ptr(&got)).err && got.qbytes == 2048,
        "root qbytes is clamped to MSGMNB");
  reset_identity(1000, 1000, 210);
  check(sm::control(id, 99, ptr(&got)).err == d::EINVAL_, "unknown command returns EINVAL");

  g_proc_ending = true;
  check(sm::control(id, Remove, 0).err == d::EINTR_, "control while ending returns EINTR");
  check(sm::send(id, ptr(&got), 1, 0).err == d::EINTR_, "send while ending returns EINTR");
  g_proc_ending = false;
  check(!sm::control(id, Remove, 0).err, "remove control queue");
}

void test_blocking() {
  reset_identity(1000, 1000, 300);
  int id = static_cast<int>(sm::get(0x2004, kCreate | 0600).v0);
  Msg in{}, out{};

  // A receiver blocks until a matching message arrives.
  std::atomic<int> recv_err{-1};
  std::atomic<long> recv_len{-1};
  std::thread t1([&] {
    Msg local{};
    auto r = sm::receive(id, ptr(&local), sizeof local.text, 7, 0);
    recv_err.store(r.err);
    recv_len.store(static_cast<long>(r.v0));
    if (!r.err && local.type == 7) memcpy(out.text, local.text, 3);
  });
  wait_for_waiter(g_thread);
  in.type = 7;
  strcpy(in.text, "abc");
  check(!sm::send(id, ptr(&in), 3, 0).err, "send wakes blocked receiver");
  t1.join();
  check(recv_err.load() == 0 && recv_len.load() == 3 && memcmp(out.text, "abc", 3) == 0,
        "blocked receiver gets the message");

  // A sender blocks on a full queue until a message is received.
  Info set{};
  set.uid = 1000;
  set.gid = 1000;
  set.mode = 0600;
  set.qbytes = 4;
  sm::control(id, Set, ptr(&set));
  in.type = 8;
  strcpy(in.text, "aaaa");
  check(!sm::send(id, ptr(&in), 4, 0).err, "fill queue");
  std::atomic<int> send_err{-1};
  std::thread t2([&] {
    Msg local{};
    local.type = 9;
    strcpy(local.text, "bb");
    send_err.store(sm::send(id, ptr(&local), 2, 0).err);
  });
  wait_for_waiter(g_thread);
  check(send_err.load() == -1 && __atomic_load_n(&g_thread.location_wait, __ATOMIC_ACQUIRE) != nullptr,
        "sender is blocked while queue is full");
  Msg got{};
  check(sm::receive(id, ptr(&got), sizeof got.text, 0, 0).v0 == 4, "receive frees queue space");
  t2.join();
  check(send_err.load() == 0, "blocked sender wakes and succeeds");

  // Removing the queue wakes blocked receivers with EIDRM (90).
  check(sm::receive(id, ptr(&got), sizeof got.text, 0, 0).v0 == 2, "drain remaining message");
  std::atomic<int> rm_err{-1};
  std::thread t3([&] {
    Msg local{};
    rm_err.store(sm::receive(id, ptr(&local), sizeof local.text, 0, 0).err);
  });
  wait_for_waiter(g_thread);
  check(__atomic_load_n(&g_thread.location_wait, __ATOMIC_ACQUIRE) != nullptr,
        "receiver registered its wait before removal");
  check(!sm::control(id, Remove, 0).err, "remove queue with blocked receiver");
  t3.join();
  check(rm_err.load() == d::EIDRM_, "IPC_RMID wakes blocked receiver with EIDRM");
}

void test_global_segments_and_cross_queue_wake() {
  reset_identity(1000, 1000, 450);
  int ids[9];
  Msg in{}, out{};
  in.type = 1;
  memset(in.text, 'x', 2048);
  for (int i = 0; i < 8; ++i) {
    ids[i] = static_cast<int>(sm::get(0, kCreate | 0600).v0);
    check(!sm::send(ids[i], ptr(&in), 2048, 0).err, "fill one shared segment block");
  }
  ids[8] = static_cast<int>(sm::get(0, kCreate | 0600).v0);
  check(sm::send(ids[8], ptr(&in), 2048, kNowait).err == d::EAGAIN_,
        "ninth 2048-byte message exhausts the shared payload pool");
  std::atomic<int> send_err{-1};
  std::thread t([&] { send_err.store(sm::send(ids[8], ptr(&in), 2048, 0).err); });
  wait_for_waiter(g_thread);
  check(__atomic_load_n(&g_thread.location_wait, __ATOMIC_ACQUIRE) != nullptr,
        "sender waits on the shared resource word");
  Msg got{};
  check(sm::receive(ids[0], ptr(&got), sizeof got.text, 0, 0).v0 == 2048,
        "receive from another queue frees segments");
  t.join();
  check(send_err.load() == 0, "blocked sender on another queue wakes after segments free");
  for (int i = 0; i < 9; ++i) sm::control(ids[i], Remove, 0);
}

void test_sequence_wrap() {
  reset_identity(1000, 1000, 460);
  uint64_t last_id = 0;
  bool zero_found = false;
  for (int i = 0; i < 32768; ++i) {
    auto r = sm::get(0, 0600);
    if (r.err) {
      check(false, "sequence wrap allocation failed");
      return;
    }
    if (static_cast<uint16_t>(r.v0 >> 16) == 0) zero_found = true;
    if (sm::control(static_cast<int>(r.v0), Remove, 0).err) {
      check(false, "sequence wrap queue was unusable");
      return;
    }
    last_id = r.v0;
  }
  check(!zero_found && last_id != 0, "queue sequence skips zero on wrap");
}

void test_capacity_and_sequence() {
  reset_identity(1000, 1000, 400);
  int ids[40];
  int created = 0;
  for (; created < 40; ++created) {
    auto r = sm::get(0, 0600);
    if (r.err) break;
    ids[created] = static_cast<int>(r.v0);
  }
  check(created == 40, "table holds 40 queues");
  check(sm::get(0, 0600).err == d::ENOSPC_, "41st queue returns ENOSPC");
  int old_id = ids[0];
  check(!sm::control(old_id, Remove, 0).err, "remove first queue");
  auto reused = sm::get(0, 0600);
  check(!reused.err && static_cast<int>(reused.v0) != old_id,
        "reused slot bumps sequence number");
  for (int i = 1; i < created; ++i) sm::control(ids[i], Remove, 0);
  sm::control(static_cast<int>(reused.v0), Remove, 0);
}

}  // namespace

int main() {
  shm::init();
  sm::init();
  test_get_and_permissions();
  test_send_receive_and_types();
  test_control_faults();
  test_blocking();
  test_global_segments_and_cross_queue_wake();
  test_sequence_wrap();
  test_capacity_and_sequence();
  if (g_failures) {
    fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
  }
  printf("done\n");
  return 0;
}
