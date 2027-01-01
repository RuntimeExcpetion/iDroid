// SPDX-License-Identifier: GPL-3.0-or-later

#include "gpu.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <initializer_list>
#include <map>
#include <mutex>
#include <new>
#include <string_view>

#include "fileport.h"
#include "gpu_link.h"
#include "gpu_shm_rpc.h"
#include "iosurface.h"
#include "log.h"
#include "memobj.h"
#include "path.h"
#include "pidfd.h"
#include "shm.h"
#include "signals.h"
#include "vm.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::gpu {
namespace {

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xE00002C2);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xE00002C7);
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xE00002BD);
constexpr int32_t kIOReturnNoResources = static_cast<int32_t>(0xE00002BE);
constexpr int32_t kIOReturnNotOpen = static_cast<int32_t>(0xE00002CD);
constexpr int32_t kIOReturnExclusiveAccess = static_cast<int32_t>(0xE00002C5);
constexpr int32_t kIOReturnNotReady = static_cast<int32_t>(0xE00002D8);
constexpr int32_t kIOReturnAborted = static_cast<int32_t>(0xE00002EB);
constexpr int32_t kIOReturnNotFound = static_cast<int32_t>(0xE00002F0);

// ---- the two interfaces, as their clients speak them ---------------------------------------------
//
// Apple's IOGPU device client (IOGPUDeviceCreateWithOptions in IOGPU.framework, iOS 27.2.1):
// opened with type 1 | options << 16; selector 2 is the device's info (0x218 bytes out),
// selector 0 its configuration (0x40 bytes out), each with no input and at its exact size,
// or there is no device; selector 4 (0x20 bytes out) may fail.
constexpr uint32_t kIOGPUDeviceClient = 1;
constexpr uint32_t kIOGPUSelConfig = 0, kIOGPUSelDeviceInfo = 2;
constexpr uint32_t kIOGPUConfigSize = 0x40, kIOGPUDeviceInfoSize = 0x218;
constexpr uint32_t kIOGPUConfigSharedMemory = 0x20;  // u64: the shared memory's size
// IOGPU.framework trap 13 (IOConnectTrap1 from supportsBackgroundAppRole): returns 0 when
// the process is permitted to submit GPU work, which RenderBox uses to seed its initial
// background-inhibited flag before any UIApplicationWillEnterForeground notification fires.
constexpr uint32_t kIOGPUTrapBackgroundAppRole = 13;

// reims-vgpu's own client (its guest/kext/src/RgfxUserClientABI.hpp, selector map 1, and the
// wire's version 3 in crates/reims-vgpu-graphics/include/reims_graphics_wire.h).
constexpr uint32_t kRgfxClient = 0x52474658;  // 'RGFX'
constexpr uint32_t kRgfxSelectorMap = 1;
constexpr uint32_t kRgfxSelDoorbell = 0;
constexpr uint32_t kRgfxSelFeatures = 3;
constexpr uint32_t kRgfxSelSubmitBatch = 5;
constexpr uint32_t kRgfxSelTakeAnswers = 7;
constexpr uint32_t kRgfxSelSurfaceBlockRelease = 8;
constexpr uint32_t kRgfxSelSurfaceRetire = 9;
constexpr uint32_t kRgfxSelPoolTake = 16;
constexpr uint32_t kRgfxSelPoolGive = 17;
constexpr uint32_t kRgfxSelSharedEventTokenExport = 28;
constexpr uint32_t kRgfxSelSharedEventTokenImport = 29;
constexpr uint32_t kRgfxSelOpenContext = 0x100;
constexpr uint32_t kRgfxSelAlloc = 0x101;
constexpr uint32_t kRgfxSelFree = 0x102;
constexpr uint32_t kRgfxSelQueueCreate = 0x103;
constexpr uint32_t kRgfxSelQueueDestroy = 0x104;
constexpr uint32_t kRgfxSelSubmit = 0x105;
constexpr uint32_t kRgfxSelWaitCompletions = 0x107;
constexpr uint32_t kRgfxSelSurfaceBlock = 0x109;
constexpr uint32_t kRgfxSelDeviceInfo = 0x10b;
// RgfxUserClientABI.hpp: the last scalar names an IOSurface token.
constexpr uint32_t kRgfxSelSharedTextureExport = 23;
constexpr uint32_t kRgfxSelSharedTextureImport = 24;
constexpr uint32_t kRgfxSubmitBatchBytes = 4096;
constexpr uint32_t kRgfxControlRingId = 0;
constexpr uint32_t kRgfxCmdObjectDestroy = 513;
constexpr uint32_t kRgfxCmdBufferAtOffset = 518;
constexpr uint32_t kRgfxCmdTextureFromBuffer = 520;
constexpr uint32_t kRgfxCmdTextureFromIOSurface = 521;
constexpr uint32_t kRgfxCmdLibraryCreate = 524;
constexpr uint32_t kRgfxCmdRenderPipelineCreate = 525;
constexpr uint32_t kRgfxCmdComputePipelineCreate = 526;
constexpr uint32_t kRgfxCmdLibraryFromRegion = 530;
constexpr uint32_t kRgfxCmdLibraryLookup = 531;
constexpr uint32_t kRgfxCmdLinearTextureFromBuffer = 539;
constexpr uint32_t kRgfxCmdMeshRenderPipelineCreate = 558;
constexpr uint32_t kRgfxCmdDynamicLibraryCreate = 569;
constexpr uint32_t kRgfxCmdHeapOverPool = 572;
constexpr uint32_t kRgfxMsgHeaderSize = 16;
constexpr uint32_t kRgfxObjectDestroySize = 24;
constexpr uint32_t kRgfxBufferAtOffsetSize = 56;
constexpr uint32_t kRgfxHeapOverPoolSize = 56;
constexpr uint32_t kRgfxTextureFromBufferMinSize = 104;
constexpr uint32_t kRgfxLinearTextureFromBufferMinSize = 112;
// RgfxTextureFromIOSurface (reims_graphics_wire.h, wire v3): 120 bytes, desc.usage (u32) at offset 96.
constexpr uint32_t kRgfxTextureFromIOSurfaceSize = 120;
constexpr uint32_t kRgfxTextureFromIOSurfaceUsageOffset = 96;
constexpr uint32_t kRgfxTextureUsageShaderRead = 1;
constexpr uint32_t kRgfxWireVersion = 3;
constexpr uint64_t kRgfxAllocationsOffset = 4ull << 20;
constexpr uint32_t kRgfxContextObjIdShift = 40;
constexpr uint64_t kRgfxContextVaBase = 1ull << 46;
constexpr uint64_t kRgfxContextVaSpan = 1ull << 41;
// The feature bits the host acts on as it offers them; from bit 3 a bit holds only where
// the guest's driver took it, as recorded by gpu-host.
constexpr uint64_t kRgfxFeaturesUnasked = 7;
// Contexts whose bundle takes no span from the kext hold kRgfxContextVaSpan each of the
// guest's GPU addresses, [1 << 46, 1 << 47): 32 of them.
constexpr uint32_t kContexts = 32;

// ---- the recorded device -------------------------------------------------------------------------

struct Record {
  uint32_t magic;  // "IGDV"
  uint32_t wire_version;
  uint64_t region_size;
  uint64_t features;  // as the host offers them
  uint64_t taken;     // as read back after driver negotiation
  uint32_t features_ext;
  uint32_t device_info_size;
  uint32_t video_caps_size;
  uint32_t reserved;
};
static_assert(sizeof(Record) == 48);
constexpr uint32_t kRecordMagic = 0x56444749;

// Set before the first fork, and so the same in every process.
bool g_present = false;
// The programs that find no accelerator (--gpu-not), set before the first fork.
constexpr int kMaxKept = 16;
char g_kept[kMaxKept][64];
int g_nkept = 0;
const char* g_allowed[kMaxKept];
int g_nallowed = 0;
Record g_record;
std::vector<uint8_t> g_info;  // the device info, then the video caps

// IOSurface's own alignment of the bytes per row it works out, and the most a host may ask
// for: a page (reims-vgpu's guest/kext/src/RgfxSurfaceRows.hpp).
constexpr uint32_t kSurfaceRowsLeast = 64;
constexpr uint32_t kSurfaceRowsMost = 4096;
// RgfxDeviceInfo (reims_graphics_wire.h, device info version 3): its `version` word at 0, and its
// `linear_row_alignment` word at 0x454, which the host writes where it offers the surfaces'
// pages to every guest, else 0.
constexpr uint32_t kDeviceInfoVersion = 3;
constexpr size_t kDeviceInfoArchNameLenAt = 8;
constexpr size_t kDeviceInfoRowAlignmentAt = 0x454;
constexpr size_t kDeviceInfoArchNameAt = 0x458 + 256;  // after name[RGFX_DEVICE_NAME_LEN]
constexpr size_t kDeviceInfoArchNameMax = 64;
// From the device info, at adopt (before the first fork).
uint32_t g_surface_rows = kSurfaceRowsLeast;
SurfacePlaneLayout g_plane_layout{kSurfaceRowsLeast, kSurfaceRowsLeast, 0, 0};
uint32_t g_vendor_id = 0, g_device_id = 0;

bool parse_hex_u32(std::string_view s, uint32_t* out) {
  if (s.empty() || s.size() > 8) return false;
  uint32_t v = 0;
  for (char c : s) {
    uint32_t d;
    if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
    else if (c >= 'a' && c <= 'f') d = static_cast<uint32_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') d = static_cast<uint32_t>(c - 'A' + 10);
    else return false;
    v = (v << 4) | d;
  }
  *out = v;
  return true;
}

// Parses "vulkan_<vendor>_<device>[_...]" from RgfxDeviceInfo::architecture_name.
bool parse_pci_ids(const std::vector<uint8_t>& info, uint32_t info_size,
                   uint32_t* vendor_out, uint32_t* device_out) {
  *vendor_out = 0;
  *device_out = 0;
  if (info_size < kDeviceInfoArchNameAt + kDeviceInfoArchNameMax || info.size() < info_size)
    return false;
  uint32_t version = 0, len = 0;
  memcpy(&version, info.data(), sizeof version);
  memcpy(&len, info.data() + kDeviceInfoArchNameLenAt, sizeof len);
  if (version != kDeviceInfoVersion || len <= 7 || len > kDeviceInfoArchNameMax) return false;
  std::string_view arch(reinterpret_cast<const char*>(info.data() + kDeviceInfoArchNameAt), len);
  if (!arch.starts_with("vulkan_")) return false;
  arch.remove_prefix(7);
  size_t sep = arch.find('_');
  if (sep == std::string_view::npos) return false;
  uint32_t vendor = 0, device = 0;
  if (!parse_hex_u32(arch.substr(0, sep), &vendor) || vendor == 0) return false;
  arch.remove_prefix(sep + 1);
  size_t end = arch.find('_');
  if (!parse_hex_u32(end == std::string_view::npos ? arch : arch.substr(0, end), &device))
    return false;
  *vendor_out = vendor;
  *device_out = device;
  return true;
}

// The alignment the device info asks IOSurface for, as the guest kext reads it.
uint32_t row_alignment_of(const std::vector<uint8_t>& info, uint32_t info_size) {
  uint32_t version = 0, host = 0;
  if (info_size < kDeviceInfoRowAlignmentAt + sizeof host || info.size() < info_size) return kSurfaceRowsLeast;
  memcpy(&version, info.data(), sizeof version);
  memcpy(&host, info.data() + kDeviceInfoRowAlignmentAt, sizeof host);
  const bool power = host != 0 && (host & (host - 1)) == 0;
  if (version != kDeviceInfoVersion || !power || host <= kSurfaceRowsLeast || host > kSurfaceRowsMost)
    return kSurfaceRowsLeast;
  return host;
}

// ---- contexts ------------------------------------------------------------------------------------

// Who holds each context, by host pid (0: free), in the arena: a number and a range of
// GPU addresses are one process's among all of them.
struct Table {
  shm::Lock lock;
  int32_t holder[kContexts];
};
Table* g_table = nullptr;

// This process's context: slot + 1 is its number.
std::mutex g_lock;
int g_slot = -1;
uint64_t g_window = 0;
// Bumped at the context's close, which lets its waiters go.
std::atomic<uint32_t> g_closes{0};

void give_back() {
  if (g_slot < 0) return;
  shm::Hold hold(g_table->lock);
  if (g_table->holder[g_slot] == getpid()) g_table->holder[g_slot] = 0;
  g_slot = -1;
}

// Takes the device of a record's bytes. `from` names where they came from, for the log.
bool adopt(const char* from, const std::vector<uint8_t>& bytes) {
  Record r{};
  bool ok = bytes.size() >= sizeof r;
  if (ok) {
    memcpy(&r, bytes.data(), sizeof r);
    ok = r.magic == kRecordMagic && r.device_info_size != 0 && r.device_info_size <= (1u << 20) &&
         r.video_caps_size <= (1u << 20) &&
         bytes.size() == sizeof r + r.device_info_size + r.video_caps_size;
  }
  if (!ok) {
    logf("ikernel: %s: not a device record", from);
    return false;
  }
  if (r.wire_version != kRgfxWireVersion) {
    logf("ikernel: %s: the device speaks wire version %u, this kernel %u", from, r.wire_version,
         kRgfxWireVersion);
    return false;
  }
  if (r.region_size < kRgfxAllocationsOffset || (r.region_size & (r.region_size - 1)) != 0 ||
      r.region_size > (4ull << 30)) {
    logf("ikernel: %s: a region of %llu bytes", from, (unsigned long long)r.region_size);
    return false;
  }
  g_record = r;
  g_info.assign(bytes.begin() + sizeof r, bytes.end());
  g_present = true;
  g_surface_rows = row_alignment_of(g_info, r.device_info_size);
  parse_pci_ids(g_info, r.device_info_size, &g_vendor_id, &g_device_id);
  if (g_surface_rows > kSurfaceRowsLeast)
    logf("ikernel: IOSurface aligns the bytes per row and plane offsets it works out to %u, as the "
         "GPU's host takes linear images in place", g_surface_rows);
  return true;
}

// ---- the host (--gpu SOCKET) ---------------------------------------------------------------------
//
// With a host, this process's client lives there (kernel/gpu_link.h): its calls go as they
// are, each on a connection of its own while it is in flight, and what is done here is the
// client's window, the range of this process where the blocks it is given lie, each mapped
// out of the region's file at its region offset.

// The host's socket, "" for none. Set before the first fork.
std::string g_host;
// All clients write to the same log, including those started after the host died.
std::atomic<uint32_t>* g_refusals = nullptr;
// The handshake peer is shared by this boot's clients, including forked children.
int g_host_pidfd = -1;
pid_t g_host_pid = -1;

// Connections of no client's, for surface and shared event calls from any thread: one a call
// or batch in flight, kept for the next. A fork's child has none of its parent's.
std::mutex g_plain_lock;
std::vector<int> g_plain;      // idle
std::vector<int> g_plain_all;  // includes sockets being connected or waiting for a reply

// The surface RAM's file here: -1 before the first ask, -2 where the host has none.
std::mutex g_ram_lock;
int g_ram_fd = -1;
uint64_t g_ram_size = 0;
bool g_ram_polling = false;  // protected by g_ram_lock, negotiated with the RAM fd
dev_t g_ram_dev;
ino_t g_ram_ino;

// When RLIMIT_NOFILE leaves no private slots, SETEXEC file actions can
// close and reuse the cached number without going through fork reset.
bool owns_low_ram_fd() {
  struct stat st;
  return g_ram_fd >= 0 && !fstat(g_ram_fd, &st) && st.st_dev == g_ram_dev && st.st_ino == g_ram_ino;
}

// This process's client at the host (g_lock).
uint64_t g_client = 0, g_key = 0;
int g_region_fd = -1;
std::vector<int> g_idle, g_busy;  // its connections
// Dedicated ordered connection for one-way (kMethodNoReply) calls and fast synchronous calls
// that must stay strictly FIFO-ordered behind them. Optionally upgraded to a shared-memory
// SPSC RPC ring (`g_ordered_rpc`) when the host advertises kOpenShmRpc. Lock order:
// g_ordered_lock -> g_lock.
// Free and SurfaceBlockRelease calls that this process began, and those that ended.
std::atomic<uint32_t> g_releases_begun{0}, g_releases_ended{0};
std::atomic<int64_t> g_alloc_retry_timeout_ms{5000};
std::mutex g_ordered_lock;
int g_ordered_fd = -1;
gpulink::ShmRpc* g_ordered_rpc = nullptr;
bool g_ordered_busy = false;
bool g_one_way = false;
bool g_shm_rpc_supported = false;
bool g_shm_rpc_watch_supported = false;
std::atomic<bool> g_ordered_dirty{false};
uint64_t g_context = 0;
std::vector<uint64_t> g_queues;
// Connections whose handshake is in flight: not g_busy yet, but the client's close shuts
// them down too (the handshake holds no lock that close needs).
std::vector<int> g_connecting;
// One connection made at a time (the client's first open must not race another's), but
// never held across the client's close, which takes g_lock alone.
std::mutex g_connect_lock;
uint32_t g_generation = 0;        // bumped at the client's end: a connection of before is stale
std::map<uint64_t, uint64_t> g_blocks;  // region offset -> bytes, mapped in the window
struct PoolBlock {
  uint64_t va;
  uint64_t size;
  bool watched = false;
};
std::map<uint64_t, PoolBlock> g_pool_blocks;  // pool offset -> mapped guest VA & size
std::vector<int> g_pending_pool_fds;          // in-flight PoolTake dma-buf fds (g_lock)
int g_opens = 0;  // the 'RGFX' connections this process holds

