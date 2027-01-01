// SPDX-License-Identifier: GPL-3.0-or-later
// System V message queues live in the guest arena; never use the host IPC namespace.
// ABI layouts and limits: XNU bsd/sys/{ipc,msg,errno}.h (64-bit UNIX03; MSGMNI 40,
// MSGTQL 40, MSGMNB 2048, MSGMAX 16384).
#include "sysv_msg.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>

#include "darwin.h"
#include "proc.h"
#include "shm.h"
#include "signals.h"

namespace idroid::sysv_msg {
namespace {
namespace d = darwin;
using trap::Sys;

constexpr int kQueues = 40;
constexpr int kMsgs = 40;
constexpr int kMaxMsg = 16384;
constexpr int kSegSize = 8;
constexpr int kSegs = kMaxMsg / kSegSize;
constexpr uint64_t kDefaultQbytes = 2048;
constexpr int kCreate = 01000;
constexpr int kExclusive = 02000;
constexpr int kNowait = 04000;
constexpr int kNoerror = 010000;
constexpr int kRemoved = d::EIDRM_;
enum Command { Remove = 0, Set = 1, Stat = 2 };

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
static_assert(sizeof(Info) == 116 &&
              offsetof(Info, key) == 20 &&
              offsetof(Info, cbytes) == 32 &&
              offsetof(Info, qnum) == 40 &&
              offsetof(Info, qbytes) == 48 &&
              offsetof(Info, lspid) == 56 &&
              offsetof(Info, stime) == 64 &&
              offsetof(Info, ctime) == 88);

struct Message {
  bool used;
  int64_t type;
  uint32_t bytes;
  uint32_t segs;
  uint8_t data[kMaxMsg];
};

struct Queue {
  Info info;
  bool active;
  std::atomic<uint32_t> changed;
};

// Track blocked senders/receivers so a dead process does not leave a stale entry.
struct Waiter {
  int32_t pid, id;
  bool sender;
  bool used;
  uint64_t ticket;
};

struct Table {
  shm::Lock lock;
  Queue queues[kQueues];
  Message msgs[kMsgs];
  int32_t next[kMsgs];
  int32_t head[kQueues];
  int32_t tail[kQueues];
  Waiter waiters[1024];
  std::atomic<uint32_t> resource;
  uint64_t next_send_ticket;
  uint32_t segs_free;
};
Table* table;

int slot_of(const Queue& q) { return static_cast<int>(&q - table->queues); }

int identifier(const Queue& q) {
  return (static_cast<int>(q.info.seq) << 16) | slot_of(q);
}

Queue* lookup_slot(int id) {
  int slot = id & 0xffff;
  if (id < 0 || slot >= kQueues) return nullptr;
  Queue& q = table->queues[slot];
  return q.info.seq && id == identifier(q) ? &q : nullptr;
}

Queue* lookup_active(int id) {
  Queue* q = lookup_slot(id);
  return q && q->active ? q : nullptr;
}

bool permitted(const Info& i, const proc::Cred& c, int mask) {
  if (!c.euid) return true;
  int shift = c.euid == i.uid || c.euid == i.cuid ? 6 : c.egid == i.gid || c.egid == i.cgid ? 3 : 0;
  return ((i.mode >> shift) & mask) == mask;
}

void release_resources() {
  table->resource.fetch_add(1, std::memory_order_relaxed);
  shm::wake_all(&table->resource);
}

void free_message(int slot) {
  table->segs_free += table->msgs[slot].segs;
  table->msgs[slot] = {};
  table->next[slot] = -1;
}

void clear_messages(int slot) {
  bool freed = false;
  for (int32_t m = table->head[slot]; m >= 0;) {
    int32_t n = table->next[m];
    free_message(m);
    freed = true;
    m = n;
  }
  table->head[slot] = table->tail[slot] = -1;
  table->queues[slot].info.cbytes = 0;
  table->queues[slot].info.qnum = 0;
  if (freed) release_resources();
}

void reset_queue(int slot) {
  Queue& q = table->queues[slot];
  uint16_t seq = q.info.seq;
  q.info = {};
  q.info.seq = seq;
  q.active = false;
  table->head[slot] = table->tail[slot] = -1;
}

int32_t alloc_msg() {
  for (int i = 0; i < kMsgs; ++i)
    if (!table->msgs[i].used) return i;
  return -1;
}

}  // namespace

void init() {
  table = shm::make<Table>();
  for (int i = 0; i < kQueues; ++i) table->head[i] = table->tail[i] = -1;
  for (int i = 0; i < kMsgs; ++i) table->next[i] = -1;
  table->resource.store(0, std::memory_order_relaxed);
  table->segs_free = kSegs;
  for (auto& q : table->queues) q.changed.store(0, std::memory_order_relaxed);
}

void release(int32_t pid) {
  if (!table || pid <= 0) return;
  shm::Hold h(table->lock);
  bool removed_sender = false;
  for (auto& w : table->waiters) {
    if (w.used && w.pid == pid) {
      if (w.sender) removed_sender = true;
      w = {};
    }
  }
  if (removed_sender) release_resources();
}

Sys get(int32_t key, int flags) {
  const auto cred = proc::cred();
  shm::Hold h(table->lock);
  if (proc::ending()) return Sys::fail(d::EINTR_);
  int empty = -1;
  for (int s = 0; s < kQueues; ++s) {
    Queue& q = table->queues[s];
    if (!q.info.seq || !q.active) {
      if (empty < 0) empty = s;
      continue;
    }
    if (!key) continue;
    if (q.info.key != key) continue;
    if (!permitted(q.info, cred, (flags >> 6) & 6)) return Sys::fail(d::EACCES_);
    if ((flags & kCreate) && (flags & kExclusive)) return Sys::fail(d::EEXIST_);
    return Sys::ok(identifier(q));
  }
  if (key && !(flags & kCreate)) return Sys::fail(d::ENOENT_);
  if (empty < 0) return Sys::fail(d::ENOSPC_);
  Queue& q = table->queues[empty];
  uint16_t seq = q.info.seq;
  do {
    seq = static_cast<uint16_t>((seq + 1) & 0x7fff);
  } while (!seq);
  reset_queue(empty);
  auto& i = q.info;
  i.seq = seq;
  i.uid = i.cuid = cred.euid;
  i.gid = i.cgid = cred.egid;
  i.key = key;
  i.mode = static_cast<uint16_t>(flags & 0777);
  i.qbytes = kDefaultQbytes;
  i.ctime = time(nullptr);
  q.active = true;
  return Sys::ok(identifier(q));
}

Sys send(int id, uint64_t msgp, uint64_t msgsz, int flags) {
  if (msgsz > static_cast<uint64_t>(kMaxMsg)) return Sys::fail(d::EINVAL_);
  if (!msgp) return Sys::fail(d::EFAULT_);
  int64_t type = 0;
  if (!trap::copy_in(&type, msgp, sizeof type)) return Sys::fail(d::EFAULT_);
  if (type <= 0) return Sys::fail(d::EINVAL_);
  uint8_t data[kMaxMsg];
  if (msgsz && !trap::copy_in(data, msgp + sizeof type, static_cast<size_t>(msgsz)))
    return Sys::fail(d::EFAULT_);
  const auto cred = proc::cred();
  const int32_t pid = proc::self_pid();
  ThreadHost* th = current_thread();
  Waiter* waiter = nullptr;
  uint64_t my_ticket = 0;
  bool interrupted = false;
  auto wake_next_sender = [&]() {
    if (my_ticket != 0) {
      table->resource.fetch_add(1, std::memory_order_relaxed);
      shm::wake_all(&table->resource);
    }
  };
  for (;;) {
    uint32_t seq = 0;
    Queue* q = nullptr;
    std::atomic<uint32_t>* wait_word = nullptr;
    {
      shm::Hold h(table->lock);
      if (proc::ending()) { wake_next_sender(); return Sys::fail(d::EINTR_); }
      q = lookup_slot(id);
      const bool was_waiting = waiter != nullptr;
      if (waiter) *waiter = {};
      waiter = nullptr;
      if (!q || !q->active) { wake_next_sender(); return Sys::fail(was_waiting ? kRemoved : d::EINVAL_); }
      if (!permitted(q->info, cred, 2)) { wake_next_sender(); return Sys::fail(d::EACCES_); }
      if (interrupted || thread_ending()) { wake_next_sender(); return Sys::fail(d::EINTR_); }
      if (msgsz > q->info.qbytes) { wake_next_sender(); return Sys::fail(d::EINVAL_); }
      int32_t slot = alloc_msg();
      const uint32_t need = static_cast<uint32_t>((msgsz + kSegSize - 1) / kSegSize);
      const bool qbytes_full = q->info.cbytes + msgsz > q->info.qbytes;
      bool earlier_sender_waiting = false;
      for (const auto& w : table->waiters) {
        if (w.used && w.sender && w.id == id && (my_ticket == 0 || w.ticket < my_ticket)) {
          earlier_sender_waiting = true;
          break;
        }
      }
      const bool pool_full = slot < 0 || need > table->segs_free;
      if (qbytes_full || pool_full || earlier_sender_waiting) {
        if (flags & kNowait) return Sys::fail(d::EAGAIN_);
        if (my_ticket == 0) my_ticket = ++table->next_send_ticket;
        for (auto& w : table->waiters) {
          if (w.used) continue;
          w = {pid, id, true, true, my_ticket};
          waiter = &w;
          break;
        }
        if (!waiter) { wake_next_sender(); return Sys::fail(d::ENOSPC_); }
        wait_word = (qbytes_full && !pool_full && !earlier_sender_waiting) ? &q->changed : &table->resource;
        seq = wait_word->load(std::memory_order_relaxed);
      } else {
        int s = slot_of(*q);
        Message& msg = table->msgs[slot];
        msg.used = true;
        msg.type = type;
        msg.bytes = static_cast<uint32_t>(msgsz);
        msg.segs = need;
        table->segs_free -= need;
        if (msgsz) memcpy(msg.data, data, static_cast<size_t>(msgsz));
        table->next[slot] = -1;
        if (table->tail[s] >= 0) table->next[table->tail[s]] = slot;
        else table->head[s] = slot;
        table->tail[s] = slot;
        q->info.qnum++;
        q->info.cbytes += msgsz;
        q->info.lspid = pid;
        q->info.stime = time(nullptr);
        q->changed.fetch_add(1, std::memory_order_relaxed);
        shm::wake_all(&q->changed);
        wake_next_sender();
        return Sys::ok();
      }
    }
    if (th) __atomic_store_n(&th->location_wait, wait_word, __ATOMIC_RELEASE);
    interrupted = thread_ending() || (th && guest_signal_has_pending(th));
    if (!interrupted) shm::wait(wait_word, seq, -1, &interrupted);
    if (th) __atomic_store_n(&th->location_wait, nullptr, __ATOMIC_RELEASE);
    if (th && guest_signal_has_pending(th)) interrupted = true;
  }
}

Sys receive(int id, uint64_t msgp, uint64_t msgsz, int64_t msgtyp, int flags) {
  if (msgtyp == INT64_MIN) return Sys::fail(d::EINVAL_);
  const auto cred = proc::cred();
  const int32_t pid = proc::self_pid();
  ThreadHost* th = current_thread();
  Waiter* waiter = nullptr;
  bool interrupted = false;
  for (;;) {
    uint32_t seq = 0;
    Queue* q = nullptr;
    {
      shm::Hold h(table->lock);
      if (proc::ending()) return Sys::fail(d::EINTR_);
      q = lookup_slot(id);
      if (waiter) *waiter = {};
      if (!q || !q->active) return Sys::fail(waiter ? kRemoved : d::EINVAL_);
      if (!permitted(q->info, cred, 4)) return Sys::fail(d::EACCES_);
      if (interrupted || thread_ending()) return Sys::fail(d::EINTR_);
      waiter = nullptr;
      int s = slot_of(*q);
      int32_t picked = -1, prev = -1;
      for (int32_t m = table->head[s], p = -1; m >= 0; p = m, m = table->next[m]) {
        int64_t t = table->msgs[m].type;
        bool match = msgtyp == 0 || (msgtyp > 0 && t == msgtyp) || (msgtyp < 0 && t <= -msgtyp);
        if (!match) continue;
        picked = m;
        prev = p;
        break;
      }
      if (picked < 0) {
        if (flags & kNowait) return Sys::fail(d::ENOMSG_);
        for (auto& w : table->waiters) {
          if (w.used) continue;
          w = {pid, id, false, true};
          waiter = &w;
          break;
        }
        if (!waiter) return Sys::fail(d::ENOSPC_);
        seq = q->changed.load(std::memory_order_relaxed);
      } else {
        Message& msg = table->msgs[picked];
        size_t copy = static_cast<size_t>(std::min<uint64_t>(msgsz, msg.bytes));
        if (copy < msg.bytes && !(flags & kNoerror)) return Sys::fail(d::E2BIG_);
        bool copied = msgp && trap::copy_out(msgp, &msg.type, sizeof msg.type);
        if (copied && copy && !trap::copy_out(msgp + sizeof msg.type, msg.data, copy))
          copied = false;
        if (prev >= 0) table->next[prev] = table->next[picked];
        else table->head[s] = table->next[picked];
        if (table->tail[s] == picked) table->tail[s] = prev;
        q->info.qnum--;
        q->info.cbytes -= msg.bytes;
        free_message(picked);
        q->info.lrpid = pid;
        q->info.rtime = time(nullptr);
        q->changed.fetch_add(1, std::memory_order_relaxed);
        shm::wake_all(&q->changed);
        release_resources();
        if (!copied) return Sys::fail(d::EFAULT_);
        return Sys::ok(copy);
      }
    }
    if (th) __atomic_store_n(&th->location_wait, &q->changed, __ATOMIC_RELEASE);
    interrupted = thread_ending() || (th && guest_signal_has_pending(th));
    if (!interrupted) shm::wait(&q->changed, seq, -1, &interrupted);
    if (th) __atomic_store_n(&th->location_wait, nullptr, __ATOMIC_RELEASE);
    if (th && guest_signal_has_pending(th)) interrupted = true;
  }
}

Sys control(int id, int command, uint64_t arg) {
  const auto cred = proc::cred();
  shm::Hold h(table->lock);
  if (proc::ending()) return Sys::fail(d::EINTR_);
  Queue* q = lookup_active(id);
  if (!q) return Sys::fail(d::EINVAL_);
  auto& i = q->info;
  if (command == Remove || command == Set) {
    if (cred.euid && cred.euid != i.uid && cred.euid != i.cuid) return Sys::fail(d::EPERM_);
  } else if (command == Stat) {
    if (!permitted(i, cred, 4)) return Sys::fail(d::EACCES_);
  } else {
    return Sys::fail(d::EINVAL_);
  }
  int s = slot_of(*q);
  switch (command) {
    case Remove: {
      q->active = false;
      i.key = 0;
      i.ctime = time(nullptr);
      clear_messages(s);
      q->changed.fetch_add(1, std::memory_order_relaxed);
      shm::wake_all(&q->changed);
      release_resources();
      return Sys::ok();
    }
    case Set: {
      Info next{};
      if (!trap::copy_in(&next, arg, sizeof next)) return Sys::fail(d::EFAULT_);
      if (next.qbytes == 0) return Sys::fail(d::EINVAL_);
      if (next.qbytes > i.qbytes && cred.euid) return Sys::fail(d::EPERM_);
      i.uid = next.uid;
      i.gid = next.gid;
      i.mode = static_cast<uint16_t>(next.mode & 0777);
      i.qbytes = std::min<uint64_t>(next.qbytes, kDefaultQbytes);
      i.ctime = time(nullptr);
      q->changed.fetch_add(1, std::memory_order_relaxed);
      shm::wake_all(&q->changed);
      return Sys::ok();
    }
    case Stat: return trap::copy_out(arg, &i, sizeof i) ? Sys::ok() : Sys::fail(d::EFAULT_);
    default: return Sys::fail(d::EINVAL_);
  }
}
}  // namespace idroid::sysv_msg
