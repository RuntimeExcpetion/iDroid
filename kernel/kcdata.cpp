// SPDX-License-Identifier: GPL-3.0-or-later

// Lightweight corpse kcdata builder and shared object store.
// Item types and struct layouts follow Darwin SDK <kern/kcdata.h> and <mach/arm/_structs.h>.
#include "kcdata.h"

#include <sys/mman.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstring>

#include "ipc.h"
#include "loader.h"
#include "log.h"
#include "proc.h"
#include "shm.h"
#include "trap.h"
#include "vm.h"

namespace idroid {
extern char g_exe_path[];
}

namespace idroid::kcdata {

namespace {

// Darwin <kern/kcdata.h> constants for KCDATA_BUFFER_BEGIN_BTINFO.
constexpr uint32_t kBufferBeginBtinfo = 0x46414E47u;
constexpr uint32_t kTypeBufferEnd = 0xF19158EDu;
constexpr uint32_t kTypeArrayPad0 = 0x20u;
constexpr uint32_t kTypeLibraryLoadInfo64 = 0x31u;
constexpr uint64_t kFlagsStructHasPadding = 0x80u;

constexpr uint32_t kCrashinfoIsCorpseFork = 0x837u;
constexpr uint32_t kBtinfoPid = 0xA01u;
constexpr uint32_t kBtinfoPpid = 0xA02u;
constexpr uint32_t kBtinfoProcName = 0xA03u;
constexpr uint32_t kBtinfoProcPath = 0xA04u;
constexpr uint32_t kBtinfoUid = 0xA05u;
constexpr uint32_t kBtinfoGid = 0xA06u;
constexpr uint32_t kBtinfoProcFlags = 0xA07u;
constexpr uint32_t kBtinfoCpuType = 0xA08u;
constexpr uint32_t kBtinfoExceptionCodes = 0xA09u;
constexpr uint32_t kBtinfoExceptionType = 0xA0Au;
constexpr uint32_t kBtinfoThreadId = 0xA20u;
constexpr uint32_t kBtinfoThreadName = 0xA21u;
constexpr uint32_t kBtinfoBacktrace64 = 0xA25u;
constexpr uint32_t kBtinfoPlatform = 0xA28u;
constexpr uint32_t kBtinfoScLoadInfo64 = 0xA2Au;
constexpr uint32_t kBtinfoFlags = 0xAFFu;

constexpr int32_t kCpuTypeArm64 = 0x0100000c;
constexpr uint32_t kProcFlagLp64 = 0x4u;

constexpr uint32_t kMaxSlots = 32;
constexpr uint32_t kMaxBufSize = 64u << 10;

struct Slot {
  bool used;
  uint32_t gen;
  uint32_t size;
  uint8_t* data;
};

struct Table {
  shm::Lock lock;
  uint32_t next_gen;
  Slot slots[kMaxSlots];
};

Table* g_table = nullptr;

bool decode_handle(uint64_t handle, uint32_t* idx_out, uint32_t* gen_out) {
  const uint32_t raw_idx = static_cast<uint32_t>(handle & 0xffffffffu);
  const uint32_t gen = static_cast<uint32_t>(handle >> 32);
  if (raw_idx == 0 || raw_idx > kMaxSlots || gen == 0) return false;
  *idx_out = raw_idx - 1;
  *gen_out = gen;
  return true;
}

// Static staging buffer for async-signal-safe crash collection.
std::atomic_flag g_building = ATOMIC_FLAG_INIT;
alignas(16) uint8_t g_stage[kMaxBufSize];

struct Writer {
  uint8_t* buf;
  uint32_t cap;
  uint32_t pos = 0;
  bool overflow = false;

  bool put_raw(const void* src, uint32_t n) {
    if (overflow || n > cap - pos) {
      overflow = true;
      return false;
    }
    if (n) memcpy(buf + pos, src, n);
    pos += n;
    return true;
  }

  bool put_zero(uint32_t n) {
    if (overflow || n > cap - pos) {
      overflow = true;
      return false;
    }
    if (n) memset(buf + pos, 0, n);
    pos += n;
    return true;
  }

  bool add_header(uint32_t type, uint32_t size, uint64_t flags) {
    struct {
      uint32_t type;
      uint32_t size;
      uint64_t flags;
    } hdr{type, size, flags};
    return put_raw(&hdr, sizeof hdr);
  }