// Shared pool write-protection tracking for copied-over linear/buffer textures.
// Async-signal-safe state below is read lock-free by handle_pool_write_fault() and prepare_write().
constexpr size_t kMaxWatchBlocks = 256;
constexpr uint8_t kPoolWatchMaxFaults = 4;

struct WatchBlock {
  std::atomic<uint32_t> active{0};
  uint64_t va = 0;
  uint64_t end = 0;
  uint64_t pool_offset = 0;
};

struct PoolHeapInfo {
  uint64_t pool_offset = 0;
  uint64_t size = 0;
};

struct PoolBufferInfo {
  uint64_t pool_offset = 0;
  uint64_t offset = 0;
  uint64_t length = 0;
};

struct PoolTextureWatch {
  uint64_t block_va = 0;
  uint64_t block_pool_offset = 0;
  uint32_t first_page = 0;
  uint32_t end_page = 0;
};

enum PoolPageState : uint8_t {
  kPoolPageNone = 0,         // unwatched; fault handler returns false
  kPoolPageProtecting = 1,   // protector calling mprotect(PROT_READ)
  kPoolPagePublishing = 2,   // protector publishing pool_dirty/pool_prot (~20 ns, no syscalls)
  kPoolPageProtected = 3,    // PTE is PROT_READ and pool_prot == 1
  kPoolPageRestoring = 4,    // writer/unprotect clearing pool_prot and calling mprotect(RW)
  kPoolPageRestored = 5,     // watch-restored RW; delayed faults retry without mprotect
  kPoolPageGuestBlocked = 6, // guest called mprotect/munmap; never watch-protect or handle faults
  kPoolPageCancel = 7,       // prepare_write/on_protect/on_unmap canceled an in-flight Protecting
};

WatchBlock g_watch_blocks[kMaxWatchBlocks];
std::atomic<gpulink::ShmRpcWatch*> g_watch_rpc{nullptr};
std::atomic<uint32_t> g_pool_watch_active{0};
std::atomic<uint32_t> g_watch_fault_inflight{0};
std::atomic<bool> g_pool_watch_need_reprotect{false};
std::atomic<uint8_t> g_watch_page_faults[gpulink::kPoolWatchPages];
std::atomic<uint8_t> g_watch_page_state[gpulink::kPoolWatchPages];
std::atomic<uint32_t> g_watch_host_step{0};  // host page size in 4 KiB units (1 on 4K, 4 on 16K)

uint32_t pool_watch_host_step() {
  uint32_t s = g_watch_host_step.load(std::memory_order_acquire);
  if (s) return s;
  const long ps = sysconf(_SC_PAGESIZE);
  s = (ps > 4096 && (ps & (ps - 1)) == 0 && (ps % 4096) == 0 && ps <= 65536)
          ? static_cast<uint32_t>(ps >> 12)
          : 1u;
  g_watch_host_step.store(s, std::memory_order_release);
  return s;
}

// Guarded by g_lock.
uint16_t g_pool_page_refs[gpulink::kPoolWatchPages];
std::map<uint64_t, PoolHeapInfo> g_pool_heaps;
std::map<uint64_t, PoolBufferInfo> g_pool_buffers;
std::map<uint64_t, PoolTextureWatch> g_pool_textures;
std::vector<uint64_t> g_pool_pending_protect;

void pool_watch_drain_inflight() {
  while (g_watch_fault_inflight.load(std::memory_order_acquire) != 0) gpulink::shm_rpc_pause();
}

void pool_watch_update_active_locked() {
  uint32_t count = 0;
  if (g_watch_rpc.load(std::memory_order_relaxed) != nullptr) {
    for (const auto& b : g_watch_blocks) {
      if (b.active.load(std::memory_order_relaxed) == 1) count++;
    }
  }
  g_pool_watch_active.store(count, std::memory_order_release);
}

void pool_watch_unprotect_run_locked(gpulink::ShmRpcWatch* rpc, uint64_t va_start,
                                     uint32_t first_page, uint32_t end_page, bool restore_rw) {
  if (first_page >= end_page || end_page > gpulink::kPoolWatchPages) return;
  const uint32_t step = pool_watch_host_step();
  const uint64_t host_page = static_cast<uint64_t>(step) << 12;
  const uint64_t step_mask = (step == 64u) ? ~uint64_t{0} : ((uint64_t{1} << step) - 1u);
  const uint32_t aligned_first = first_page & ~(step - 1u);
  const uint64_t aligned_va_start =
      va_start ? (va_start - (static_cast<uint64_t>(first_page - aligned_first) << 12)) : 0;
  for (uint32_t p = aligned_first; p < end_page; p += step) {
    const uint32_t w = p >> 6;
    const uint64_t bits = step_mask << (p & 63u);
    const uint64_t va =
        aligned_va_start ? (aligned_va_start + (static_cast<uint64_t>(p - aligned_first) << 12)) : 0;
    for (;;) {
      uint8_t st = g_watch_page_state[p].load(std::memory_order_acquire);
      if (st == kPoolPagePublishing || st == kPoolPageRestoring || st == kPoolPageCancel) {
        gpulink::shm_rpc_pause();
        continue;
      }
      if (!restore_rw) {
        if (st == kPoolPageProtecting) {
          if (g_watch_page_state[p].compare_exchange_weak(
                  st, kPoolPageCancel, std::memory_order_seq_cst, std::memory_order_acquire))
            continue;
          continue;
        }
        if (rpc) {
          rpc->pool_prot[w].fetch_and(~bits, std::memory_order_seq_cst);
          rpc->pool_dirty[w].fetch_or(bits, std::memory_order_seq_cst);
        }
        g_watch_page_state[p].store(kPoolPageNone, std::memory_order_seq_cst);
        break;
      }
      if (st == kPoolPageGuestBlocked || st == kPoolPageNone || st == kPoolPageRestored) {
        if (rpc) {
          rpc->pool_prot[w].fetch_and(~bits, std::memory_order_seq_cst);
          rpc->pool_dirty[w].fetch_or(bits, std::memory_order_seq_cst);
        }
        break;
      }
      if (st == kPoolPageProtecting) {
        g_watch_page_state[p].compare_exchange_weak(
            st, kPoolPageCancel, std::memory_order_seq_cst, std::memory_order_acquire);
        continue;
      }
      // st is kPoolPageProtected.
      if (!g_watch_page_state[p].compare_exchange_weak(
              st, kPoolPageRestoring, std::memory_order_seq_cst, std::memory_order_acquire))
        continue;
      if (rpc) {
        rpc->pool_prot[w].fetch_and(~bits, std::memory_order_seq_cst);
        rpc->pool_dirty[w].fetch_or(bits, std::memory_order_seq_cst);
      }
      bool ok = true;
      if (va) {
        ok = mprotect(reinterpret_cast<void*>(va), static_cast<size_t>(host_page),
                      PROT_READ | PROT_WRITE) == 0;
      }
      g_watch_page_state[p].store(ok ? kPoolPageRestored : kPoolPageNone,
                                  std::memory_order_seq_cst);
      break;
    }
  }
}

void pool_watch_protect_tex_locked(gpulink::ShmRpcWatch* rpc, const PoolTextureWatch& tw) {
  if (!rpc || !tw.block_va || tw.first_page >= tw.end_page || tw.end_page > gpulink::kPoolWatchPages)
    return;
  const uint32_t step = pool_watch_host_step();
  const uint64_t step_mask = (step == 64u) ? ~uint64_t{0} : ((uint64_t{1} << step) - 1u);
  auto claim_page = [&](uint32_t p) -> bool {
    if (g_pool_page_refs[p] == 0 ||
        g_watch_page_faults[p].load(std::memory_order_relaxed) >= kPoolWatchMaxFaults)
      return false;
    uint8_t st = g_watch_page_state[p].load(std::memory_order_acquire);
    while (st == kPoolPageNone || st == kPoolPageRestored) {
      if (g_watch_page_state[p].compare_exchange_weak(
              st, kPoolPageProtecting, std::memory_order_seq_cst, std::memory_order_acquire))
        return true;
    }
    return false;
  };
  uint32_t p = tw.first_page;
  while (p < tw.end_page) {
    if (!claim_page(p)) {
      p += step;
      continue;
    }
    const uint32_t run_start = p;
    p += step;
    while (p < tw.end_page && claim_page(p)) p += step;
    const uint32_t run_end = std::min(p, tw.end_page);
    const uint64_t va =
        tw.block_va + ((static_cast<uint64_t>(run_start) << 12) - tw.block_pool_offset);
    if (mprotect(reinterpret_cast<void*>(va), static_cast<size_t>(run_end - run_start) << 12,
                 PROT_READ) != 0) {
      for (uint32_t q = run_start; q < run_end; q += step) {
        const uint32_t qw = q >> 6;
        const uint64_t bits = step_mask << (q & 63u);
        uint8_t st = g_watch_page_state[q].load(std::memory_order_acquire);
        while (st == kPoolPageProtecting || st == kPoolPageCancel) {
          const bool canceled = (st == kPoolPageCancel);
          if (canceled) {
            rpc->pool_prot[qw].fetch_and(~bits, std::memory_order_seq_cst);
            rpc->pool_dirty[qw].fetch_or(bits, std::memory_order_seq_cst);
          }
          const uint8_t target = canceled ? kPoolPageRestored : kPoolPageNone;
          if (g_watch_page_state[q].compare_exchange_weak(
                  st, target, std::memory_order_seq_cst, std::memory_order_acquire))
            break;
        }
      }
      continue;
    }
    const uint64_t host_page = static_cast<uint64_t>(step) << 12;
    for (uint32_t q = run_start; q < run_end; q += step) {
      const uint32_t qw = q >> 6;
      const uint64_t bits = step_mask << (q & 63u);
      uint8_t exp = kPoolPageProtecting;
      if (g_watch_page_state[q].compare_exchange_strong(
              exp, kPoolPagePublishing, std::memory_order_seq_cst, std::memory_order_acquire)) {
        rpc->pool_dirty[qw].fetch_or(bits, std::memory_order_seq_cst);
        rpc->pool_prot[qw].fetch_or(bits, std::memory_order_seq_cst);
        g_watch_page_state[q].store(kPoolPageProtected, std::memory_order_seq_cst);
      } else if (exp == kPoolPageCancel) {
        // A concurrent prepare_write / on_protect / on_unmap canceled this page before or
        // during mprotect(PROT_READ): restore RW here before releasing the waiter so no
        // read-only PTE can outlive the cancellation.
        rpc->pool_prot[qw].fetch_and(~bits, std::memory_order_seq_cst);
        rpc->pool_dirty[qw].fetch_or(bits, std::memory_order_seq_cst);
        const uint64_t qva =
            tw.block_va + ((static_cast<uint64_t>(q) << 12) - tw.block_pool_offset);
        const bool ok = mprotect(reinterpret_cast<void*>(qva), static_cast<size_t>(host_page),
                                 PROT_READ | PROT_WRITE) == 0;
        g_watch_page_state[q].store(ok ? kPoolPageRestored : kPoolPageNone,
                                    std::memory_order_seq_cst);
      }
    }
  }
}

void pool_watch_flush_pending_locked() {
  gpulink::ShmRpcWatch* rpc = g_watch_rpc.load(std::memory_order_acquire);
  if (!rpc) return;
  const bool need_reprotect = g_pool_watch_need_reprotect.exchange(false, std::memory_order_acq_rel);
  if (!g_pool_pending_protect.empty()) {
    for (uint64_t tex_id : g_pool_pending_protect) {
      auto it = g_pool_textures.find(tex_id);
      if (it != g_pool_textures.end()) pool_watch_protect_tex_locked(rpc, it->second);
    }
    g_pool_pending_protect.clear();
  }
  if (need_reprotect) {
    for (const auto& [id, tw] : g_pool_textures) pool_watch_protect_tex_locked(rpc, tw);
  }
}

bool pool_watch_add_block_locked(uint64_t pool_offset, uint64_t va, uint64_t size) {
  if (!va || !size || pool_offset >= gpulink::kPoolWatchMaxBytes) return false;
  if (pool_offset + size > gpulink::kPoolWatchMaxBytes) return false;
  for (auto& b : g_watch_blocks) {
    if (b.active.load(std::memory_order_relaxed) == 0) {
      const uint32_t p0 = static_cast<uint32_t>(pool_offset >> 12);
      const uint32_t p1 = static_cast<uint32_t>((pool_offset + size) >> 12);
      for (uint32_t p = p0; p < p1; ++p) {
        g_pool_page_refs[p] = 0;
        g_watch_page_faults[p].store(0, std::memory_order_relaxed);
        g_watch_page_state[p].store(kPoolPageNone, std::memory_order_relaxed);
      }
      b.va = va;
      b.end = va + size;
      b.pool_offset = pool_offset;
      b.active.store(1, std::memory_order_release);
      pool_watch_update_active_locked();
      return true;
    }
  }
  return false;
}

void pool_watch_remove_block_locked(uint64_t pool_offset, bool restore_rw) {
  gpulink::ShmRpcWatch* rpc = g_watch_rpc.load(std::memory_order_acquire);
  for (auto& b : g_watch_blocks) {
    if (b.active.load(std::memory_order_relaxed) == 1 && b.pool_offset == pool_offset) {
      const uint64_t va = b.va;
      const uint64_t size = b.end - b.va;
      b.active.store(0, std::memory_order_release);
      pool_watch_update_active_locked();
      pool_watch_drain_inflight();
      const uint32_t p0 = static_cast<uint32_t>(pool_offset >> 12);
      const uint32_t p1 = static_cast<uint32_t>((pool_offset + size) >> 12);
      pool_watch_unprotect_run_locked(rpc, va, p0, p1, restore_rw);
      for (uint32_t p = p0; p < p1; ++p) {
        g_pool_page_refs[p] = 0;
        g_watch_page_faults[p].store(0, std::memory_order_relaxed);
        g_watch_page_state[p].store(kPoolPageNone, std::memory_order_relaxed);
      }
      break;
    }
  }
  for (auto it = g_pool_textures.begin(); it != g_pool_textures.end();)
    it = (it->second.block_pool_offset == pool_offset) ? g_pool_textures.erase(it) : ++it;
  for (auto it = g_pool_buffers.begin(); it != g_pool_buffers.end();)
    it = (it->second.pool_offset == pool_offset) ? g_pool_buffers.erase(it) : ++it;
  for (auto it = g_pool_heaps.begin(); it != g_pool_heaps.end();)
    it = (it->second.pool_offset == pool_offset) ? g_pool_heaps.erase(it) : ++it;
}

void pool_watch_set_rpc_locked(gpulink::ShmRpcWatch* rpc) {
  if (rpc) {
    g_watch_rpc.store(rpc, std::memory_order_release);
    pool_watch_update_active_locked();
    if (!g_pool_textures.empty()) {
      g_pool_pending_protect.clear();
      g_pool_pending_protect.reserve(g_pool_textures.size());
      for (const auto& [id, tw] : g_pool_textures) {
        (void)tw;
        g_pool_pending_protect.push_back(id);
      }
    }
    return;
  }
  gpulink::ShmRpcWatch* old = g_watch_rpc.exchange(nullptr, std::memory_order_acq_rel);
  pool_watch_update_active_locked();
  pool_watch_drain_inflight();
  g_pool_pending_protect.clear();
  if (old) {
    for (const auto& [poff, pb] : g_pool_blocks) {
      if (poff + pb.size <= gpulink::kPoolWatchMaxBytes) {
        pool_watch_unprotect_run_locked(old, pb.va, static_cast<uint32_t>(poff >> 12),
                                        static_cast<uint32_t>((poff + pb.size) >> 12), true);
      }
    }
  }
}

void pool_watch_reset_locked(bool unmapped, bool after_fork = false) {
  gpulink::ShmRpcWatch* old = g_watch_rpc.exchange(nullptr, std::memory_order_acq_rel);
  for (auto& b : g_watch_blocks) b.active.store(0, std::memory_order_release);
  g_pool_watch_active.store(0, std::memory_order_release);
  g_pool_watch_need_reprotect.store(false, std::memory_order_relaxed);
  if (after_fork) {
    // Single-threaded fork child: no parent fault-handler thread exists to decrement this.
    g_watch_fault_inflight.store(0, std::memory_order_relaxed);
  } else {
    pool_watch_drain_inflight();
  }
  for (const auto& [id, tw] : g_pool_textures) {
    if (!unmapped && !after_fork) {
      const uint64_t va =
          tw.block_va + ((static_cast<uint64_t>(tw.first_page) << 12) - tw.block_pool_offset);
      pool_watch_unprotect_run_locked(old, va, tw.first_page, tw.end_page, true);
    }
    for (uint32_t p = tw.first_page; p < tw.end_page && p < gpulink::kPoolWatchPages; ++p) {
      g_pool_page_refs[p] = 0;
      g_watch_page_faults[p].store(0, std::memory_order_relaxed);
      g_watch_page_state[p].store(kPoolPageNone, std::memory_order_relaxed);
    }
  }
  g_pool_textures.clear();
  g_pool_buffers.clear();
  g_pool_heaps.clear();
  g_pool_pending_protect.clear();
}

void pool_watch_destroy_object_locked(uint64_t obj_id) {
  g_pool_heaps.erase(obj_id);
  g_pool_buffers.erase(obj_id);
  auto it = g_pool_textures.find(obj_id);
  if (it == g_pool_textures.end()) return;
  const PoolTextureWatch tw = it->second;
  g_pool_textures.erase(it);
  gpulink::ShmRpcWatch* rpc = g_watch_rpc.load(std::memory_order_acquire);
  for (uint32_t p = tw.first_page; p < tw.end_page; ++p) {
    if (g_pool_page_refs[p] > 0) --g_pool_page_refs[p];
  }
  uint32_t p = tw.first_page;
  while (p < tw.end_page) {
    if (g_pool_page_refs[p] != 0) {
      ++p;
      continue;
    }
    const uint32_t run_start = p++;
    while (p < tw.end_page && g_pool_page_refs[p] == 0) ++p;
    const uint32_t run_end = p;
    const uint64_t va =
        tw.block_va + ((static_cast<uint64_t>(run_start) << 12) - tw.block_pool_offset);
    pool_watch_unprotect_run_locked(rpc, va, run_start, run_end, true);
    for (uint32_t q = run_start; q < run_end; ++q)
      g_watch_page_faults[q].store(0, std::memory_order_relaxed);
  }
}

void pool_watch_note_texture_locked(uint64_t tex_obj_id, uint64_t buf_obj_id, uint64_t offset,
                                    uint64_t bytes_per_row, uint64_t bytes_per_image,
                                    uint32_t height, uint32_t mip_levels, uint32_t array_length) {
  if (mip_levels > 1) return;
  auto bit = g_pool_buffers.find(buf_obj_id);
  if (bit == g_pool_buffers.end()) return;
  const PoolBufferInfo& bi = bit->second;
  if (offset >= bi.length) return;
  const uint64_t avail = bi.length - offset;
  uint64_t tex_bytes = avail;
  if (array_length > 1 && bytes_per_image > 0) {
    const unsigned __int128 prod = static_cast<unsigned __int128>(bytes_per_image) * array_length;
    if (prod < avail) tex_bytes = static_cast<uint64_t>(prod);
  } else if (height > 0 && bytes_per_row > 0) {
    const unsigned __int128 prod = static_cast<unsigned __int128>(bytes_per_row) * height;
    if (prod < avail) tex_bytes = static_cast<uint64_t>(prod);
  }
  if (!tex_bytes) return;
  auto pit = g_pool_blocks.upper_bound(bi.pool_offset);
  if (pit == g_pool_blocks.begin()) return;
  --pit;
  const uint64_t blk_poff = pit->first;
  const PoolBlock pb = pit->second;
  if (!pb.watched) return;
  const uint64_t abs_start = bi.pool_offset + bi.offset + offset;
  const uint64_t abs_end = abs_start + tex_bytes;
  if (abs_start < blk_poff || abs_end > blk_poff + pb.size || abs_end > gpulink::kPoolWatchMaxBytes)
    return;
  const uint32_t step = pool_watch_host_step();
  const uint32_t p0 = static_cast<uint32_t>(abs_start >> 12) & ~(step - 1u);
  const uint32_t p1 = (static_cast<uint32_t>((abs_end + 4095ull) >> 12) + step - 1u) & ~(step - 1u);
  if (p0 >= p1 || p1 > gpulink::kPoolWatchPages) return;
  if (g_pool_textures.find(tex_obj_id) != g_pool_textures.end())
    pool_watch_destroy_object_locked(tex_obj_id);
  for (uint32_t p = p0; p < p1; ++p) {
    if (g_pool_page_refs[p] < UINT16_MAX) ++g_pool_page_refs[p];
  }
  g_pool_textures[tex_obj_id] = {pb.va, blk_poff, p0, p1};
  if (g_watch_rpc.load(std::memory_order_acquire) != nullptr)
    g_pool_pending_protect.push_back(tex_obj_id);
}

void pool_watch_note_message_locked(const uint8_t* msg, size_t size) {
  if (size < kRgfxMsgHeaderSize + sizeof(uint64_t)) return;
  uint32_t type = 0;
  uint64_t obj_id = 0;
  memcpy(&type, msg, sizeof type);
  memcpy(&obj_id, msg + kRgfxMsgHeaderSize, sizeof obj_id);
  switch (type) {
    case kRgfxCmdObjectDestroy:
      if (size == kRgfxObjectDestroySize) pool_watch_destroy_object_locked(obj_id);
      break;
    case kRgfxCmdHeapOverPool:
      if (size >= kRgfxHeapOverPoolSize) {
        uint64_t pool_offset = 0, size_bytes = 0;
        memcpy(&pool_offset, msg + 32, sizeof pool_offset);
        memcpy(&size_bytes, msg + 40, sizeof size_bytes);
        g_pool_heaps[obj_id] = {pool_offset, size_bytes};
      }
      break;
    case kRgfxCmdBufferAtOffset:
      if (size >= kRgfxBufferAtOffsetSize) {
        uint64_t heap_id = 0, offset = 0, length = 0;
        memcpy(&heap_id, msg + 24, sizeof heap_id);
        memcpy(&offset, msg + 32, sizeof offset);
        memcpy(&length, msg + 40, sizeof length);
        auto hit = g_pool_heaps.find(heap_id);
        if (hit != g_pool_heaps.end())
          g_pool_buffers[obj_id] = {hit->second.pool_offset, offset, length};
      }
      break;
    case kRgfxCmdTextureFromBuffer:
      if (size >= kRgfxTextureFromBufferMinSize) {
        uint64_t buf_id = 0, offset = 0, bpr = 0;
        uint32_t height = 0, mips = 0, arr = 1;
        memcpy(&buf_id, msg + 32, sizeof buf_id);
        memcpy(&offset, msg + 40, sizeof offset);
        memcpy(&bpr, msg + 48, sizeof bpr);
        memcpy(&height, msg + 68, sizeof height);
        memcpy(&mips, msg + 76, sizeof mips);
        memcpy(&arr, msg + 80, sizeof arr);
        pool_watch_note_texture_locked(obj_id, buf_id, offset, bpr, 0, height, mips, arr);
      }
      break;
    case kRgfxCmdLinearTextureFromBuffer:
      if (size >= kRgfxLinearTextureFromBufferMinSize) {
        uint64_t buf_id = 0, offset = 0, bpr = 0, bpi = 0;
        uint32_t height = 0, mips = 0, arr = 1;
        memcpy(&buf_id, msg + 32, sizeof buf_id);
        memcpy(&offset, msg + 40, sizeof offset);
        memcpy(&bpr, msg + 48, sizeof bpr);
        memcpy(&bpi, msg + 56, sizeof bpi);
        memcpy(&height, msg + 76, sizeof height);
        memcpy(&mips, msg + 84, sizeof mips);
        memcpy(&arr, msg + 88, sizeof arr);
        pool_watch_note_texture_locked(obj_id, buf_id, offset, bpr, bpi, height, mips, arr);
      }
      break;
    default:
      break;
  }
}

void pool_watch_note_batch_locked(const std::string& struct_in) {
  for (size_t at = 0; at + kRgfxMsgHeaderSize <= struct_in.size();) {
    uint32_t words[2] = {};
    memcpy(words, struct_in.data() + at, sizeof words);
    if (words[1] < kRgfxMsgHeaderSize || words[1] > struct_in.size() - at) break;
    pool_watch_note_message_locked(reinterpret_cast<const uint8_t*>(struct_in.data() + at), words[1]);
    at += words[1];
  }
}

void close_pending_pool_fd_locked(int& fd) {
  if (fd < 0) return;
  auto it = std::find(g_pending_pool_fds.begin(), g_pending_pool_fds.end(), fd);
  if (it != g_pending_pool_fds.end()) g_pending_pool_fds.erase(it);
  ::close(fd);
  fd = -1;
}

void close_pending_pool_fd(int& fd) {
  if (fd < 0) return;
  std::lock_guard<std::mutex> hold(g_lock);
  close_pending_pool_fd_locked(fd);
}

// --log frames: this process's calls to the host. The completion thread's sleep is
// left out. Keep the lock off the log write, and out of a fork's child.
struct CallStats {
  uint64_t since_us = 0, calls = 0, calls_us = 0, submits = 0, submits_us = 0, longest_us = 0, failed = 0;
  uint32_t longest_selector = 0;
};
std::mutex g_calls_lock;
CallStats g_calls;

// Display colour matrix deduplication cache (fork-reset; socket uses the plain pool).
std::mutex g_color_lock;
bool g_color_unsupported = false;
bool g_color_sent = false;
bool g_color_in_flight = false;
bool g_color_pending = false;
uint64_t g_color_gen = 0;
float g_color_last[9] = {};
float g_color_next[9] = {};

void note_call(uint32_t selector, int32_t result, uint64_t now_us, uint64_t us) {
  CallStats report;
  {
    std::lock_guard<std::mutex> hold(g_calls_lock);
    auto& s = g_calls;
    if (!s.since_us) s.since_us = now_us;
    ++s.calls;
    s.calls_us += us;
    if (result != 0) ++s.failed;
    if (selector == 0x105) ++s.submits, s.submits_us += us;  // object creates and destroys
    if (s.calls == 1 || us > s.longest_us) {
      s.longest_us = us;
      s.longest_selector = selector;
    }
    // Threads sample the clock before taking this lock, so an older call can arrive late.
    // 乱序样本也要计数，先比较时间再做无符号减法。
    if (now_us < s.since_us || now_us - s.since_us < 1000000) return;
    report = s;
    s = {};
    s.since_us = now_us;
  }
  logf("gpu calls: %llu in %llu ms took %.1f ms (longest %.1f); of them %llu creates and destroys, %.1f ms; "
       "host pid %d, longest selector %#x, %llu failed",
       (unsigned long long)report.calls, (unsigned long long)((now_us - report.since_us) / 1000),
       report.calls_us / 1e3, report.longest_us / 1e3, (unsigned long long)report.submits,
       report.submits_us / 1e3, getpid(), report.longest_selector, (unsigned long long)report.failed);
}

bool connect_host(int fd) {
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  const size_t len = g_host.size();
  memcpy(addr.sun_path, g_host.data(), len);
  if (g_host[0] == '@') addr.sun_path[0] = 0;  // the abstract namespace
  return connect(fd, reinterpret_cast<sockaddr*>(&addr),
                 static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + len)) == 0;
}

int dial() {
  int fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (fd >= 0 && !connect_host(fd)) {
    const int error = errno;
    ::close(fd);
    errno = error;
    return -1;
  }
  return fd;
}

// Sends one request packet without waiting for a reply.
bool send_only(int fd, const gpulink::Request& rq, const void* struct_in) {
  iovec out[2] = {{const_cast<gpulink::Request*>(&rq), sizeof rq},
                  {const_cast<void*>(struct_in), rq.struct_in_size}};
  msghdr msg{};
  msg.msg_iov = out;
  msg.msg_iovlen = rq.struct_in_size ? 2 : 1;
  ssize_t n;
  do n = sendmsg(fd, &msg, MSG_NOSIGNAL);
  while (n < 0 && errno == EINTR && !thread_ending());
  return n == static_cast<ssize_t>(sizeof rq + rq.struct_in_size);
}

// One request and its reply. The reply's bytes past its header land in `bytes`, a file it
// carries in *passed. When track_pool_fd is true (caller holds no locks), the reply's recvmsg
// and descriptor registration into g_pending_pool_fds are serialized with fork under g_lock so
// a forked child cannot inherit an untracked in-flight dma-buf fd.
bool exchange(int fd, const gpulink::Request& rq, const void* struct_in, gpulink::Reply& rp,
              std::vector<uint8_t>& bytes, int* passed = nullptr, bool* submitted = nullptr,
              bool track_pool_fd = false) {
  if (!send_only(fd, rq, struct_in)) return false;
  if (submitted) *submitted = true;
  ssize_t n;
  const bool small_reply = rq.op != gpulink::kHello && rq.struct_out_max <= 256;
  alignas(gpulink::Reply) uint8_t small_buf[sizeof rp + 256];
  uint8_t* recv_buf = small_buf;
  size_t recv_cap = sizeof small_buf;
  if (!small_reply) {
    static thread_local std::vector<uint8_t> tls_large_buf;
    constexpr size_t want = sizeof rp + gpulink::kStructMax;
    if (tls_large_buf.size() < want) tls_large_buf.resize(want);
    recv_buf = tls_large_buf.data();
    recv_cap = want;
  }
  iovec in = {recv_buf, recv_cap};
  alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
  auto finish = [&](const msghdr& reply, ssize_t got_n) -> bool {
    int got = -1;
    bool cmsg_bad = false;
    for (cmsghdr* cm = CMSG_FIRSTHDR(const_cast<msghdr*>(&reply)); cm;
         cm = CMSG_NXTHDR(const_cast<msghdr*>(&reply), cm)) {
      if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
      if (cm->cmsg_len < CMSG_LEN(0)) {
        cmsg_bad = true;
        continue;
      }
      const size_t count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      for (size_t i = 0; i < count; ++i) {
        int fd_in = -1;
        memcpy(&fd_in, CMSG_DATA(cm) + i * sizeof(int), sizeof fd_in);
        if (got < 0) got = fd_in;
        else if (fd_in >= 0) {
          ::close(fd_in);
          cmsg_bad = true;
        }
      }
    }
    bool ok = got_n >= static_cast<ssize_t>(sizeof rp) && !cmsg_bad &&
              (reply.msg_flags & (MSG_TRUNC | MSG_CTRUNC)) == 0;
    if (ok) {
      memcpy(&rp, recv_buf, sizeof rp);
      ok = sizeof rp + rp.struct_out_size == static_cast<size_t>(got_n) &&
           rp.scalars_out <= gpulink::kScalars;
    }
    if (ok) {
      if (rp.struct_out_size) bytes.assign(recv_buf + sizeof rp, recv_buf + got_n);
      else bytes.clear();
    }
    if (ok && passed) {
      if (track_pool_fd && got >= 0) g_pending_pool_fds.push_back(got);
      *passed = got;
    } else if (got >= 0) {
      ::close(got);
    }
    return ok;
  };
  if (track_pool_fd) {
    for (;;) {
      pollfd pfd{fd, POLLIN, 0};
      const int pr = poll(&pfd, 1, -1);
      if (pr < 0) {
        if (errno == EINTR && !thread_ending()) continue;
        return false;
      }
      if (pr == 0) continue;
      msghdr reply{};
      reply.msg_iov = &in;
      reply.msg_iovlen = 1;
      reply.msg_control = control;
      reply.msg_controllen = sizeof control;
      std::lock_guard<std::mutex> hold(g_lock);
      n = recvmsg(fd, &reply, MSG_CMSG_CLOEXEC | MSG_DONTWAIT);
      if (n < 0) {
        if ((errno == EINTR && !thread_ending()) || errno == EAGAIN || errno == EWOULDBLOCK)
          continue;
        return false;
      }
      return finish(reply, n);
    }
  }
  msghdr reply{};
  reply.msg_iov = &in;
  reply.msg_iovlen = 1;
  reply.msg_control = control;
  reply.msg_controllen = sizeof control;
  // WaitCompletions can sleep indefinitely when exec has stopped the
  // submitting threads. Discard the connection along with its pending reply.
  do n = recvmsg(fd, &reply, MSG_CMSG_CLOEXEC);
  while (n < 0 && errno == EINTR && !thread_ending());
  if (n < 0) return false;  // No control message was received.
  return finish(reply, n);
}