  bool add_item(uint32_t type, const void* data, uint32_t len) {
    const uint32_t pad = (-len) & 0xfu;
    const uint64_t flags = static_cast<uint64_t>(pad) | kFlagsStructHasPadding;
    return add_header(type, len + pad, flags) && put_raw(data, len) && put_zero(pad);
  }

  bool add_array(uint32_t elem_type, uint32_t count, const void* data, uint32_t elem_size) {
    if (!count) return true;
    const uint64_t total64 = static_cast<uint64_t>(count) * elem_size;
    if (total64 > cap) {
      overflow = true;
      return false;
    }
    const uint32_t total = static_cast<uint32_t>(total64);
    const uint32_t pad = (-total) & 0xfu;
    const uint64_t flags = (static_cast<uint64_t>(elem_type) << 32) | count;
    return add_header(kTypeArrayPad0 + pad, total + pad, flags) && put_raw(data, total) && put_zero(pad);
  }
};

// Safe guest memory read using process_vm_readv on self so bad pointers never re-fault.
bool safe_read(uint64_t addr, void* out, size_t len) {
  if (!len || !vm::range_in_guest(addr, len)) return false;
  struct iovec l{out, len};
  struct iovec r{reinterpret_cast<void*>(addr), len};
  return process_vm_readv(getpid(), &l, 1, &r, 1, 0) == static_cast<ssize_t>(len);
}

uint64_t strip_pac(uint64_t ptr) {
  // Strip arm64e pointer authentication bits in the upper tag bits (user VA fits in 48 bits).
  return ptr & 0x0000ffffffffffffull;
}

bool read_macho_uuid(uint64_t mh_addr, uint8_t uuid_out[16]) {
  uint32_t mh[8] = {};
  if (!safe_read(mh_addr, mh, sizeof mh)) return false;
  if (mh[0] != 0xfeedfacfu || mh[4] > 4096 || mh[5] > (256u << 10)) return false;
  uint64_t off = mh_addr + sizeof mh;
  const uint64_t end = off + mh[5];
  for (uint32_t i = 0; i < mh[4] && off + 8 <= end; ++i) {
    uint32_t lc[2] = {};
    if (!safe_read(off, lc, sizeof lc)) return false;
    if (lc[1] < 8 || off + lc[1] > end) break;
    if (lc[0] == 0x1bu && lc[1] >= 24) {  // LC_UUID
      return safe_read(off + 8, uuid_out, 16);
    }
    off += lc[1];
  }
  return false;
}

struct DyldUuidInfo64 {
  uint64_t image_load_address;
  uint8_t image_uuid[16];
};
static_assert(sizeof(DyldUuidInfo64) == 24);

uint32_t collect_dyld_images(DyldUuidInfo64* out, uint32_t cap) {
  uint64_t info_addr = 0, info_size = 0;
  if (!proc::dyld_info_of_pid(proc::self_pid(), &info_addr, &info_size) || !info_addr) return 0;
  // dyld_all_image_infos: version(0, u32), infoArrayCount(4, u32), infoArray(8, u64).
  struct {
    uint32_t version;
    uint32_t count;
    uint64_t array;
  } hdr{};
  if (!safe_read(info_addr, &hdr, sizeof hdr) || !hdr.array || !hdr.count) return 0;
  const uint32_t limit = std::min<uint32_t>(hdr.count, cap);
  uint32_t got = 0;
  for (uint32_t i = 0; i < limit; ++i) {
    struct {
      uint64_t load_addr;
      uint64_t file_path;
      uint64_t mod_date;
    } entry{};
    if (!safe_read(hdr.array + static_cast<uint64_t>(i) * sizeof entry, &entry, sizeof entry)) break;
    if (!entry.load_addr) continue;
    uint8_t uuid[16] = {};
    if (!read_macho_uuid(entry.load_addr, uuid)) continue;
    out[got].image_load_address = entry.load_addr;
    memcpy(out[got].image_uuid, uuid, 16);
    ++got;
  }
  return got;
}

uint32_t collect_backtrace(uint64_t pc, uint64_t lr, uint64_t fp, uint64_t* out, uint32_t cap) {
  uint32_t n = 0;
  const uint64_t first_pc = strip_pac(pc);
  if (n < cap && first_pc) out[n++] = first_pc;
  uint64_t cur = strip_pac(fp);
  uint64_t first_lr = strip_pac(lr);
  bool added_lr = false;
  for (uint32_t i = 0; i < cap && n < cap && cur && (cur & 7) == 0; ++i) {
    uint64_t pair[2] = {};
    if (!safe_read(cur, pair, sizeof pair)) break;
    uint64_t next = strip_pac(pair[0]);
    uint64_t ret = strip_pac(pair[1]);
    if (i == 0 && first_lr && first_lr != ret && first_lr != first_pc && vm::in_guest(first_lr)) {
      out[n++] = first_lr;
      added_lr = true;
    }
    if (ret && n < cap) out[n++] = ret;
    if (!next || next <= cur) break;
    cur = next;
  }
  if (!added_lr && n <= 1 && first_lr && (n == 0 || first_lr != out[0]) && vm::in_guest(first_lr) &&
      n < cap) {
    out[n++] = first_lr;
  }
  return n;
}

}  // namespace

void init() {
  if (!g_table) g_table = shm::make<Table>();
}

uint64_t create(const uint8_t* data, uint32_t size) {
  if (!g_table || !data || !size || size > kMaxBufSize) return 0;
  shm::Hold hold(g_table->lock);
  for (uint32_t i = 0; i < kMaxSlots; ++i) {
    if (!g_table->slots[i].used) {
      uint8_t* copy = static_cast<uint8_t*>(shm::alloc_raw(size));
      if (!copy) return 0;
      memcpy(copy, data, size);
      uint32_t gen = ++g_table->next_gen;
      if (gen == 0) gen = ++g_table->next_gen;
      g_table->slots[i] = {true, gen, size, copy};
      return (static_cast<uint64_t>(gen) << 32) | (static_cast<uint64_t>(i) + 1);
    }
  }
  return 0;
}

int map_into_self(uint64_t handle, uint64_t* addr_out, uint64_t* size_out) {
  uint32_t idx = 0, gen = 0;
  if (!g_table || !addr_out || !size_out || !decode_handle(handle, &idx, &gen)) {
    return 4;  // KERN_INVALID_ARGUMENT
  }
  uint32_t size = 0;
  {
    shm::Hold hold(g_table->lock);
    const Slot& s = g_table->slots[idx];
    if (!s.used || s.gen != gen || !s.data || !s.size) return 4;
    size = s.size;
  }
  uint64_t addr = 0;
  const uint64_t map_len = vm::round_up(size);
  int kr = vm::map_anon(&addr, map_len, 0, 1 /*VM_FLAGS_ANYWHERE*/, PROT_READ | PROT_WRITE);
  if (kr != 0) return kr;
  {
    shm::Hold hold(g_table->lock);
    const Slot& s = g_table->slots[idx];
    if (!s.used || s.gen != gen || !s.data || s.size != size) {
      vm::deallocate(addr, map_len);
      return 4;
    }
    memcpy(reinterpret_cast<void*>(addr), s.data, size);
  }
  *addr_out = addr;
  *size_out = size;
  return 0;
}

void port_gone(uint64_t handle) {
  uint32_t idx = 0, gen = 0;
  if (!g_table || !decode_handle(handle, &idx, &gen)) return;
  shm::Hold hold(g_table->lock);
  Slot& s = g_table->slots[idx];
  if (s.used && s.gen == gen) {
    if (s.data) shm::free(s.data);
    s = {};
  }
}

bool report_crash(const CrashInfo& info) {
  if (!g_table || !ipc::has_corpse_backtrace_handler()) return false;
  // Avoid recursive crash reporting if ReportCrash itself crashes.
  if (strstr(g_exe_path, "/ReportCrash") != nullptr) return false;
  if (g_building.test_and_set(std::memory_order_acquire)) return false;

  Writer w{g_stage, sizeof g_stage};
  w.add_header(kBufferBeginBtinfo, 0, 0);

  const int32_t pid = proc::self_pid();
  const int32_t ppid = proc::ppid_of(pid);
  w.add_item(kBtinfoPid, &pid, sizeof pid);
  w.add_item(kBtinfoPpid, &ppid, sizeof ppid);

  const char* slash = strrchr(g_exe_path, '/');
  const char* base = slash ? slash + 1 : g_exe_path;
  char proc_name[32] = {};
  strncpy(proc_name, base, sizeof(proc_name) - 1);
  w.add_item(kBtinfoProcName, proc_name, static_cast<uint32_t>(strlen(proc_name) + 1));

  const uint32_t path_len = static_cast<uint32_t>(strnlen(g_exe_path, 1023)) + 1;
  w.add_item(kBtinfoProcPath, g_exe_path, path_len);

  const auto& cr = proc::cred();
  w.add_item(kBtinfoUid, &cr.ruid, sizeof cr.ruid);
  w.add_item(kBtinfoGid, &cr.rgid, sizeof cr.rgid);
  w.add_item(kBtinfoProcFlags, &kProcFlagLp64, sizeof kProcFlagLp64);
  w.add_item(kBtinfoCpuType, &kCpuTypeArm64, sizeof kCpuTypeArm64);

  // XNU EXC_CRASH encoding:
  //   code[0] = ((sig & 0xff) << 24) | ((orig_exc & 0xf) << 20) | (orig_code0 & 0xfffff)
  //   code[1] = orig_code1
  // ReportCrash decodes signal, original exception type, and subcode from code[0]/code[1].
  const int32_t bt_exc_type = 10;  // EXC_CRASH
  const int64_t crash_code0 =
      (static_cast<int64_t>(info.darwin_sig & 0xff) << 24) |
      (static_cast<int64_t>(info.exc_type & 0xf) << 20) |
      (info.code0 & 0xfffff);
  const int64_t crash_code1 = info.code1;
  w.add_item(kBtinfoExceptionType, &bt_exc_type, sizeof bt_exc_type);
  const int64_t codes[2] = {crash_code0, crash_code1};
  w.add_item(kBtinfoExceptionCodes, codes, sizeof codes);

  const uint32_t platform = loader::g_platform ? loader::g_platform : 2u;
  w.add_item(kBtinfoPlatform, &platform, sizeof platform);

  const uint64_t tid = info.thread_id ? info.thread_id : static_cast<uint64_t>(gettid());
  w.add_item(kBtinfoThreadId, &tid, sizeof tid);
  if (info.thread_name && info.thread_name[0]) {
    const uint32_t nlen = static_cast<uint32_t>(strnlen(info.thread_name, 63)) + 1;
    w.add_item(kBtinfoThreadName, info.thread_name, nlen);
  }

  // Note: iOS 27.2.1 ReportCrashService parses TASK_BTINFO_THREAD_STATE's flavor/count
  // without copying the register payload, which leaves all registers zeroed and appends a
  // bogus PC-mismatch note; omit it and report the unwound backtrace frames directly.
  uint64_t frames[64] = {};
  const uint32_t nframes = collect_backtrace(info.pc, info.lr, info.fp, frames, 64);
  if (nframes) w.add_array(kBtinfoBacktrace64, nframes, frames, sizeof(uint64_t));

  if (loader::g_cache.base) {
    struct {
      uint64_t slide;
      uint8_t uuid[16];
      uint64_t base;
    } sc{};
    sc.slide = 0;
    memcpy(sc.uuid, loader::g_cache.uuid, 16);
    sc.base = loader::g_cache.base;
    w.add_item(kBtinfoScLoadInfo64, &sc, sizeof sc);
  }

  static DyldUuidInfo64 dyld_imgs[256];
  const uint32_t nimgs = collect_dyld_images(dyld_imgs, 256);
  if (nimgs) w.add_array(kTypeLibraryLoadInfo64, nimgs, dyld_imgs, sizeof(DyldUuidInfo64));

  // Clear ReportCrashService's default simulated-corpse flag so real fatal crashes
  // do not carry is_simulated: 1.
  const uint32_t is_corpse_fork = 0;
  w.add_item(kCrashinfoIsCorpseFork, &is_corpse_fork, sizeof is_corpse_fork);

  const uint32_t bt_flags = 0;
  w.add_item(kBtinfoFlags, &bt_flags, sizeof bt_flags);
  w.add_header(kTypeBufferEnd, 0, 0);

  bool ok = false;
  if (!w.overflow) {
    const uint64_t slot = create(w.buf, w.pos);
    if (slot) {
      ok = ipc::deliver_corpse_backtrace(slot, crash_code0, crash_code1);
      if (!ok) port_gone(slot);
    }
  }
  g_building.clear(std::memory_order_release);
  return ok;
}

}  // namespace idroid::kcdata