// A connection of this process's client for one call, the client opened at the first.
// When require_open is true, returns -2 if the shared client has no open contexts (g_opens == 0).
// When only_gen is non-null, refuses to open or reuse a different client generation/owner and
// returns -3 if the specified client has already ended.
int take_connection(uint32_t* generation, uint64_t* owner, bool require_open,
                    const uint32_t* only_gen = nullptr, const uint64_t* only_owner = nullptr) {
  {
    std::lock_guard<std::mutex> hold(g_lock);
    if (only_gen &&
        (g_generation != *only_gen || g_client == 0 || (only_owner && g_client != *only_owner)))
      return -3;
    if (require_open && g_opens == 0) return -2;
    *generation = g_generation;
    if (!g_idle.empty()) {
      int fd = g_idle.back();
      g_idle.pop_back();
      g_busy.push_back(fd);
      *owner = g_client;
      return fd;
    }
  }
  // The handshake below waits for the host's reply, so it holds no lock that the
  // client's close needs: that close is what shuts it down (g_connecting).
  std::lock_guard<std::mutex> making(g_connect_lock);
  uint64_t client = 0, key = 0;
  {
    std::lock_guard<std::mutex> hold(g_lock);
    if (only_gen &&
        (g_generation != *only_gen || g_client == 0 || (only_owner && g_client != *only_owner)))
      return -3;
    if (*generation != g_generation) return -2;
    if (!g_idle.empty()) {
      int fd = g_idle.back();
      g_idle.pop_back();
      g_busy.push_back(fd);
      *owner = g_client;
      return fd;
    }
    client = g_client;
    key = g_key;
  }
  const int fd = dial();
  if (fd < 0) {
    // Repeated refusals can displace the crash from the previous boot's 64 KiB
    // tail. Keep the first and each doubling, without delaying a single retry.
    const int error = errno;
    if (error == ECONNREFUSED) {
      const uint32_t count = g_refusals->fetch_add(1, std::memory_order_relaxed) + 1;
      if (std::has_single_bit(count))
        logf("ikernel: the GPU's host at %s is gone (errno %d), refusals so far: %u", g_host.c_str(), error, count);
    } else {
      logf("ikernel: the GPU's host at %s is gone (errno %d)", g_host.c_str(), error);
    }
    return -1;
  }
  {
    std::lock_guard<std::mutex> hold(g_lock);
    if (*generation != g_generation) {
      ::close(fd);
      return -2;
    }
    g_connecting.push_back(fd);
  }
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = client ? gpulink::kAttach : gpulink::kOpen;
  rq.client = client;
  rq.key = key;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  int region = -1;
  const bool answered = exchange(fd, rq, nullptr, rp, bytes, &region);
  std::lock_guard<std::mutex> hold(g_lock);
  auto it = std::find(g_connecting.begin(), g_connecting.end(), fd);
  if (it != g_connecting.end()) g_connecting.erase(it);
  if (!answered || rp.result != 0 || (!client && (region < 0 || !rp.client))) {
    if (region >= 0) ::close(region);
    ::close(fd);
    return -1;
  }
  if (*generation != g_generation) {
    // The client ended under the handshake: this connection is of no one's.
    if (region >= 0) ::close(region);
    ::close(fd);
    return -2;
  }
  g_refusals->store(0, std::memory_order_relaxed);
  if (!g_client) {
    g_client = rp.client;
    g_key = rp.key;
    g_region_fd = region;
    g_one_way = rp.scalars_out >= 1 && (rp.out[0] & gpulink::kOpenOneWay) != 0;
    g_shm_rpc_supported = rp.scalars_out >= 1 && (rp.out[0] & gpulink::kOpenShmRpc) != 0;
    g_shm_rpc_watch_supported = rp.scalars_out >= 1 && (rp.out[0] & gpulink::kOpenShmRpcWatch) != 0;
  } else if (region >= 0) {
    ::close(region);
  }
  g_busy.push_back(fd);
  *owner = g_client;
  return fd;
}

void give_connection(int fd, uint32_t generation, bool good) {
  std::lock_guard<std::mutex> hold(g_lock);
  auto it = std::find(g_busy.begin(), g_busy.end(), fd);
  if (it != g_busy.end()) {
    *it = g_busy.back();
    g_busy.pop_back();
  }
  // One of a client that has ended since, or that failed, is not used again. A failed one
  // ends the client at the host, as any of its connections' ends does, so live attached sockets
  // stay pooled in g_idle rather than closing overflow ones.
  if (good && generation == g_generation) g_idle.push_back(fd);
  else ::close(fd);
}

inline size_t shm_rpc_map_bytes(const gpulink::ShmRpc* rpc) {
  return (rpc && rpc->version == gpulink::kShmRpcWatchVersion) ? sizeof(gpulink::ShmRpcWatch)
                                                               : sizeof(gpulink::ShmRpc);
}

enum class ShmUpgrade { kOk, kFallback, kBroken };

// Upgrades a newly acquired ordered client connection to a shared-memory SPSC RPC ring.
// Negotiates v2 (kAttachShmRpcWatch, with pool watch bitmaps) when advertised and falls
// back cleanly to v1 (kAttachShmRpc) or ordered socket mode for older hosts.
// Returns kFallback only when the host cleanly declined before leaving socket mode.
ShmUpgrade attach_shm_rpc(int fd, bool try_watch, bool try_v1, gpulink::ShmRpc** out_rpc,
                          gpulink::ShmRpcWatch** out_watch) {
  *out_rpc = nullptr;
  *out_watch = nullptr;
  auto try_one = [&](gpulink::Op op, uint32_t want_ver, size_t map_bytes) -> ShmUpgrade {
    gpulink::Request rq{};
    rq.magic = gpulink::kMagic;
    rq.op = op;
    rq.scalars_out = 1;
    gpulink::Reply rp{};
    std::vector<uint8_t> none;
    int rpc_fd = -1;
    if (!exchange(fd, rq, nullptr, rp, none, &rpc_fd)) {
      if (rpc_fd >= 0) ::close(rpc_fd);
      return ShmUpgrade::kBroken;
    }
    if (rp.result != 0) {
      if (rpc_fd >= 0) ::close(rpc_fd);
      return ShmUpgrade::kFallback;
    }
    if (rpc_fd < 0 || rp.scalars_out < 1 || rp.out[0] != map_bytes) {
      if (rpc_fd >= 0) ::close(rpc_fd);
      return ShmUpgrade::kBroken;
    }
    void* mapped = mmap(nullptr, map_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, rpc_fd, 0);
    ::close(rpc_fd);
    if (mapped == MAP_FAILED) return ShmUpgrade::kBroken;
    auto* rpc = static_cast<gpulink::ShmRpc*>(mapped);
    if (rpc->magic != gpulink::kShmRpcMagic || rpc->version != want_ver ||
        rpc->ring_bytes != gpulink::kShmRpcRingBytes) {
      munmap(rpc, map_bytes);
      return ShmUpgrade::kBroken;
    }
    *out_rpc = rpc;
    if (want_ver == gpulink::kShmRpcWatchVersion)
      *out_watch = reinterpret_cast<gpulink::ShmRpcWatch*>(mapped);
    return ShmUpgrade::kOk;
  };
  if (try_watch) {
    const ShmUpgrade up =
        try_one(gpulink::kAttachShmRpcWatch, gpulink::kShmRpcWatchVersion, sizeof(gpulink::ShmRpcWatch));
    if (up != ShmUpgrade::kFallback || !try_v1) return up;
  }
  if (try_v1) {
    return try_one(gpulink::kAttachShmRpc, gpulink::kShmRpcVersion, sizeof(gpulink::ShmRpc));
  }
  return ShmUpgrade::kFallback;
}

// Dedicated ordered socket (and optional shared-memory RPC ring) for one-way calls and ordered
// synchronous calls (g_ordered_lock held). When only_gen is non-null, returns -3 if that client
// generation/owner has already ended instead of opening or attaching to a reopened client.
int take_ordered(uint32_t* generation, uint64_t* owner, gpulink::ShmRpc** out_rpc, bool require_open,
                 const uint32_t* only_gen = nullptr, const uint64_t* only_owner = nullptr) {
  *out_rpc = nullptr;
  int fd = -1;
  bool try_shm = false;
  bool try_watch = false;
  {
    std::lock_guard<std::mutex> hold(g_lock);
    if (only_gen &&
        (g_generation != *only_gen || g_client == 0 || (only_owner && g_client != *only_owner)))
      return -3;
    if (require_open && g_opens == 0) return -2;
    *generation = g_generation;
    if (g_ordered_fd >= 0) {
      g_ordered_busy = true;
      *owner = g_client;
      *out_rpc = g_ordered_rpc;
      return g_ordered_fd;
    }
    if (!g_idle.empty()) {
      fd = g_idle.back();
      g_idle.pop_back();
      g_ordered_fd = fd;
      g_ordered_busy = true;
      *owner = g_client;
      try_shm = g_shm_rpc_supported;
      try_watch = g_shm_rpc_watch_supported;
    }
  }
  if (fd < 0) {
    fd = take_connection(generation, owner, require_open, only_gen, only_owner);
    if (fd < 0) return fd;
    std::lock_guard<std::mutex> hold(g_lock);
    auto it = std::find(g_busy.begin(), g_busy.end(), fd);
    if (it != g_busy.end()) {
      *it = g_busy.back();
      g_busy.pop_back();
    }
    if (*generation != g_generation) {
      ::close(fd);
      return -2;
    }
    g_ordered_fd = fd;
    g_ordered_busy = true;
    try_shm = g_shm_rpc_supported;
    try_watch = g_shm_rpc_watch_supported;
  }
  if (try_shm || try_watch) {
    gpulink::ShmRpc* rpc = nullptr;
    gpulink::ShmRpcWatch* watch = nullptr;
    const ShmUpgrade up = attach_shm_rpc(fd, try_watch, try_shm, &rpc, &watch);
    std::lock_guard<std::mutex> hold(g_lock);
    if (*generation != g_generation) {
      if (rpc) {
        const size_t bytes = shm_rpc_map_bytes(rpc);
        gpulink::shm_rpc_close(rpc);
        munmap(rpc, bytes);
      }
      ::close(fd);
      return -2;
    }
    if (up == ShmUpgrade::kBroken) {
      if (g_ordered_fd == fd) g_ordered_fd = -1;
      g_ordered_busy = false;
      ::close(fd);
      return -1;
    }
    g_ordered_rpc = rpc;
    pool_watch_set_rpc_locked(watch);
    *out_rpc = rpc;
  }
  return fd;
}

void give_ordered(int fd, gpulink::ShmRpc* rpc, uint32_t generation, bool good) {
  std::lock_guard<std::mutex> hold(g_lock);
  if (generation != g_generation) {
    if (rpc) munmap(rpc, shm_rpc_map_bytes(rpc));
    ::close(fd);
    return;
  }
  g_ordered_busy = false;
  if (!good) {
    if (g_ordered_fd == fd) g_ordered_fd = -1;
    if (g_ordered_rpc == rpc) {
      g_ordered_rpc = nullptr;
      pool_watch_set_rpc_locked(nullptr);
    }
    g_ordered_dirty.store(false, std::memory_order_relaxed);
    if (rpc) {
      const size_t bytes = shm_rpc_map_bytes(rpc);
      gpulink::shm_rpc_close(rpc);
      munmap(rpc, bytes);
    }
    ::close(fd);
  }
}

bool is_tracked_queue_locked(uint64_t obj_id) {
  return std::find(g_queues.begin(), g_queues.end(), obj_id) != g_queues.end();
}

void forget_queue_locked(uint64_t obj_id) { std::erase(g_queues, obj_id); }

struct ReleaseCount {
  const bool on;
  ReleaseCount(gpulink::Op op, uint32_t selector)
      : on(op == gpulink::kMethod &&
           (selector == kRgfxSelFree || selector == kRgfxSelSurfaceBlockRelease)) {
    if (on) g_releases_begun.fetch_add(1);
  }
  ~ReleaseCount() {
    if (on) g_releases_ended.fetch_add(1);
  }
};

// Whether a release has ended since `seen` were; waits for one while any is under way.
// Checks thread_ending() and the absolute deadline before accepting a changed counter so
// continuous release completions on other threads cannot extend retries indefinitely.
bool release_ended_since(uint32_t* seen, std::chrono::steady_clock::time_point deadline) {
  while (true) {
    if (thread_ending() || std::chrono::steady_clock::now() >= deadline) return false;
    const uint32_t begun = g_releases_begun.load();
    const uint32_t ended = g_releases_ended.load();
    if (ended != *seen) {
      *seen = ended;
      return true;
    }
    if (begun == ended) return false;
    usleep(1000);
  }
}

bool is_long_blocking_call(gpulink::Op op, uint32_t selector, const std::string& struct_in) {
  if (op == gpulink::kEventExport || op == gpulink::kEventImport) return true;
  // Calls that may wait on gpu-host/reims-vgpu for GPU work or block release must not hold
  // g_ordered_lock: reims-vgpu's BLOCK_RELEASE waits for published queue buffers to drain
  // (drain_context_after_published), which needs concurrent Doorbell calls on g_ordered_lock.
  if (selector == kRgfxSelTakeAnswers || selector == kRgfxSelSurfaceBlock ||
      selector == kRgfxSelSurfaceBlockRelease || selector == kRgfxSelPoolTake ||
      selector == kRgfxSelAlloc || selector == kRgfxSelFree)
    return true;
  if (selector == kRgfxSelSubmit && struct_in.size() >= sizeof(uint32_t)) {
    uint32_t type = 0;
    memcpy(&type, struct_in.data(), sizeof type);
    switch (type) {
      case kRgfxCmdTextureFromIOSurface: {
        // gpu-host only waits on other contexts' surface writers when desc.usage == kShaderRead.
        // Keep non-shader-read views (e.g. render targets) on the ordered ShmRpc channel.
        if (struct_in.size() < kRgfxTextureFromIOSurfaceSize) return true;
        uint32_t usage = 0;
        memcpy(&usage, struct_in.data() + kRgfxTextureFromIOSurfaceUsageOffset, sizeof usage);
        return usage == kRgfxTextureUsageShaderRead;
      }
      case kRgfxCmdLibraryCreate:
      case kRgfxCmdRenderPipelineCreate:
      case kRgfxCmdComputePipelineCreate:
      case kRgfxCmdLibraryFromRegion:
      case kRgfxCmdLibraryLookup:
      case kRgfxCmdMeshRenderPipelineCreate:
      case kRgfxCmdDynamicLibraryCreate:
        return true;
      default:
        return false;
    }
  }
  return false;
}

// Checks whether a client call can be sent fire-and-forget via kMethodNoReply without racing
// user-space shared-memory ring writes or changing XNU/reims-vgpu error/output semantics.
// When true, fills `out` with the exact deterministic outputs the host would return.
bool can_send_one_way_locked(gpulink::Op op, uint32_t selector, std::span<const uint64_t> in,
                             const std::string& struct_in, std::span<uint64_t> out) {
  if (!g_one_way || op != gpulink::kMethod) return false;
  switch (selector) {
    case kRgfxSelDoorbell:
      return in.size() == 1 && out.empty() && struct_in.empty() && in[0] <= UINT32_MAX &&
             in[0] != kRgfxControlRingId;
    case kRgfxSelSurfaceRetire:
      return in.size() == 2 && out.empty() && struct_in.empty();
    case kRgfxSelSubmitBatch: {
      if (!g_context || !in.empty() || out.size() != 1 || struct_in.empty() ||
          struct_in.size() > kRgfxSubmitBatchBytes ||
          (struct_in.size() % kRgfxObjectDestroySize) != 0)
        return false;
      for (size_t at = 0; at < struct_in.size(); at += kRgfxObjectDestroySize) {
        uint32_t words[2] = {};
        uint64_t obj_id = 0;
        memcpy(words, struct_in.data() + at, sizeof words);
        memcpy(&obj_id, struct_in.data() + at + kRgfxMsgHeaderSize, sizeof obj_id);
        if (words[0] != kRgfxCmdObjectDestroy || words[1] != kRgfxObjectDestroySize ||
            (obj_id >> kRgfxContextObjIdShift) != g_context || is_tracked_queue_locked(obj_id))
          return false;
      }
      out[0] = struct_in.size() / kRgfxObjectDestroySize;
      return true;
    }
    default:
      return false;
  }
}

// Ensures all pending one-way packets on g_ordered_fd have been processed by gpu-host before
// a long-blocking call runs on a separate pooled connection.
bool drain_ordered(bool require_open) {
  if (!g_ordered_dirty.load(std::memory_order_acquire)) return true;
  std::lock_guard<std::mutex> order(g_ordered_lock);
  if (!g_ordered_dirty.load(std::memory_order_acquire)) return true;
  uint32_t generation = 0;
  uint64_t owner = 0;
  int fd = -1;
  gpulink::ShmRpc* rpc = nullptr;
  {
    std::lock_guard<std::mutex> hold(g_lock);
    if (require_open && g_opens == 0) return false;
    generation = g_generation;
    if (g_ordered_fd < 0) {
      g_ordered_dirty.store(false, std::memory_order_release);
      return true;
    }
    g_ordered_busy = true;
    owner = g_client;
    fd = g_ordered_fd;
    rpc = g_ordered_rpc;
  }
  (void)owner;
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = gpulink::kMethod;
  rq.selector = kRgfxSelFeatures;
  rq.scalars_out = 3;
  gpulink::Reply rp{};
  std::vector<uint8_t> none;
  const bool ok = rpc ? gpulink::shm_rpc_exchange(rpc, rq, nullptr, rp, none, nullptr, thread_ending, fd)
                      : exchange(fd, rq, nullptr, rp, none);
  if (ok) g_ordered_dirty.store(false, std::memory_order_release);
  give_ordered(fd, rpc, generation, ok);
  return ok;
}

// The client's end here (g_lock held): its connections closed, which is its close at the
// host, the calls in flight on them let go. The window's range is the caller's to drop.
void end_client() {
  for (int fd : g_idle) ::close(fd);
  g_idle.clear();
  // A call in flight holds its connection, and closes it as it returns. A handshake in
  // flight is shut down the same way: its owner sees the end and gives the connection up.
  for (int fd : g_busy) shutdown(fd, SHUT_RDWR);
  for (int fd : g_connecting) shutdown(fd, SHUT_RDWR);
  g_connecting.clear();
  pool_watch_reset_locked(/*unmapped=*/true);
  if (g_ordered_rpc) {
    const size_t bytes = shm_rpc_map_bytes(g_ordered_rpc);
    gpulink::shm_rpc_close(g_ordered_rpc);
    if (!g_ordered_busy) munmap(g_ordered_rpc, bytes);
    g_ordered_rpc = nullptr;
  }
  if (g_ordered_fd >= 0) {
    if (g_ordered_busy) shutdown(g_ordered_fd, SHUT_RDWR);
    else ::close(g_ordered_fd);
    g_ordered_fd = -1;
    g_ordered_busy = false;
  }
  g_one_way = false;
  g_shm_rpc_supported = false;
  g_shm_rpc_watch_supported = false;
  g_ordered_dirty.store(false, std::memory_order_relaxed);
  g_context = 0;
  g_queues.clear();
  if (g_region_fd >= 0) ::close(g_region_fd);
  g_region_fd = -1;
  g_client = g_key = 0;
  g_blocks.clear();
  g_pool_blocks.clear();
  g_generation++;
}

// The shared events' ports no process holds any more, which the host has yet to hear of
// (in the arena: the process that let go of the last right may be one that is ending).
struct GonePorts {
  shm::Lock lock;
  uint32_t count;
  uint64_t names[512];
};
GonePorts* g_gone = nullptr;

// A request of no client's, on `fd`: the reply's result, kIOReturnNotReady where the host is
// gone.
int32_t plain_call(int fd, gpulink::Op op, std::initializer_list<uint64_t> in, uint64_t* out0 = nullptr,
                   uint64_t* out1 = nullptr) {
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = op;
  for (uint64_t v : in) rq.in[rq.scalars_in++] = v;
  if (op == gpulink::kSurfaceClientGone) rq.scalars_out = 1;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  if (!exchange(fd, rq, nullptr, rp, bytes)) return kIOReturnNotReady;
  if (op == gpulink::kSurfaceClientGone && (rp.scalars_out != 1 || rp.struct_out_size))
    return kIOReturnNotReady;
  if (out0) *out0 = rp.out[0];
  if (out1) *out1 = rp.scalars_out >= 2 ? rp.out[1] : 0;
  return rp.result;
}

void close_plain() {
  for (int fd : g_plain_all) ::close(fd);
  g_plain_all.clear();
  g_plain.clear();
}

// Each idle clientless socket holds a gpu-client-* thread in gpu-host, so keep at most one warm
// socket per guest process and close burst overflow sockets on return.
constexpr size_t kMaxIdlePlain = 1;

void give_plain(int fd, bool good) {
  std::lock_guard<std::mutex> hold(g_plain_lock);
  if (good && fd >= fileport::kPrivate && g_plain.size() < kMaxIdlePlain) {
    g_plain.push_back(fd);
    return;
  }
  std::erase(g_plain_all, fd);
  ::close(fd);
}

// spawn's CLOEXEC_DEFAULT closes the low descriptors, and a shell can reuse
// their numbers for unrelated files before its first GPU call.
int prefer_private(int fd) {
  if (fd >= fileport::kPrivate) return fd;
  const int high = fcntl(fd, F_DUPFD_CLOEXEC, fileport::kPrivate);
  if (high < 0) return fd;
  ::close(fd);
  return high;
}

int take_plain() {
  int fd;
  {
    std::lock_guard<std::mutex> hold(g_plain_lock);
    if (!g_plain.empty()) {
      fd = g_plain.back();
      g_plain.pop_back();
      return fd;
    }
    // fork 必须看到所有已创建的连接，包括正在连接或等回复的。收发期间不持锁。
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    // A low fd can serve this call but cannot be cached across spawn's CLOEXEC_DEFAULT.
    fd = prefer_private(fd);
    g_plain_all.push_back(fd);
  }
  if (connect_host(fd)) return fd;
  give_plain(fd, false);
  return -1;
}

int32_t any_call(gpulink::Op op, std::initializer_list<uint64_t> in, uint64_t* out0 = nullptr) {
  if (g_host.empty()) return kIOReturnUnsupported;
  const int fd = take_plain();
  if (fd < 0) return kIOReturnNotReady;
  const int32_t r = plain_call(fd, op, in, out0);
  // 断链时主机可能已经分配了事件名，不可重发同一请求。
  give_plain(fd, r != kIOReturnNotReady);
  return r;
}

// Tells the host of the ports that went since the last call.
void tell_gone_ports() {
  if (!g_gone) return;
  std::vector<uint64_t> names;
  {
    shm::Hold hold(g_gone->lock);
    if (!g_gone->count) return;
    names.assign(g_gone->names, g_gone->names + g_gone->count);
    g_gone->count = 0;
  }
  // Keep one connection for the batch. On a broken link, resume with the next name.
  int fd = -1;
  for (uint64_t name : names) {
    if (fd < 0) fd = take_plain();
    if (fd < 0) return;
    if (plain_call(fd, gpulink::kEventUnname, {name}) == kIOReturnNotReady) {
      give_plain(fd, false);
      fd = -1;
    }
  }
  if (fd >= 0) give_plain(fd, true);
}

int32_t host_method(uint32_t selector, std::span<const uint64_t> in, const std::string& struct_in,
                    uint64_t struct_out_max, std::span<uint64_t> out,
                    std::vector<uint8_t>& struct_out, gpulink::Op op = gpulink::kMethod,
                    bool require_open = false, uint64_t* unconfirmed = nullptr) {
  const bool bad_args = in.size() > gpulink::kScalars || out.size() > gpulink::kScalars ||
                        struct_in.size() > gpulink::kStructMax;
  const bool need_surface_prep =
      !bad_args && selector == kRgfxSelSurfaceBlock && in.size() == 6 && op == gpulink::kMethod;
  const bool texture = op == gpulink::kMethod &&
      (selector == kRgfxSelSharedTextureExport || selector == kRgfxSelSharedTextureImport);
  if (require_open && (bad_args || need_surface_prep || texture)) {
    std::lock_guard<std::mutex> hold(g_lock);
    if (g_opens == 0) return kIOReturnNotOpen;
  }
  if (bad_args) return kIOReturnBadArgument;
  struct TokenHold {
    uint32_t id = 0;
    ~TokenHold() { if (id) iosurface::release_texture_token(id); }
  } token;
  if (texture) {
    const bool exporting = selector == kRgfxSelSharedTextureExport;
    if (in.size() != (exporting ? 3u : 4u) || out.size() != 1 || !struct_in.empty() ||
        !in.back() || in.back() > UINT32_MAX)
      return kIOReturnBadArgument;
    const auto id = static_cast<uint32_t>(in.back());
    if (!iosurface::retain_texture_token(id, exporting)) return kIOReturnNotFound;
    token.id = id;
  }
  if (need_surface_prep) {
    // A surface's block in place (base, length, size, 1, IOSurfaceID, cacheable): the host
    // hears where the surface's pixels lie in the surface RAM. One that lies in none is copied.
    shm::QuiesceGuard quiesce;
    uint64_t at = 0, length = 0;
    bool may_defer = false;
    if (!iosurface::pages_for_gpu(static_cast<uint32_t>(in[4]), in[0], in[1], &at, &length, &may_defer))
      return kIOReturnUnsupported;
    // The bundle passes 1 for cacheable or 2 to offer a list of resident pages.
    // gpu-host can check the shared RAM directly. Both offers mean cacheable
    // here and only pages_for_gpu can authorize deferral on our link.
    const uint64_t cache_flags =
        in[5] ? (uint64_t{1} | (may_defer ? gpulink::kSurfaceBlockDefer : 0)) : 0;
    const uint64_t more[] = {in[0], in[1], in[2], in[3], in[4], cache_flags, at, length};
    uint64_t client = 0;
    const int32_t result = host_method(selector, more, struct_in, struct_out_max, out, struct_out,
                                       op, require_open, &client);
    iosurface::registration_done(static_cast<uint32_t>(in[4]), client);
    return result;
  }
  if (selector == kRgfxSelFree && in.size() == 1) {
    // The block leaves the process before the host learns of its release.
    std::lock_guard<std::mutex> hold(g_lock);
    if (require_open && g_opens == 0) return kIOReturnNotOpen;
    auto it = g_blocks.find(in[0]);
    if (it != g_blocks.end()) {
      if (g_window) {
        mmap(reinterpret_cast<void*>(g_window + it->first), it->second, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
        memobj::bump_maps_gen();
      }
      g_blocks.erase(it);
    }
  }
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = op;
  rq.selector = selector;
  rq.scalars_in = static_cast<uint32_t>(in.size());
  rq.scalars_out = static_cast<uint32_t>(out.size());
  rq.struct_in_size = static_cast<uint32_t>(struct_in.size());
  rq.struct_out_max = struct_out_max;
  for (size_t i = 0; i < in.size(); ++i) rq.in[i] = in[i];

  const bool pooled =
      selector == kRgfxSelWaitCompletions || is_long_blocking_call(op, selector, struct_in);
  uint32_t generation = 0;
  uint64_t owner = 0;
  gpulink::Reply rp{};
  int recv_fd = -1;
  bool submitted = false;
  bool answered = false;

  if (!pooled) {
    std::lock_guard<std::mutex> order(g_ordered_lock);
    bool one_way = false;
    bool have_give_target = false;
    uint32_t give_gen = 0;
    uint64_t give_owner = 0;
    {
      std::lock_guard<std::mutex> hold(g_lock);
      if (require_open && g_opens == 0) return kIOReturnNotOpen;
      if (op == gpulink::kMethod && selector == kRgfxSelPoolGive && in.size() == 1 && out.empty()) {
        // Unmap the Shared pool block before telling the host to give it back, and pin the
        // give to this exact client generation/owner so a concurrent close+reopen cannot give
        // back a new client's block at the same pool offset.
        auto it = g_pool_blocks.find(in[0]);
        if (it == g_pool_blocks.end()) return kIOReturnNotFound;
        const PoolBlock b = it->second;
        g_pool_blocks.erase(it);
        pool_watch_remove_block_locked(in[0], /*restore_rw=*/false);
        vm::release(b.va, b.size);
        memobj::bump_maps_gen();
        have_give_target = true;
        give_gen = g_generation;
        give_owner = g_client;
      }
      if (op == gpulink::kMethod &&
          (selector == kRgfxSelDoorbell || selector == kRgfxSelSubmitBatch ||
           selector == kRgfxSelSurfaceRetire) &&
          (!g_pool_pending_protect.empty() ||
           g_pool_watch_need_reprotect.load(std::memory_order_relaxed))) {
        pool_watch_flush_pending_locked();
      }
      one_way = can_send_one_way_locked(op, selector, in, struct_in, out);
    }
    gpulink::ShmRpc* rpc = nullptr;
    const int fd = take_ordered(&generation, &owner, &rpc, require_open,
                                have_give_target ? &give_gen : nullptr,
                                have_give_target ? &give_owner : nullptr);
    if (fd == -3) return 0;  // owning client ended; CONTEXT_CLOSE already reclaimed its pool blocks
    if (fd == -2) return kIOReturnNotOpen;
    if (fd < 0) return kIOReturnNotReady;
    if (one_way) {
      if (selector == kRgfxSelSubmitBatch) {
        std::lock_guard<std::mutex> hold(g_lock);
        if (generation == g_generation) pool_watch_note_batch_locked(struct_in);
      }
      rq.op = gpulink::kMethodNoReply;
      const bool sent =
          rpc ? gpulink::shm_rpc_enqueue(rpc, rq, struct_in.data(), nullptr, thread_ending, fd)
              : send_only(fd, rq, struct_in.data());
      if (sent) g_ordered_dirty.store(true, std::memory_order_release);
      give_ordered(fd, rpc, generation, sent);
      return sent ? 0 : kIOReturnAborted;
    }
    answered = rpc ? gpulink::shm_rpc_exchange(rpc, rq, struct_in.data(), rp, struct_out, &submitted,
                                               thread_ending, fd)
                   : exchange(fd, rq, struct_in.data(), rp, struct_out, nullptr, &submitted);
    if (answered) g_ordered_dirty.store(false, std::memory_order_release);
    if (unconfirmed && submitted && (!answered || rp.result == kIOReturnAborted))
      *unconfirmed = owner;
    give_ordered(fd, rpc, generation, answered);
  } else {
    if (op == gpulink::kMethod && selector == kRgfxSelWaitCompletions &&
        g_pool_watch_active.load(std::memory_order_relaxed) != 0) {
      std::lock_guard<std::mutex> hold(g_lock);
      pool_watch_flush_pending_locked();
    }
    if (selector != kRgfxSelWaitCompletions && !drain_ordered(require_open)) {
      std::lock_guard<std::mutex> hold(g_lock);
      return (require_open && g_opens == 0) ? kIOReturnNotOpen : kIOReturnAborted;
    }
    const ReleaseCount count(op, selector);
    uint32_t releases = g_releases_ended.load();
    int fd = take_connection(&generation, &owner, require_open);
    if (fd == -2) return kIOReturnNotOpen;
    if (fd < 0) return kIOReturnNotReady;
    answered = exchange(fd, rq, struct_in.data(), rp, struct_out,
                        selector == kRgfxSelPoolTake ? &recv_fd : nullptr, &submitted,
                        selector == kRgfxSelPoolTake);
    // The host's allocator does not see a block whose release another thread still waits for,
    // and refuses at once an Alloc that needs it. On the ordered channel that Alloc came after
    // the release, so here it goes again after it, to the same client.
    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(
                              g_alloc_retry_timeout_ms.load(std::memory_order_relaxed));
    while (answered && op == gpulink::kMethod && selector == kRgfxSelAlloc &&
           rp.result == kIOReturnNoMemory && release_ended_since(&releases, deadline)) {
      give_connection(fd, generation, true);
      const uint32_t same_generation = generation;
      const uint64_t same_owner = owner;
      fd = take_connection(&generation, &owner, require_open, &same_generation, &same_owner);
      if (fd == -2 || fd == -3) return kIOReturnNotOpen;
      if (fd < 0) return kIOReturnNotReady;
      submitted = false;
      answered = exchange(fd, rq, struct_in.data(), rp, struct_out, nullptr, &submitted, false);
    }
    // Closing the accelerator shuts down the socket even if the host has
    // not yet entered surface_block. Remember this connection's client id,
    // not the possibly reopened client. A failed send cannot have queued a packet.
    if (unconfirmed && submitted && (!answered || rp.result == kIOReturnAborted))
      *unconfirmed = owner;
    give_connection(fd, generation, answered);
  }
  if (!answered) {
    close_pending_pool_fd(recv_fd);
    // The client ended under the call (its close here, or the host's end).
    struct_out.clear();
    return selector == kRgfxSelWaitCompletions ? kIOReturnNotOpen : kIOReturnAborted;
  }
  for (size_t i = 0; i < out.size(); ++i) out[i] = rp.out[i];
  if (struct_out.size() > struct_out_max) struct_out.resize(struct_out_max);
  if (rp.result != 0) {
    close_pending_pool_fd(recv_fd);
    return rp.result;
  }
  if (op == gpulink::kMethod &&
      (selector == kRgfxSelQueueCreate || selector == kRgfxSelQueueDestroy ||
       selector == kRgfxSelSubmit || selector == kRgfxSelSubmitBatch)) {
    std::lock_guard<std::mutex> hold(g_lock);
    if (generation == g_generation) {
      if (selector == kRgfxSelQueueCreate && !in.empty() && !out.empty() && out[0] == 0) {
        if (!is_tracked_queue_locked(in[0])) g_queues.push_back(in[0]);
      } else if (selector == kRgfxSelQueueDestroy && in.size() == 1) {
        forget_queue_locked(in[0]);
      } else if (selector == kRgfxSelSubmit) {
        if (struct_in.size() == kRgfxObjectDestroySize) {
          uint32_t type = 0;
          uint64_t obj_id = 0;
          memcpy(&type, struct_in.data(), sizeof type);
          memcpy(&obj_id, struct_in.data() + kRgfxMsgHeaderSize, sizeof obj_id);
          if (type == kRgfxCmdObjectDestroy) forget_queue_locked(obj_id);
        }
        pool_watch_note_message_locked(reinterpret_cast<const uint8_t*>(struct_in.data()),
                                       struct_in.size());
      } else if (selector == kRgfxSelSubmitBatch) {
        if (!g_queues.empty()) {
          for (size_t at = 0; at + kRgfxObjectDestroySize <= struct_in.size();) {
            uint32_t words[2] = {};
            memcpy(words, struct_in.data() + at, sizeof words);
            if (words[1] < kRgfxMsgHeaderSize || words[1] > struct_in.size() - at) break;
            if (words[0] == kRgfxCmdObjectDestroy && words[1] == kRgfxObjectDestroySize) {
              uint64_t obj_id = 0;
              memcpy(&obj_id, struct_in.data() + at + kRgfxMsgHeaderSize, sizeof obj_id);
              forget_queue_locked(obj_id);
            }
            at += words[1];
          }
        }
        pool_watch_note_batch_locked(struct_in);
      }
    }
  }
  if (op == gpulink::kMethod && selector == kRgfxSelPoolTake) {
    bool map_failed = false;
    uint64_t give_offset = 0;
    {
      std::lock_guard<std::mutex> hold(g_lock);
      if (generation != g_generation) {
        close_pending_pool_fd_locked(recv_fd);
        return kIOReturnNotOpen;
      }
      if (recv_fd < 0 || rp.map_size == 0 || out.size() < 3 || out[2] != rp.map_size) {
        close_pending_pool_fd_locked(recv_fd);
        map_failed = true;
        give_offset = out.size() >= 2 ? out[1] : 0;
      } else {
        const uint64_t va = vm::allocate(rp.map_size);
        void* mapped =
            va ? mmap(reinterpret_cast<void*>(va), rp.map_size, PROT_READ | PROT_WRITE,
                      MAP_SHARED | MAP_FIXED, recv_fd, static_cast<off_t>(rp.map_offset))
               : MAP_FAILED;
        const int err = errno;
        close_pending_pool_fd_locked(recv_fd);
        if (!va || mapped == MAP_FAILED) {
          if (va) vm::release(va, rp.map_size);
          logf("ikernel: no mapping of GPU pool block at %#llx (%llu bytes, off %#llx, errno %d)",
               (unsigned long long)out[1], (unsigned long long)rp.map_size,
               (unsigned long long)rp.map_offset, err);
          map_failed = true;
          give_offset = out[1];
        } else {
          out[0] = va;
          const bool watched = pool_watch_add_block_locked(out[1], va, rp.map_size);
          g_pool_blocks[out[1]] = {va, rp.map_size, watched};
          memobj::bump_maps_gen();
          return 0;
        }
      }
    }
    if (map_failed) {
      // Return the unmapped block to gpu-host ONLY if this exact client generation/owner is still
      // alive; otherwise its close already reclaimed every pool block via CONTEXT_CLOSE.
      uint32_t g2 = 0;
      uint64_t o2 = 0;
      const int gfd = take_connection(&g2, &o2, false, &generation, &owner);
      if (gfd >= 0) {
        gpulink::Request grq{};
        grq.magic = gpulink::kMagic;
        grq.op = gpulink::kMethod;
        grq.selector = kRgfxSelPoolGive;
        grq.scalars_in = 1;
        grq.in[0] = give_offset;
        gpulink::Reply grp{};
        std::vector<uint8_t> gbytes;
        const bool gok = exchange(gfd, grq, nullptr, grp, gbytes);
        give_connection(gfd, g2, gok);
      }
      return kIOReturnNoMemory;
    }
  }
  if (recv_fd >= 0) ::close(recv_fd);
  if (selector != kRgfxSelOpenContext && rp.map_size == 0) return 0;
  std::lock_guard<std::mutex> hold(g_lock);
  if (generation != g_generation) return kIOReturnNotOpen;
  if (selector == kRgfxSelOpenContext) {
    if (!out.empty()) g_context = out[0];
    // The window: the region's size of this process's addresses, nothing of it mapped yet.
    if (!g_window) g_window = vm::allocate(g_record.region_size);
    if (!g_window) return kIOReturnNoMemory;
    if (out.size() > 4) {
      out[3] = g_window;
      out[4] = g_record.region_size;
    }
  }
  if (rp.map_size != 0) {
    if (!g_window || rp.map_offset > g_record.region_size ||
        rp.map_size > g_record.region_size - rp.map_offset ||
        mmap(reinterpret_cast<void*>(g_window + rp.map_offset), rp.map_size, PROT_READ | PROT_WRITE,
             MAP_SHARED | MAP_FIXED, g_region_fd, static_cast<off_t>(rp.map_offset)) == MAP_FAILED) {
      logf("ikernel: no mapping of the GPU region's block at %#llx (%llu bytes, errno %d)",
           (unsigned long long)rp.map_offset, (unsigned long long)rp.map_size, errno);
      return kIOReturnNoMemory;
    }
    g_blocks[rp.map_offset] = rp.map_size;
    memobj::bump_maps_gen();
  }
  return 0;
}

}  // namespace

bool use_record(const char* host_path) {
  int fd = ::open(host_path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    logf("ikernel: --gpu-record %s: errno %d", host_path, errno);
    return false;
  }
  std::vector<uint8_t> bytes((2u << 20) + sizeof(Record) + 1);
  ssize_t n = read(fd, bytes.data(), bytes.size());
  ::close(fd);
  bytes.resize(n > 0 ? static_cast<size_t>(n) : 0);
  if (!adopt(host_path, bytes)) return false;
  g_table = shm::make<Table>();
  return true;
}

bool use_host(const char* socket_path) {
  g_host = socket_path;
  if (g_host.empty() || g_host.size() >= sizeof(sockaddr_un{}.sun_path)) {
    logf("ikernel: --gpu %s: not a socket's name", socket_path);
    g_host.clear();
    return false;
  }
  int fd = dial();
  if (fd < 0) {
    logf("ikernel: --gpu %s: no host there (errno %d)", socket_path, errno);
    g_host.clear();
    return false;
  }
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = gpulink::kHello;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  const bool ok = exchange(fd, rq, nullptr, rp, bytes) && rp.result == 0 && adopt(socket_path, bytes);
  if (ok) {
    gpulink::Request lrq{};
    lrq.magic = gpulink::kMagic;
    lrq.op = gpulink::kSurfacePlaneLayout;
    gpulink::Reply lrp{};
    std::vector<uint8_t> lbytes;
    g_plane_layout = {g_surface_rows, g_surface_rows, 0, 0};
    if (exchange(fd, lrq, nullptr, lrp, lbytes) && lrp.result == 0 && lrp.scalars_out >= 4) {
      auto valid_pow2 = [](uint64_t v) {
        return v >= kSurfaceRowsLeast && v <= kSurfaceRowsMost && (v & (v - 1)) == 0;
      };
      const uint32_t a = valid_pow2(lrp.out[0]) ? static_cast<uint32_t>(lrp.out[0]) : g_surface_rows;
      const uint32_t sa = valid_pow2(lrp.out[1]) ? static_cast<uint32_t>(lrp.out[1]) : g_surface_rows;
      const uint32_t tb = lrp.out[2] <= 4096 ? static_cast<uint32_t>(lrp.out[2]) : 0;
      const uint32_t hb = lrp.out[3] <= 4096 ? static_cast<uint32_t>(lrp.out[3]) : 0;
      g_plane_layout = {std::max(a, g_surface_rows), std::max(sa, g_surface_rows), tb, tb ? hb : 0};
      logf("ikernel: IOSurface plane layout: align=%u size_align=%u rt_tile_bytes=%u rt_header_bytes=%u",
           g_plane_layout.alignment, g_plane_layout.size_alignment,
           g_plane_layout.rt_tile_bytes, g_plane_layout.rt_header_bytes);
    }
  }
  ucred peer{};
  socklen_t len = sizeof peer;
  if (ok && getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 && peer.pid > 0) {
    g_host_pid = peer.pid;
    // Guest CLOEXEC_DEFAULT cleanup closes unnamed low descriptors on spawn.
    const int pfd = pidfd::open(peer.pid);
    if (pfd >= fileport::kPrivate) {
      g_host_pidfd = pfd;
    } else if (pfd >= 0) {
      g_host_pidfd = fcntl(pfd, F_DUPFD_CLOEXEC, fileport::kPrivate);
      ::close(pfd);  // On failure has_host() uses the handshake PID.
    }
  }
  ::close(fd);
  if (!ok) {
    logf("ikernel: --gpu %s: the host gave no device", socket_path);
    g_host.clear();
  }
  if (ok) {
    g_gone = shm::make<GonePorts>();
    g_refusals = shm::make<std::atomic<uint32_t>>();
  }
  return ok;
}

bool present() { return g_present; }
bool pci_ids(uint32_t* vendor_id, uint32_t* device_id) {
  if (!g_present || g_vendor_id == 0) return false;
  if (vendor_id) *vendor_id = g_vendor_id;
  if (device_id) *device_id = g_device_id;
  return true;
}
bool is_host_pidfd(int fd) { return fd >= 0 && fd == g_host_pidfd; }

bool is_internal_fd(int fd) {
  if (fd < 0) return false;
  if (is_host_pidfd(fd)) return true;
  std::lock_guard<std::mutex> hold(g_ram_lock);
  return fd == g_ram_fd;
}
bool has_host() {
  if (!g_present || g_host.empty() || g_host_pid <= 0) return false;
  if (g_host_pidfd < 0) return kill(g_host_pid, 0) == 0 || errno == EPERM;
  pollfd peer{g_host_pidfd, POLLIN, 0};
  int n;
  do {
    n = poll(&peer, 1, 0);
  } while (n < 0 && errno == EINTR);
  return n == 0;
}

uint32_t surface_row_alignment() { return g_surface_rows; }
SurfacePlaneLayout surface_plane_layout() { return g_plane_layout; }

void write_corevideo_alignment() {
  const char* root = path::root();
  if (!root || !*root) return;
  char dir[path::kMax], file[path::kMax + 64], fresh[path::kMax + 80];
  int dlen = snprintf(dir, sizeof dir, "%s/private/var/preferences", root);
  if (dlen < 0 || static_cast<size_t>(dlen) >= sizeof dir) return;
  int flen = snprintf(file, sizeof file, "%s/com.apple.corevideo.plist", dir);
  if (flen < 0 || static_cast<size_t>(flen) >= sizeof file) return;
  int nlen = snprintf(fresh, sizeof fresh, "%s.new", file);
  if (nlen < 0 || static_cast<size_t>(nlen) >= sizeof fresh) return;
  char plist[512];
  const int n = snprintf(plist, sizeof plist,
                         "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                         "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                         "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                         "<plist version=\"1.0\">\n<dict>\n"
                         "\t<key>corevideo_minimum_alignment</key>\n\t<integer>%u</integer>\n"
                         "</dict>\n</plist>\n",
                         g_surface_rows);
  if (n <= 0 || static_cast<size_t>(n) >= sizeof plist) return;
  // The same file already there: nothing to write.
  if (int fd = ::open(file, O_RDONLY | O_CLOEXEC); fd >= 0) {
    char have[sizeof plist];
    const ssize_t got = read(fd, have, sizeof have);
    ::close(fd);
    if (got == n && memcmp(have, plist, n) == 0) return;
  }
  mkdir(dir, 0755);
  // A guest owns this name as much as any other under the root: with O_TRUNC and no
  // O_NOFOLLOW a link planted there made the kernel overwrite whatever it pointed at,
  // which can be a host path outside the root. Write a fresh regular file or nothing.
  int fd = ::open(fresh, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0644);
  bool ok = fd >= 0;
  if (!ok) logf("ikernel: CoreVideo preferences %s: not written (%s)", fresh, strerror(errno));
  if (ok) {
    struct stat st;
    ok = fstat(fd, &st) == 0;
    if (!ok) {
      logf("ikernel: CoreVideo preferences %s: not written (%s)", fresh, strerror(errno));
    } else if (!S_ISREG(st.st_mode)) {
      // The staging entry is removed below with the rest of a failed write.
      logf("ikernel: CoreVideo preferences %s: not a regular file, refused", fresh);
      ok = false;
    }
    if (!ok) {
      ::close(fd);
      fd = -1;
    }
  }
  size_t off = 0;
  while (ok && off < static_cast<size_t>(n)) {
    ssize_t w = write(fd, plist + off, static_cast<size_t>(n) - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      ok = false;
      break;
    }
    if (w == 0) {
      ok = false;
      break;
    }
    off += static_cast<size_t>(w);
  }
  if (fd >= 0) ok = ::close(fd) == 0 && ok;
  if (ok) ok = rename(fresh, file) == 0;
  if (!ok) {
    logf("ikernel: cannot write %s (errno %d)", file, errno);
    unlink(fresh);
    return;
  }
  logf("ikernel: CoreVideo aligns its buffers' rows to %u bytes (corevideo_minimum_alignment)",
       g_surface_rows);
}

void keep_from(const char* program) {
  if (g_nkept < kMaxKept) snprintf(g_kept[g_nkept++], sizeof g_kept[0], "%s", program);
}

void allow_only(const char* program) {
  if (g_nallowed < kMaxKept) g_allowed[g_nallowed++] = program;
}

bool restricted() { return g_nallowed != 0; }

bool kept_from(const char* program) {
  for (int i = 0; i < g_nkept; ++i)
    if (strcmp(g_kept[i], program) == 0) return true;
  for (int i = 0; i < g_nallowed; ++i)
    if (strcmp(g_allowed[i], program) == 0) return false;
  return restricted();
}

bool kept_from_here() {
  const char* base = strrchr(g_exe_path, '/');
  return kept_from(base ? base + 1 : g_exe_path);
}

int32_t open(uint32_t type) {
  if (!g_present) return kIOReturnUnsupported;
  if (type == kRgfxClient) {
    std::lock_guard<std::mutex> hold(g_lock);
    g_opens++;
    return 0;
  }
  if ((type & 0xffff) == kIOGPUDeviceClient || (type & 0xffff) == 5) return 0;
  return kIOReturnUnsupported;
}

void close(uint32_t type) {
  if (type != kRgfxClient) return;
  std::lock_guard<std::mutex> hold(g_lock);
  if (g_opens > 0) g_opens--;
  if (!g_host.empty()) {
    // The process's connections share its one client at the host, which the last ends.
    if (g_opens > 0) return;
    // Unmap Shared pool blocks before closing the host client (and posting CONTEXT_CLOSE).
    pool_watch_reset_locked(/*unmapped=*/true);
    for (const auto& [offset, b] : g_pool_blocks) vm::release(b.va, b.size);
    end_client();
    if (g_window) vm::release(g_window, g_record.region_size);
    g_window = 0;
    return;
  }
  if (g_slot < 0) return;
  give_back();
  if (g_window) vm::release(g_window, g_record.region_size);
  g_window = 0;
  g_closes.fetch_add(1);
  shm::wake_all(&g_closes);
}

void reset() {
  {
    std::lock_guard<std::mutex> hold(g_calls_lock);
    g_calls = {};
  }
  std::lock_guard<std::mutex> hold(g_lock);
  for (int fd : g_pending_pool_fds) ::close(fd);
  g_pending_pool_fds.clear();
  g_opens = 0;
  g_window = 0;  // vm::reset dropped it
  if (!g_host.empty()) {
    end_client();
    return;
  }
  give_back();
}

void before_fork() {
  // Keep pool/region mapping publication and teardown on one side of fork (before vm::before_fork).
  g_lock.lock();
  g_plain_lock.lock();
  // Keep recvmsg, relocation and cache publication on one side of fork.
  g_ram_lock.lock();
}

void after_fork(bool child) {
  g_ram_lock.unlock();
  if (child) close_plain();
  g_plain_lock.unlock();
  g_lock.unlock();
}

void set_alloc_retry_timeout_for_test(int64_t ms) {
  g_alloc_retry_timeout_ms.store(ms, std::memory_order_relaxed);
}

void reset_after_fork() {
  // The parent's client is the parent's: its connections are only closed here, which ends
  // nothing while the parent holds them, and its window's range is free again.
  new (&g_lock) std::mutex();
  new (&g_connect_lock) std::mutex();
  new (&g_ordered_lock) std::mutex();
  g_releases_begun.store(0);
  g_releases_ended.store(0);
  new (&g_plain_lock) std::mutex();
  close_plain();  // also called on execve without a fork
  new (&g_ram_lock) std::mutex();
  // Exec can also reach here without before_fork. Drop low slots before
  // file actions, closing only a descriptor that still names our backing.
  if (g_ram_fd < fileport::kPrivate) {
    if (owns_low_ram_fd()) ::close(g_ram_fd);
    g_ram_fd = -1;
    g_ram_size = 0;
  }
  new (&g_calls_lock) std::mutex();
  g_calls = {};
  new (&g_color_lock) std::mutex();
  g_color_unsupported = false;
  g_color_sent = false;
  g_color_in_flight = false;
  g_color_pending = false;
  g_color_gen = 0;
  if (g_host.empty()) {
    // Exec retains the PID and must release its record slot. A fork child
    // only forgets its local reference (give_back checks the holder PID).
    give_back();
  } else {
    for (int fd : g_idle) ::close(fd);
    for (int fd : g_busy) ::close(fd);
    for (int fd : g_connecting) ::close(fd);
    if (g_ordered_rpc) munmap(g_ordered_rpc, shm_rpc_map_bytes(g_ordered_rpc));
    if (g_ordered_fd >= 0) ::close(g_ordered_fd);
    g_idle.clear();
    g_busy.clear();
    g_connecting.clear();
    g_ordered_fd = -1;
    g_ordered_rpc = nullptr;
    g_ordered_busy = false;
    g_one_way = false;
    g_shm_rpc_supported = false;
    g_shm_rpc_watch_supported = false;
    g_ordered_dirty.store(false, std::memory_order_relaxed);
    g_context = 0;
    g_queues.clear();
    if (g_region_fd >= 0) ::close(g_region_fd);
    g_region_fd = -1;
    g_client = g_key = 0;
    g_blocks.clear();
  }
  // Drop inherited in-flight PoolTake fds and writable Shared pool mappings without sending
  // PoolGive for the parent's blocks.
  pool_watch_reset_locked(/*unmapped=*/true, /*after_fork=*/true);
  for (int fd : g_pending_pool_fds) ::close(fd);
  g_pending_pool_fds.clear();
  for (const auto& [offset, b] : g_pool_blocks) vm::release(b.va, b.size);
  g_pool_blocks.clear();
  if (g_window) vm::release(g_window, g_record.region_size);
  g_window = 0;
  g_opens = 0;
}

bool handle_pool_write_fault(int sig, int si_code, uint64_t pc, uint64_t addr) {
  if (g_pool_watch_active.load(std::memory_order_relaxed) == 0) return false;
  if (sig != SIGSEGV || (si_code != SEGV_ACCERR && si_code != SEGV_MAPERR) || pc == addr)
    return false;
  struct Guard {
    Guard() { g_watch_fault_inflight.fetch_add(1, std::memory_order_acq_rel); }
    ~Guard() { g_watch_fault_inflight.fetch_sub(1, std::memory_order_release); }
  } inflight;
  gpulink::ShmRpcWatch* rpc = g_watch_rpc.load(std::memory_order_acquire);
  if (!rpc) return false;
  const uint32_t step = pool_watch_host_step();
  const uint64_t host_page = static_cast<uint64_t>(step) << 12;
  const uint64_t step_mask = (step == 64u) ? ~uint64_t{0} : ((uint64_t{1} << step) - 1u);
  for (const auto& b : g_watch_blocks) {
    if (b.active.load(std::memory_order_acquire) != 1) continue;
    if (addr < b.va || addr >= b.end) continue;
    const uint64_t page_va = addr & ~(host_page - 1ull);
    const uint64_t pool_page = (b.pool_offset + (page_va - b.va)) >> 12;
    if (pool_page + step > gpulink::kPoolWatchPages) return false;
    const uint32_t w = static_cast<uint32_t>(pool_page >> 6);
    const uint64_t bits = step_mask << (pool_page & 63u);
    for (;;) {
      uint8_t st = g_watch_page_state[pool_page].load(std::memory_order_acquire);
      if (st == kPoolPageNone || st == kPoolPageGuestBlocked) return false;
      if (st == kPoolPagePublishing || st == kPoolPageRestoring || st == kPoolPageCancel) {
        gpulink::shm_rpc_pause();
        continue;
      }
      if (st == kPoolPageRestored) {
        // Another thread already completed mprotect(RW) while logically writable; retry the
        // faulting store without calling mprotect so a concurrent guest mprotect is preserved.
        return true;
      }
      if (st == kPoolPageProtecting) {
        // Cancel the in-flight protection cycle and wait for the protector to finish its
        // mprotect(PROT_READ) and restore RW. This serializes both faults from the current
        // mprotect(PROT_READ) and delayed faults from an earlier cycle that arrive before the
        // new mprotect(PROT_READ) executes, so a read-only PTE can never outlive recovery.
        if (!g_watch_page_state[pool_page].compare_exchange_weak(
                st, kPoolPageCancel, std::memory_order_seq_cst, std::memory_order_acquire))
          continue;
        while (g_watch_page_state[pool_page].load(std::memory_order_acquire) == kPoolPageCancel)
          gpulink::shm_rpc_pause();
        const uint8_t fc = g_watch_page_faults[pool_page].load(std::memory_order_relaxed);
        const uint8_t next_fc = fc < 255 ? static_cast<uint8_t>(fc + 1) : 255;
        for (uint32_t s = 0; s < step; ++s)
          g_watch_page_faults[pool_page + s].store(next_fc, std::memory_order_relaxed);
        if (next_fc < kPoolWatchMaxFaults)
          g_pool_watch_need_reprotect.store(true, std::memory_order_release);
        continue;
      }
      // st is kPoolPageProtected.
      if (!g_watch_page_state[pool_page].compare_exchange_weak(
              st, kPoolPageRestoring, std::memory_order_seq_cst, std::memory_order_acquire))
        continue;
      rpc->pool_prot[w].fetch_and(~bits, std::memory_order_seq_cst);
      rpc->pool_dirty[w].fetch_or(bits, std::memory_order_seq_cst);
      const uint8_t fc = g_watch_page_faults[pool_page].load(std::memory_order_relaxed);
      const uint8_t next_fc = fc < 255 ? static_cast<uint8_t>(fc + 1) : 255;
      for (uint32_t s = 0; s < step; ++s)
        g_watch_page_faults[pool_page + s].store(next_fc, std::memory_order_relaxed);
      if (next_fc < kPoolWatchMaxFaults)
        g_pool_watch_need_reprotect.store(true, std::memory_order_release);
      const bool ok = mprotect(reinterpret_cast<void*>(page_va), static_cast<size_t>(host_page),
                               PROT_READ | PROT_WRITE) == 0;
      g_watch_page_state[pool_page].store(ok ? kPoolPageRestored : kPoolPageNone,
                                          std::memory_order_seq_cst);
      return ok;
    }
  }
  return false;
}

bool prepare_write(uint64_t addr, uint64_t len) {
  if (!len || g_pool_watch_active.load(std::memory_order_relaxed) == 0) return false;
  const uint64_t hi = addr + len;
  if (hi < addr) return false;
  struct Guard {
    Guard() { g_watch_fault_inflight.fetch_add(1, std::memory_order_acq_rel); }
    ~Guard() { g_watch_fault_inflight.fetch_sub(1, std::memory_order_release); }
  } inflight;
  gpulink::ShmRpcWatch* rpc = g_watch_rpc.load(std::memory_order_acquire);
  if (!rpc) return false;
  const uint32_t step = pool_watch_host_step();
  const uint64_t host_page = static_cast<uint64_t>(step) << 12;
  const uint64_t step_mask = (step == 64u) ? ~uint64_t{0} : ((uint64_t{1} << step) - 1u);
  bool changed = false;
  for (const auto& b : g_watch_blocks) {
    if (b.active.load(std::memory_order_acquire) != 1) continue;
    if (hi <= b.va || addr >= b.end) continue;
    const uint64_t lo_va = std::max(addr, b.va) & ~(host_page - 1ull);
    const uint64_t hi_va = std::min<uint64_t>((hi + host_page - 1ull) & ~(host_page - 1ull), b.end);
    for (uint64_t va = lo_va; va < hi_va; va += host_page) {
      const uint64_t pool_page = (b.pool_offset + (va - b.va)) >> 12;
      if (pool_page + step > gpulink::kPoolWatchPages) break;
      const uint32_t w = static_cast<uint32_t>(pool_page >> 6);
      const uint64_t bits = step_mask << (pool_page & 63u);
      for (;;) {
        uint8_t st = g_watch_page_state[pool_page].load(std::memory_order_acquire);
        if (st == kPoolPageNone || st == kPoolPageGuestBlocked) break;
        if (st == kPoolPageRestored) {
          // Another thread may have restored the page since the caller's host call failed on it,
          // before or after this function began: the call is worth one more try either way.
          changed = true;
          break;
        }
        if (st == kPoolPagePublishing || st == kPoolPageRestoring || st == kPoolPageCancel) {
          gpulink::shm_rpc_pause();
          continue;
        }
        if (st == kPoolPageProtecting) {
          // Cancel the in-flight mprotect(PROT_READ) and wait for the protector to finish its
          // syscall and restore RW so it cannot overwrite our writability afterwards.
          if (!g_watch_page_state[pool_page].compare_exchange_weak(
                  st, kPoolPageCancel, std::memory_order_seq_cst, std::memory_order_acquire))
            continue;
          while (g_watch_page_state[pool_page].load(std::memory_order_acquire) == kPoolPageCancel)
            gpulink::shm_rpc_pause();
          const uint8_t fc = g_watch_page_faults[pool_page].load(std::memory_order_relaxed);
          const uint8_t next_fc = fc < 255 ? static_cast<uint8_t>(fc + 1) : 255;
          for (uint32_t s = 0; s < step; ++s)
            g_watch_page_faults[pool_page + s].store(next_fc, std::memory_order_relaxed);
          if (next_fc < kPoolWatchMaxFaults)
            g_pool_watch_need_reprotect.store(true, std::memory_order_release);
          continue;
        }
        // st is kPoolPageProtected.
        if (!g_watch_page_state[pool_page].compare_exchange_weak(
                st, kPoolPageRestoring, std::memory_order_seq_cst, std::memory_order_acquire))
          continue;
        rpc->pool_prot[w].fetch_and(~bits, std::memory_order_seq_cst);
        rpc->pool_dirty[w].fetch_or(bits, std::memory_order_seq_cst);
        const uint8_t fc = g_watch_page_faults[pool_page].load(std::memory_order_relaxed);
        const uint8_t next_fc = fc < 255 ? static_cast<uint8_t>(fc + 1) : 255;
        for (uint32_t s = 0; s < step; ++s)
          g_watch_page_faults[pool_page + s].store(next_fc, std::memory_order_relaxed);
        if (next_fc < kPoolWatchMaxFaults)
          g_pool_watch_need_reprotect.store(true, std::memory_order_release);
        const bool ok = mprotect(reinterpret_cast<void*>(va), static_cast<size_t>(host_page),
                                 PROT_READ | PROT_WRITE) == 0;
        g_watch_page_state[pool_page].store(ok ? kPoolPageRestored : kPoolPageNone,
                                            std::memory_order_seq_cst);
        if (ok) changed = true;
        break;
      }
    }
  }
  return changed;
}

uint64_t first_protected(uint64_t lo, uint64_t hi) {
  if (lo >= hi || g_pool_watch_active.load(std::memory_order_relaxed) == 0) return hi;
  struct Guard {
    Guard() { g_watch_fault_inflight.fetch_add(1, std::memory_order_acq_rel); }
    ~Guard() { g_watch_fault_inflight.fetch_sub(1, std::memory_order_release); }
  } inflight;
  if (!g_watch_rpc.load(std::memory_order_acquire)) return hi;
  const uint64_t host_page = static_cast<uint64_t>(pool_watch_host_step()) << 12;
  for (const auto& b : g_watch_blocks) {
    if (b.active.load(std::memory_order_acquire) != 1) continue;
    const uint64_t end = std::min(hi, b.end);
    for (uint64_t va = std::max(lo, b.va) & ~(host_page - 1ull); va < end; va += host_page) {
      const uint64_t pool_page = (b.pool_offset + (va - b.va)) >> 12;
      if (pool_page >= gpulink::kPoolWatchPages) break;
      const uint8_t st = g_watch_page_state[pool_page].load(std::memory_order_acquire);
      if (st == kPoolPageNone || st == kPoolPageRestored || st == kPoolPageGuestBlocked) continue;
      hi = std::max(va, lo);
      break;
    }
  }
  return hi;
}

bool is_watched_writable(uint64_t lo, uint64_t hi) {
  if (lo >= hi || g_pool_watch_active.load(std::memory_order_relaxed) == 0) return false;
  struct Guard {
    Guard() { g_watch_fault_inflight.fetch_add(1, std::memory_order_acq_rel); }
    ~Guard() { g_watch_fault_inflight.fetch_sub(1, std::memory_order_release); }
  } inflight;
  if (!g_watch_rpc.load(std::memory_order_acquire)) return false;
  const uint32_t step = pool_watch_host_step();
  const uint64_t host_page = static_cast<uint64_t>(step) << 12;
  uint64_t cursor = lo;
  while (cursor < hi) {
    bool covered = false;
    for (const auto& b : g_watch_blocks) {
      if (b.active.load(std::memory_order_acquire) != 1) continue;
      if (cursor < b.va || cursor >= b.end) continue;
      const uint64_t seg_end = std::min(hi, b.end);
      const uint64_t lo_va = cursor & ~(host_page - 1ull);
      const uint64_t hi_va =
          std::min<uint64_t>((seg_end + host_page - 1ull) & ~(host_page - 1ull), b.end);
      for (uint64_t va = lo_va; va < hi_va; va += host_page) {
        const uint64_t pool_page = (b.pool_offset + (va - b.va)) >> 12;
        if (pool_page + step > gpulink::kPoolWatchPages) return false;
        if (g_watch_page_state[pool_page].load(std::memory_order_acquire) == kPoolPageGuestBlocked)
          return false;
      }
      cursor = seg_end;
      covered = true;
      break;
    }
    if (!covered) return false;
  }
  return true;
}

void pool_watch_invalidate_guest_range(uint64_t addr, uint64_t len) {
  if (!len || g_pool_watch_active.load(std::memory_order_relaxed) == 0) return;
  const uint64_t hi = addr + len;
  if (hi < addr) return;
  struct Guard {
    Guard() { g_watch_fault_inflight.fetch_add(1, std::memory_order_acq_rel); }
    ~Guard() { g_watch_fault_inflight.fetch_sub(1, std::memory_order_release); }
  } inflight;
  gpulink::ShmRpcWatch* rpc = g_watch_rpc.load(std::memory_order_acquire);
  const uint32_t step = pool_watch_host_step();
  const uint64_t host_page = static_cast<uint64_t>(step) << 12;
  const uint64_t step_mask = (step == 64u) ? ~uint64_t{0} : ((uint64_t{1} << step) - 1u);
  for (const auto& b : g_watch_blocks) {
    if (b.active.load(std::memory_order_acquire) != 1) continue;
    if (hi <= b.va || addr >= b.end) continue;
    const uint64_t lo_va = std::max(addr, b.va) & ~(host_page - 1ull);
    const uint64_t hi_va = std::min<uint64_t>((hi + host_page - 1ull) & ~(host_page - 1ull), b.end);
    for (uint64_t va = lo_va; va < hi_va; va += host_page) {
      const uint64_t pool_page = (b.pool_offset + (va - b.va)) >> 12;
      if (pool_page + step > gpulink::kPoolWatchPages) break;
      const uint32_t w = static_cast<uint32_t>(pool_page >> 6);
      const uint64_t bits = step_mask << (pool_page & 63u);
      for (;;) {
        uint8_t st = g_watch_page_state[pool_page].load(std::memory_order_acquire);
        if (st == kPoolPageGuestBlocked) break;
        if (st == kPoolPagePublishing || st == kPoolPageRestoring || st == kPoolPageCancel) {
          gpulink::shm_rpc_pause();
          continue;
        }
        if (st == kPoolPageProtecting) {
          // Wait for the in-flight mprotect(PROT_READ) to complete and cancel before applying
          // guest permissions so the protector cannot overwrite the guest's mprotect afterwards.
          if (g_watch_page_state[pool_page].compare_exchange_weak(
                  st, kPoolPageCancel, std::memory_order_seq_cst, std::memory_order_acquire)) {
            while (g_watch_page_state[pool_page].load(std::memory_order_acquire) == kPoolPageCancel)
              gpulink::shm_rpc_pause();
          }
          continue;
        }
        if (st == kPoolPageProtected) {
          // Restore the mapping's original logical RW permission before guest mprotect/MAP_FIXED
          // runs, so if the guest operation fails (e.g. EACCES or bad fd on MAP_FIXED), the
          // original mapping is not left read-only.
          if (!g_watch_page_state[pool_page].compare_exchange_weak(
                  st, kPoolPageRestoring, std::memory_order_seq_cst, std::memory_order_acquire))
            continue;
          if (rpc) {
            rpc->pool_prot[w].fetch_and(~bits, std::memory_order_seq_cst);
            rpc->pool_dirty[w].fetch_or(bits, std::memory_order_seq_cst);
          }
          (void)mprotect(reinterpret_cast<void*>(va), static_cast<size_t>(host_page),
                         PROT_READ | PROT_WRITE);
          g_watch_page_state[pool_page].store(kPoolPageGuestBlocked, std::memory_order_seq_cst);
          break;
        }
        if (!g_watch_page_state[pool_page].compare_exchange_weak(
                st, kPoolPageGuestBlocked, std::memory_order_seq_cst, std::memory_order_acquire))
          continue;
        if (rpc) {
          rpc->pool_prot[w].fetch_and(~bits, std::memory_order_seq_cst);
          rpc->pool_dirty[w].fetch_or(bits, std::memory_order_seq_cst);
        }
        break;
      }
    }
  }
}

void on_protect(uint64_t addr, uint64_t len, int /*new_prot*/) {
  pool_watch_invalidate_guest_range(addr, len);
}

void on_unmap(uint64_t addr, uint64_t len) {
  pool_watch_invalidate_guest_range(addr, len);
}

int32_t method(uint32_t type, uint32_t selector, std::span<const uint64_t> in,
               const std::string& struct_in, uint64_t struct_out_max, std::span<uint64_t> out,
               std::vector<uint8_t>& struct_out) {
  struct_out.clear();
  if (!g_present) return kIOReturnUnsupported;

  if (type != kRgfxClient) {
    // The IOGPU base's device client.
    if (!in.empty() || !out.empty() || !struct_in.empty()) return kIOReturnUnsupported;
    if (selector == kIOGPUSelDeviceInfo && struct_out_max == kIOGPUDeviceInfoSize) {
      // All zero: its u32 at 0x14 counts a table the base reads, and this device has none.
      struct_out.assign(kIOGPUDeviceInfoSize, 0);
      return 0;
    }
    if (selector == kIOGPUSelConfig && struct_out_max == kIOGPUConfigSize) {
      // No memory of the GPU's own (0x10); the shared memory is the region's.
      struct_out.assign(kIOGPUConfigSize, 0);
      memcpy(struct_out.data() + kIOGPUConfigSharedMemory, &g_record.region_size, 8);
      return 0;
    }
    return kIOReturnUnsupported;
  }

  if (!g_host.empty()) {
    if (selector == kRgfxSelSharedEventTokenExport || selector == kRgfxSelSharedEventTokenImport) {
      const bool exporting = selector == kRgfxSelSharedEventTokenExport;
      if (in.size() != 4 || in[3] > UINT32_MAX || out.size() != (exporting ? 1u : 2u) ||
          !struct_in.empty() || struct_out_max)
        return kIOReturnBadArgument;
      return iosurface::event_token(static_cast<uint32_t>(in[3]), exporting, in.first(3), out);
    }
    if (!log_on(Log::kFrames) || selector == kRgfxSelWaitCompletions)
      return host_method(selector, in, struct_in, struct_out_max, out, struct_out, gpulink::kMethod,
                         true);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    const int32_t r =
        host_method(selector, in, struct_in, struct_out_max, out, struct_out, gpulink::kMethod, true);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const uint64_t us = static_cast<uint64_t>((t1.tv_sec - t0.tv_sec) * 1000000ll + (t1.tv_nsec - t0.tv_nsec) / 1000);
    const uint64_t now_us = static_cast<uint64_t>(t1.tv_sec) * 1000000ull + static_cast<uint64_t>(t1.tv_nsec) / 1000;
    note_call(selector, r, now_us, us);
    return r;
  }

  switch (selector) {
    case kRgfxSelFeatures:
      // The device's feature word, the kext's own (none of its optional calls are here),
      // and the selector map these numbers are of.
      if (!in.empty() || out.size() != 3) return kIOReturnBadArgument;
      out[0] = (g_record.features & kRgfxFeaturesUnasked) | (g_record.taken & ~kRgfxFeaturesUnasked);
      out[1] = 0;
      out[2] = kRgfxSelectorMap;
      return 0;
    case kRgfxSelDeviceInfo:
      // The device info alone, or with the video caps after it, at its exact size.
      if (!in.empty() || !struct_in.empty()) return kIOReturnBadArgument;
      if (struct_out_max != g_record.device_info_size && struct_out_max != g_info.size())
        return kIOReturnBadArgument;
      struct_out.assign(g_info.begin(), g_info.begin() + static_cast<ptrdiff_t>(struct_out_max));
      return 0;
    case kRgfxSelOpenContext: {
      // The context's number, its object-id and GPU-address bases, and its window: the
      // range of this process where its parts of the region lie, nothing of it mapped yet.
      // The bundle asks for the span and a doorbell page even on a recorded device.
      if (!in.empty() || out.size() < 5 || out.size() > 7) return kIOReturnBadArgument;
      std::lock_guard<std::mutex> hold(g_lock);
      if (g_slot >= 0) return kIOReturnExclusiveAccess;
      int slot = -1;
      {
        shm::Hold table(g_table->lock);
        for (uint32_t i = 0; i < kContexts && slot < 0; ++i) {
          int32_t pid = g_table->holder[i];
          // A holder that is gone (killed, or ended without a close) left its slot.
          if (pid == 0 || (kill(pid, 0) != 0 && errno == ESRCH)) slot = static_cast<int>(i);
        }
        if (slot >= 0) g_table->holder[slot] = getpid();
      }
      if (slot < 0) return kIOReturnNoResources;
      g_slot = slot;
      g_window = vm::allocate(g_record.region_size);
      if (!g_window) {
        give_back();
        return kIOReturnNoMemory;
      }
      const uint64_t number = static_cast<uint64_t>(slot) + 1;
      out[0] = number;
      out[1] = number << kRgfxContextObjIdShift;
      out[2] = kRgfxContextVaBase + static_cast<uint64_t>(slot) * kRgfxContextVaSpan;
      out[3] = g_window;
      out[4] = g_record.region_size;
      if (out.size() >= 6) out[5] = kRgfxContextVaSpan;
      if (out.size() == 7) out[6] = 0;
      return 0;
    }
    case kRgfxSelWaitCompletions: {
      // Returns when the count of completions is no longer the one given. With no host
      // nothing completes, so only the context's close ends the wait.
      if (in.empty() || out.size() != 1) return kIOReturnBadArgument;
      uint32_t closes;
      {
        std::lock_guard<std::mutex> hold(g_lock);
        if (g_slot < 0) return kIOReturnNotOpen;
        closes = g_closes.load();
      }
      while (g_closes.load() == closes) shm::wait(&g_closes, closes, -1);
      return kIOReturnNotOpen;
    }
    default:
      return kIOReturnUnsupported;
  }
}

int32_t trap(uint32_t type, uint32_t index, const uint64_t*) {
  if (!g_present) return kIOReturnUnsupported;
  if ((type & 0xffff) == kIOGPUDeviceClient && index == kIOGPUTrapBackgroundAppRole) return 0;
  return kIOReturnUnsupported;
}

// ---- shared events' ports ------------------------------------------------------------------------

uint64_t event_port_open() {
  if (g_host.empty()) return 0;
  tell_gone_ports();
  uint64_t name = 0;
  return any_call(gpulink::kEventPort, {}, &name) == 0 ? name : 0;
}

int32_t event_method(uint64_t name, uint32_t selector, std::span<const uint64_t> in,
                     std::span<uint64_t> out) {
  // reims-vgpu's kRgfxSharedEventMethodExport and kRgfxSharedEventMethodImport: the context,
  // the event's id and its listen queue's in; the device's status out, and the value for an
  // import.
  if (g_host.empty()) return kIOReturnUnsupported;
  const bool exporting = selector == kEventExport;
  if ((!exporting && selector != kEventImport) || in.size() != 3 || out.size() != (exporting ? 1u : 2u))
    return kIOReturnUnsupported;
  {
    // The caller's context is its client's, which it has open.
    std::lock_guard<std::mutex> hold(g_lock);
    if (g_opens == 0) return kIOReturnBadArgument;
  }
  tell_gone_ports();
  std::vector<uint8_t> none;
  const uint64_t args[] = {name, in[0], in[1], in[2]};
  return host_method(0, args, std::string(), 0, out, none,
                     exporting ? gpulink::kEventExport : gpulink::kEventImport);
}

void event_port_gone(uint64_t name) {
  if (!g_gone) return;
  shm::Hold hold(g_gone->lock);
  if (g_gone->count < sizeof g_gone->names / sizeof g_gone->names[0]) g_gone->names[g_gone->count++] = name;
}

namespace {
// The display's connection to the host: the thread that shows swaps is its only user.
int g_display_fd = -1;
int g_display_pid = 0;

int32_t display_call(gpulink::Op op, std::initializer_list<uint64_t> in, uint64_t* out0 = nullptr,
                     uint64_t* out1 = nullptr) {
  if (g_host.empty()) return kIOReturnUnsupported;
  if (g_display_pid != getpid()) {  // a fork's child: the parent's connection is not its own
    if (g_display_fd >= 0) ::close(g_display_fd);
    g_display_fd = -1;
    g_display_pid = getpid();
  }
  if (g_display_fd < 0) g_display_fd = dial();
  if (g_display_fd < 0) return kIOReturnNotReady;
  const int32_t r = plain_call(g_display_fd, op, in, out0, out1);
  if (r == kIOReturnNotReady) {  // no answer, or the port names no event
    ::close(g_display_fd);
    g_display_fd = -1;
  }
  return r;
}
}  // namespace

bool event_wait(uint64_t name, uint64_t value, uint32_t timeout_ms) {
  return display_call(gpulink::kEventWait, {name, value, timeout_ms}) == 0;
}

void event_signal(uint64_t name, uint64_t value) { display_call(gpulink::kEventSignal, {name, value}); }

gpulink::SwapResult swap_surface(uint32_t surface, uint64_t since_ns, uint64_t period_ns,
                                 uint64_t wait_name, uint64_t wait_value, uint32_t timeout_ms,
                                 uint64_t signal_name, uint64_t signal_value, uint32_t swap,
                                 uint64_t not_before_ns, bool* hidden) {
  // A host from before the swap's id and time takes the request without them (gpu_link.h's
  // ask_swap): its swaps are then shown as they were before, with no times told of them.
  static std::atomic<bool> g_plain_swaps{false};
  if (hidden) *hidden = false;
  uint64_t out = 0, out1 = 0;
  bool plain = g_plain_swaps.load(std::memory_order_relaxed);
  const int32_t result = gpulink::ask_swap(
      [&](bool whole) {
        out = 0;
        out1 = 0;
        if (whole)
          return display_call(gpulink::kSwap, {surface, since_ns, period_ns, wait_name, wait_value, timeout_ms,
                                               signal_name, signal_value, swap, not_before_ns},
                              &out, &out1);
        return display_call(gpulink::kSwap, {surface, since_ns, period_ns, wait_name, wait_value, timeout_ms,
                                             signal_name, signal_value},
                            &out, &out1);
      },
      kIOReturnBadArgument, &plain);
  if (plain && !g_plain_swaps.exchange(true, std::memory_order_relaxed))
    logf("ikernel: the GPU's host takes a swap without its id and time: an older one, which tells no swap's time");
  if (result == kIOReturnUnsupported) return gpulink::SwapResult::Separate;
  // A lost reply may follow a completed present. Do not replay it.
  // The caller must retire its registered front before any recovery RPC.
  const auto swap_result = gpulink::swap_reply(result == 0, out);
  if (hidden) *hidden = (swap_result == gpulink::SwapResult::Panel && out1 == gpulink::kPresentHidden);
  return swap_result;
}

bool frame_thread(bool compositor, bool launch) {
  if (g_host.empty()) return false;
  // A connection of its own: the display's is the swap thread's alone, and this is asked once
  // a thread.
  const int fd = dial();
  if (fd < 0) return false;
  const uint64_t kind = compositor ? 1ull : launch ? 2ull : 0ull;
  const int32_t r =
      plain_call(fd, gpulink::kFrameThread, {static_cast<uint64_t>(syscall(SYS_gettid)), kind});
  ::close(fd);
  return r == 0;
}

bool color_matrix(const float m[9], uint64_t generation) {
  if (g_host.empty()) return false;
  float cur[9];
  {
    std::lock_guard<std::mutex> hold(g_color_lock);
    if (g_color_unsupported) return false;
    if (generation != 0 && generation < g_color_gen) return true;
    if (generation != 0) g_color_gen = generation;
    if (g_color_in_flight) {
      // Another thread is delivering a matrix on the GPU link; hand it the latest matrix so
      // gpu-host receives updates in order without racing concurrent pooled connections.
      memcpy(g_color_next, m, sizeof g_color_next);
      g_color_pending = true;
      return true;
    }
    if (g_color_sent && memcmp(g_color_last, m, sizeof g_color_last) == 0) return true;
    g_color_in_flight = true;
    memcpy(cur, m, sizeof cur);
  }
  for (;;) {
    uint64_t args[9];
    for (int i = 0; i < 9; ++i) {
      uint32_t bits = 0;
      memcpy(&bits, &cur[i], sizeof bits);
      args[i] = bits;
    }
    const int32_t r = any_call(
        gpulink::kDisplayColor,
        {args[0], args[1], args[2], args[3], args[4], args[5], args[6], args[7], args[8]});
    std::lock_guard<std::mutex> hold(g_color_lock);
    if (r == kIOReturnUnsupported) {
      g_color_unsupported = true;
      g_color_sent = false;
      g_color_pending = false;
      g_color_in_flight = false;
      return false;
    }
    const bool ok = (r == 0);
    if (ok) {
      memcpy(g_color_last, cur, sizeof g_color_last);
      g_color_sent = true;
    } else {
      g_color_sent = false;
    }
    if (!g_color_pending) {
      g_color_in_flight = false;
      return ok;
    }
    g_color_pending = false;
    if (g_color_sent && memcmp(g_color_last, g_color_next, sizeof g_color_last) == 0) {
      g_color_in_flight = false;
      return true;
    }
    memcpy(cur, g_color_next, sizeof cur);
  }
}

bool present_surface(uint32_t surface, bool* copied, uint64_t since_ns, uint64_t period_ns, uint32_t swap,
                     uint64_t not_before_ns, bool* hidden, bool pace_hidden) {
  uint64_t out = 0;
  const int32_t r =
      pace_hidden
          ? display_call(gpulink::kPresent,
                         {surface, since_ns, period_ns, swap, not_before_ns, gpulink::kPresentPaceHidden}, &out)
          : display_call(gpulink::kPresent, {surface, since_ns, period_ns, swap, not_before_ns}, &out);
  const bool shown = r == 0;
  if (copied) *copied = shown && out == 1;
  if (hidden) *hidden = !shown && out == gpulink::kPresentHidden;
  return shown;
}

int shown(int* link, Shown* out, int max, uint32_t timeout_ms, unsigned feedback) {
  if (g_host.empty()) return -1;
  if (*link < 0) *link = dial();
  if (*link < 0) return -1;
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = gpulink::kShown;
  rq.in[rq.scalars_in++] = timeout_ms;
  if (feedback) rq.in[rq.scalars_in++] = feedback;
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  if (!exchange(*link, rq, nullptr, rp, bytes)) return -1;
  if (rp.result != 0) return -2;
  return gpulink::read_shown(rp, out, max);
}

bool surface_ram(int* fd, uint64_t* size, bool* polling) {
  if (g_host.empty()) return false;
  std::lock_guard<std::mutex> hold(g_ram_lock);
  if (g_ram_fd >= 0 && g_ram_fd < fileport::kPrivate && !owns_low_ram_fd()) {
    g_ram_fd = -1;
    g_ram_size = 0;
  }
  if (g_ram_fd == -1) {
    g_ram_fd = -2;
    const int link = dial();
    if (link >= 0) {
      gpulink::Request rq{};
      rq.magic = gpulink::kMagic;
      rq.op = gpulink::kSurfaceRam;
      gpulink::Reply rp{};
      std::vector<uint8_t> bytes;
      int file = -1;
      if (exchange(link, rq, nullptr, rp, bytes, &file) && rp.result == 0 && file >= 0 && rp.out[0] != 0) {
        int backing = prefer_private(file);
        if (backing < fileport::kPrivate) {
          struct stat st;
          if (fstat(backing, &st) < 0) {
            ::close(backing);
            ::close(link);
            g_ram_fd = -1;
            return false;
          }
          g_ram_dev = st.st_dev;
          g_ram_ino = st.st_ino;
        }
        g_ram_size = rp.out[0];
        g_ram_polling = rp.scalars_out >= 2 && (rp.out[1] & gpulink::kSurfacePolling);
        g_ram_fd = backing;
      } else if (file >= 0) {
        ::close(file);
      }
      ::close(link);
    }
  }
  if (g_ram_fd < 0) return false;
  *fd = g_ram_fd;
  *size = g_ram_size;
  if (polling) *polling = g_ram_polling;
  return true;
}

void surface_publish(uint32_t id) { any_call(gpulink::kSurfacePublish, {id}); }

void surface_lock(uint32_t id, bool read_only) { any_call(gpulink::kSurfaceLock, {id, read_only ? 1u : 0u}); }

bool surface_gone(uint32_t id) { return any_call(gpulink::kSurfaceGone, {id}) == 0; }

bool surface_client_gone(uint64_t client) {
  uint64_t echoed = 0;
  return client && any_call(gpulink::kSurfaceClientGone, {client}, &echoed) == 0 && echoed == client;
}

uint32_t released_surfaces(std::span<const uint32_t> ids) {
  if (g_host.empty() || ids.empty() || ids.size() > gpulink::kScalars) return 0;
  const int fd = take_plain();
  if (fd < 0) return 0;
  gpulink::Request rq{};
  rq.magic = gpulink::kMagic;
  rq.op = gpulink::kSurfacePoll;
  rq.scalars_in = static_cast<uint32_t>(ids.size());
  rq.scalars_out = 1;
  std::copy(ids.begin(), ids.end(), rq.in);
  gpulink::Reply rp{};
  std::vector<uint8_t> bytes;
  const bool ok = exchange(fd, rq, nullptr, rp, bytes);
  give_plain(fd, ok);
  if (!ok || rp.result || rp.scalars_out != 1 || rp.struct_out_size ||
      (rp.out[0] >> ids.size())) return 0;
  return static_cast<uint32_t>(rp.out[0]);
}

}  // namespace idroid::gpu
