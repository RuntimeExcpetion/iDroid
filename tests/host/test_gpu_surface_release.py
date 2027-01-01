# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise async SurfaceBlockRelease and RGFX_BLOCK_RELEASE_UNHELD in gpu-host."""
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SOURCE = (ROOT / 'gpu/host/gpu-host.cpp').read_text()


def methods(first, after):
    start = SOURCE.index(first)
    return SOURCE[start:SOURCE.index(after, start)]


HARNESS = r'''
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "gpu/host/queue_waiters.hpp"
#include "gpu/host/surface_writes.hpp"
using idroid::QueueWaiters;
using idroid::SurfaceWrites;

#define VERBOSE(...) ((void)0)
#ifdef __APPLE__
#define pthread_setname_np(th, name) pthread_setname_np(name)
#endif

constexpr int32_t kIOReturnSuccess = 0;
constexpr int32_t kIOReturnBadArgument = -536870206;
constexpr int32_t kIOReturnUnsupported = -536870201;
constexpr int32_t kIOReturnNoResources = -536870198;
constexpr int32_t kIOReturnTimeout = -536870186;
constexpr int32_t kIOReturnAborted = -536870165;
constexpr uint32_t RGFX_CMD_BLOCK_UNSHARE = 1;
constexpr uint32_t RGFX_CMD_BLOCK_RELEASE = 2;
constexpr uint32_t RGFX_EVT_COMPLETE = 3;
constexpr uint32_t RGFX_CMD_SURFACE_PAGES = 4;
constexpr uint32_t RGFX_CMD_BLOCK_SHARE = 5;
constexpr uint32_t RGFX_CMD_SURFACE_DOWNLOAD = 6;
constexpr uint32_t RGFX_STATUS_OK = 0;
constexpr uint32_t RGFX_STATUS_REFUSED = 1;
constexpr uint32_t RGFX_BLOCK_RELEASE_NO_CLIENT = 1u << 0;
constexpr uint32_t RGFX_BLOCK_RELEASE_UNHELD = 1u << 1;
constexpr uint32_t RGFX_SURFACE_PAGES_CACHED = 1u << 0;
constexpr uint32_t RGFX_SURFACE_PAGES_DEFERRED = 1u << 1;
constexpr uint32_t RGFX_SURFACE_PAGES_ATTACH = 1u << 2;
constexpr uint64_t kPage = 4096;
constexpr uint64_t kSurfaceSpan = 4096;
constexpr uint64_t kSurfaceTotal = 65536;
constexpr uint64_t kSurfaceTaken = 65536;
constexpr uint64_t kSurfaceGenAt = 0;
constexpr uint64_t kSurfaceClientsAt = 16;
constexpr uint64_t kSurfaceRunsFrom = 64;
constexpr uint64_t kSurfaceRamBase = 0x100000000ull;

namespace gpulink {
constexpr uint64_t kSurfaceBlockDefer = 2u;
struct Reply {
  uint64_t out[8]{};
  uint64_t map_offset = 0, map_size = 0;
};
}  // namespace gpulink

struct RgfxMsgHeader { uint32_t type = 0; };
struct RgfxBlockGrant {
  RgfxMsgHeader header;
  uint32_t context = 0;
  uint64_t offset = 0, size = 0;
};
struct RgfxBlockRelease {
  RgfxMsgHeader header;
  uint32_t context = 0;
  uint32_t flags = 0;
  uint64_t offset = 0, size = 0;
};
struct RgfxPageRun {
  uint64_t addr = 0, length = 0;
};
struct RgfxSurfacePages {
  RgfxMsgHeader header;
  uint32_t context = 0;
  uint32_t run_count = 0;
  uint64_t block_offset = 0, block_size = 0, runs_offset = 0, length = 0;
};
struct RgfxSurfacePagesCache {
  uint32_t flags = 0;
  uint32_t reserved = 0;
};
struct RgfxSurfacePagesLayout {
  uint32_t words[4]{};
};
struct RgfxSurfaceDownload {
  RgfxMsgHeader header;
  uint64_t block_offset = 0;
};
constexpr size_t RGFX_SURFACE_PAGES_CACHE_OFFSET = sizeof(RgfxSurfacePages);
constexpr size_t RGFX_SURFACE_PAGES_LAYOUT_OFFSET =
    sizeof(RgfxSurfacePages) + sizeof(RgfxSurfacePagesCache);
struct ControlMessage { const void* data; size_t size; };
template <typename T>
ControlMessage bytes_of(const T& v) { return {&v, sizeof v}; }
static void say(const char*, ...) {}
static bool peer_gone(int) { return false; }

struct Client {
  uint64_t id = 1;
  uint32_t context = 7;
  int calls = 0;
  std::atomic<bool> closed{false};
  std::condition_variable wakes_changed;
};

struct SurfaceBlock {
  uint32_t surface = 0;
  uint64_t offset = 0, size = 0, serial = 0, ram_offset = 0, length = 4096, cpu_gen = 0;
  std::map<uint64_t, int> holds;
  bool making = false;
  bool releasing = false;
  bool idle = false;
  bool presented = false;
  bool release_refused = false;
  bool unheld = false;
  bool deferred = false;
  bool written = false;
  uint32_t last_context = 0;
  std::chrono::steady_clock::time_point idle_since{};
  bool syncing = false;
  int warm_pins = 0;
  SurfaceWrites::List writes;
};

uint64_t rgfxSharedTextureUnnameMessage(uint64_t name) { return name; }

struct Host {
  struct SharedTextureToken { uint64_t name; bool exporting; };
  std::unordered_map<uint32_t, SharedTextureToken> shared_textures_;
  struct BlockReturn {
    Client* owner;
    uint64_t seqno, offset, bytes;
  };
  static constexpr size_t kReturnSlots = 8;
  static constexpr size_t kMaxSurfaceReturns = 32;
  struct PendingSurfaceBlock {
    const Client* owner;
    uint64_t seqno, offset, bytes;
  };
  struct SurfaceReturn {
    Client* owner;
    uint32_t context;
    uint32_t surface;
    uint64_t offset;
    uint64_t seqno;
  };
  static constexpr size_t kMaxIdlePresentedBlocks = 2;
  static constexpr uint64_t kMaxIdlePresentedBytes = 256ull << 20;
  static constexpr auto kIdlePresentedTtl = std::chrono::seconds(3);
  static constexpr size_t kMaxIdleOtherBlocks = 4;
  static constexpr uint64_t kLowRamIdleOtherBytes = 56ull << 20;
  static constexpr uint64_t kMaxIdleOtherBytes = 128ull << 20;
  static constexpr uint64_t kLowRamBytes = 13ull << 29;
  static constexpr auto kIdleOtherTtl = std::chrono::milliseconds(50);
  uint64_t idle_other_bytes_ = kMaxIdleOtherBytes;
  uint8_t region_buf_[40 * kSurfaceTotal]{};
  volatile uint8_t* region_ = region_buf_;

  std::mutex blocks_lock_;
  std::condition_variable blocks_changed_;
  uint32_t reclaiming_ = 0;
  uint64_t surface_return_seqno_ = 0;
  std::array<BlockReturn, kReturnSlots> returns_{};
  size_t returns_count_ = 0;
  std::vector<PendingSurfaceBlock> pending_surface_blocks_;
  std::map<uint64_t, uint64_t> free_;

  int ram_fd_ = -1;
  uint64_t ram_size_ = 0;
  bool surfaces_in_place_ = true;
  bool surfaces_deferred_ = true;
  std::mutex lock_;
  std::mutex surface_lock_;
  std::condition_variable surface_changed_;
  size_t surface_retire_waiters_ = 0;
  std::map<uint32_t, SurfaceBlock> surfaces_;
  std::unordered_map<uint64_t, SurfaceBlock*> surfaces_by_offset_;
  std::unordered_set<uint32_t> cpu_written_surfaces_;
  bool cpu_written_overflow_ = false;
  QueueWaiters queue_waiters_;
  SurfaceWrites surface_writes_;
  std::thread surface_worker_;
  std::deque<SurfaceReturn> surface_returns_;
  std::condition_variable surface_returns_changed_;
  std::atomic<size_t> idle_surfaces_{0};
  std::atomic<bool> idle_evict_pending_{false};
  uint64_t surface_serials_ = 0;
  uint64_t surface_locks_ = 0, surface_downloads_ = 0;
  uint64_t surface_unheld_releases_ = 0, surface_idle_hits_ = 0;
  uint64_t surface_deferred_made_ = 0, surface_deferred_attached_ = 0;
  uint32_t surfaces_refused_ = 0, surface_downloads_refused_ = 0, surface_waits_out_ = 0;

  std::mutex mock_lock_;
  std::condition_variable mock_cv_;
  bool block_release_ = false;
  bool release_entered_ = false;
  uint32_t next_status_ = RGFX_STATUS_OK;
  uint32_t next_attach_status_ = RGFX_STATUS_OK;
  uint32_t last_flags_ = 0;
  uint32_t last_clients_at_ = 0;
  uint32_t last_pages_flags_ = 0;
  uint32_t last_pages_run_count_ = 0;
  int unshare_count_ = 0;
  int attach_count_ = 0;
  int release_count_ = 0;
  std::vector<uint32_t> posted_cmds_;
  uint64_t reclaimed_offset_ = 0;
  int reclaimed_count_ = 0;

  static void store32(volatile uint8_t* p, uint32_t v) {
    memcpy(const_cast<uint8_t*>(p), &v, sizeof v);
  }
  static void store64(volatile uint8_t* p, uint64_t v) {
    memcpy(const_cast<uint8_t*>(p), &v, sizeof v);
  }
  bool still_runs(uint64_t, uint64_t) const { return false; }
  bool finished_alone(uint64_t, uint64_t) const { return false; }
  uint32_t load32(uint64_t off) const {
    uint32_t v = 0;
    memcpy(&v, region_buf_ + off, sizeof v);
    return v;
  }
  bool present_none(const char*, uint64_t) { return false; }
  uint32_t status_of(const std::vector<uint8_t>& r) {
    return r.empty() ? RGFX_STATUS_REFUSED : r[0];
  }
  void zero_block(uint64_t offset, uint64_t bytes) {
    memset(region_buf_ + offset, 0, bytes);
  }
  void reclaim_block(uint64_t offset, uint64_t bytes) {
    {
      std::lock_guard<std::mutex> hold(blocks_lock_);
      ++reclaiming_;
    }
    zero_block(offset, bytes);
    {
      std::lock_guard<std::mutex> hold(blocks_lock_);
      give_block(offset, bytes);
      --reclaiming_;
    }
    blocks_changed_.notify_all();
    {
      std::lock_guard<std::mutex> g(mock_lock_);
      reclaimed_offset_ = offset;
      ++reclaimed_count_;
      mock_cv_.notify_all();
    }
  }
  int32_t post(ControlMessage msg) {
    if (msg.size == sizeof(RgfxBlockGrant)) {
      RgfxBlockGrant grant{};
      memcpy(&grant, msg.data, sizeof grant);
      if (grant.header.type == RGFX_CMD_BLOCK_UNSHARE) {
        std::lock_guard<std::mutex> g(mock_lock_);
        ++unshare_count_;
      }
    }
    return kIOReturnSuccess;
  }
  template <typename Gone>
  int32_t post(ControlMessage msg, uint32_t, std::vector<uint8_t>* reply, std::nullptr_t, Gone) {
    RgfxMsgHeader hdr{};
    assert(msg.size >= sizeof hdr);
    memcpy(&hdr, msg.data, sizeof hdr);
    if (hdr.type == RGFX_CMD_SURFACE_PAGES) {
      assert(msg.size == RGFX_SURFACE_PAGES_LAYOUT_OFFSET ||
             msg.size == RGFX_SURFACE_PAGES_LAYOUT_OFFSET + sizeof(RgfxSurfacePagesLayout));
      RgfxSurfacePages pages{};
      RgfxSurfacePagesCache cache{};
      memcpy(&pages, msg.data, sizeof pages);
      memcpy(&cache, static_cast<const uint8_t*>(msg.data) + RGFX_SURFACE_PAGES_CACHE_OFFSET, sizeof cache);
      const bool is_attach = (cache.flags & RGFX_SURFACE_PAGES_ATTACH) != 0;
      if (is_attach) {
        assert(pages.run_count == 1);
        assert(cache.flags == (RGFX_SURFACE_PAGES_CACHED | RGFX_SURFACE_PAGES_ATTACH));
      }
      std::lock_guard<std::mutex> g(mock_lock_);
      last_pages_flags_ = cache.flags;
      last_pages_run_count_ = pages.run_count;
      if (is_attach) ++attach_count_;
      posted_cmds_.push_back(RGFX_CMD_SURFACE_PAGES);
      reply->assign(1, static_cast<uint8_t>(is_attach ? next_attach_status_ : RGFX_STATUS_OK));
      return kIOReturnSuccess;
    }
    if (hdr.type == RGFX_CMD_SURFACE_DOWNLOAD) {
      std::lock_guard<std::mutex> g(mock_lock_);
      posted_cmds_.push_back(RGFX_CMD_SURFACE_DOWNLOAD);
      reply->assign(1, RGFX_STATUS_OK);
      return kIOReturnSuccess;
    }
    RgfxBlockRelease rel{};
    assert(msg.size == sizeof rel);
    memcpy(&rel, msg.data, sizeof rel);
    std::unique_lock<std::mutex> g(mock_lock_);
    last_flags_ = rel.flags;
    last_clients_at_ = load32(rel.offset + kSurfaceClientsAt);
    ++release_count_;
    posted_cmds_.push_back(RGFX_CMD_BLOCK_RELEASE);
    release_entered_ = true;
    mock_cv_.notify_all();
    mock_cv_.wait(g, [&] { return !block_release_; });
    reply->assign(1, static_cast<uint8_t>(next_status_));
    return kIOReturnSuccess;
  }
''' + methods('  struct BlockDeadline {', '  // Reclaim detached pages') + methods('  // Returns an already-zeroed block to free_', '  // Whether [offset, offset + length)') + methods('  // Records that a CPU writer', '  // ---- the display\'s events') + r'''
};

int main() {
  // 1. Async SurfaceBlockRelease returns immediately while BLOCK_RELEASE is blocked,
  //    pins c.calls through completion, and propagates RGFX_BLOCK_RELEASE_UNHELD.
  {
    auto& h = *new Host();
    h.surface_worker_ = std::thread([&] { h.surface_release_loop(); });
    Client c;
    c.calls = 1;  // active kMethod call
    const uint64_t off = kSurfaceTotal;
    auto& b = h.surfaces_[42];
    b.surface = 42;
    b.offset = off;
    b.size = 4096;
    b.holds[c.id] = 1;
    b.unheld = true;
    Host::store32(h.region_ + off + kSurfaceClientsAt, 1);
    h.surfaces_by_offset_[off] = &b;

    {
      std::lock_guard<std::mutex> g(h.mock_lock_);
      h.block_release_ = true;
    }
    const auto t0 = std::chrono::steady_clock::now();
    assert(h.surface_let_go(c, off) == kIOReturnSuccess);
    assert(h.surface_let_go(c, off) == kIOReturnBadArgument);  // duplicate release rejected
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    assert(elapsed_ms < 50);

    // Wait until background worker actually enters post(RGFX_CMD_BLOCK_RELEASE).
    {
      std::unique_lock<std::mutex> g(h.mock_lock_);
      assert(h.mock_cv_.wait_for(g, std::chrono::seconds(2), [&] { return h.release_entered_; }));
      assert(h.last_flags_ == (RGFX_BLOCK_RELEASE_NO_CLIENT | RGFX_BLOCK_RELEASE_UNHELD));
    }
    assert(h.load32(off + kSurfaceClientsAt) == 0);
    // Client is pinned (+1) and surface remains releasing until device answers.
    {
      std::lock_guard<std::mutex> g(h.lock_);
      assert(c.calls == 2);
    }
    {
      std::lock_guard<std::mutex> g(h.surface_lock_);
      assert(h.surfaces_.count(42) == 1 && h.surfaces_.at(42).releasing);
    }

    // Unblock device reply; verify surface erased, block reclaimed, and client unpinned.
    {
      std::lock_guard<std::mutex> g(h.mock_lock_);
      h.block_release_ = false;
    }
    h.mock_cv_.notify_all();
    {
      std::unique_lock<std::mutex> g(h.lock_);
      c.closed = true;
      --c.calls;  // kMethod returned
      assert(c.wakes_changed.wait_for(g, std::chrono::seconds(2), [&] { return c.calls == 0; }));
    }
    assert(h.reclaimed_count_ == 1 && h.reclaimed_offset_ == off);
    assert(h.surface_unheld_releases_ == 1);
    assert(h.surfaces_.empty() && h.surfaces_by_offset_.empty());
    h.surface_worker_.detach();
  }

  // 2. Live surface (unheld == false) stays warm in the idle cache without immediate
  //    BLOCK_RELEASE (sends BLOCK_UNSHARE, does not pin c.calls), and evicts LRU past
  //    kMaxIdleSurfaceBlocks while waiting for b.syncing and preserving writeback (flags == 0).
  {
    auto& h = *new Host();
    h.surface_worker_ = std::thread([&] { h.surface_release_loop(); });
    Client c;
    c.calls = 1;
    for (uint32_t i = 0; i < 3; ++i) {
      const uint32_t id = 100 + i;
      const uint64_t off = (i + 1) * kSurfaceTotal;
      auto& b = h.surfaces_[id];
      b.surface = id;
      b.offset = off;
      b.size = 4096;
      b.length = 4096;
      b.holds[c.id] = 1;
      b.presented = true;
      b.syncing = (i == 0);
      b.unheld = false;
      Host::store32(h.region_ + off + kSurfaceClientsAt, 1);
      h.surfaces_by_offset_[off] = &b;
    }

    // First two live surfaces enter idle cache without sending BLOCK_RELEASE.
    assert(h.surface_let_go(c, kSurfaceTotal) == kIOReturnSuccess);
    assert(h.surface_let_go(c, 2 * kSurfaceTotal) == kIOReturnSuccess);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    {
      std::lock_guard<std::mutex> g(h.mock_lock_);
      assert(h.unshare_count_ == 2);
      assert(!h.release_entered_);
    }
    assert(h.idle_surfaces_.load() == 2);
    assert(h.surfaces_.at(100).idle && h.surfaces_.at(101).idle);
    assert(c.calls == 1);  // idle cache does not pin client lifetime

    // Third live surface exceeds kMaxIdleSurfaceBlocks (2), evicting oldest (surface 100).
    // Surface 100 has b.syncing == true, so worker waits until syncing clears.
    assert(h.surface_let_go(c, 3 * kSurfaceTotal) == kIOReturnSuccess);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    {
      std::lock_guard<std::mutex> g(h.mock_lock_);
      assert(!h.release_entered_);
    }
    {
      std::lock_guard<std::mutex> g(h.surface_lock_);
      h.surfaces_.at(100).syncing = false;
    }
    h.surface_changed_.notify_all();
    {
      std::unique_lock<std::mutex> g(h.mock_lock_);
      assert(h.mock_cv_.wait_for(g, std::chrono::seconds(2), [&] { return h.reclaimed_count_ == 1; }));
      assert(h.reclaimed_offset_ == kSurfaceTotal);
      assert(h.last_flags_ == 0);  // live eviction keeps writeback
    }
    assert(h.idle_surfaces_.load() == 2);
    assert(h.surfaces_.count(100) == 0 && h.surfaces_.at(101).idle && h.surfaces_.at(102).idle);

    // Promoting an idle surface to unheld (as kSurfacePoll/surface_gone does) releases
    // it with RGFX_BLOCK_RELEASE_UNHELD.
    std::vector<Host::SurfaceReturn> unheld_evict;
    {
      std::lock_guard<std::mutex> g(h.surface_lock_);
      h.surfaces_.at(101).unheld = true;
      unheld_evict = h.collect_idle_evictions_locked(
          Host::kMaxIdlePresentedBlocks, Host::kMaxIdlePresentedBytes,
          std::chrono::steady_clock::now(), false);
    }
    assert(unheld_evict.size() == 1 && unheld_evict[0].surface == 101);
    h.enqueue_surface_releases(std::move(unheld_evict));
    {
      std::unique_lock<std::mutex> g(h.mock_lock_);
      assert(h.mock_cv_.wait_for(g, std::chrono::seconds(2), [&] { return h.reclaimed_count_ == 2; }));
      assert(h.reclaimed_offset_ == 2 * kSurfaceTotal);
      assert(h.last_flags_ == (RGFX_BLOCK_RELEASE_NO_CLIENT | RGFX_BLOCK_RELEASE_UNHELD));
    }
    assert(h.surface_unheld_releases_ == 1);
    // Non-presented surface gets short grace window (50 ms) and auto-reaps via worker.
    {
      const uint32_t id = 109;
      const uint64_t off = 4 * kSurfaceTotal;
      auto& b = h.surfaces_[id];
      b.surface = id;
      b.offset = off;
      b.size = 4096;
      b.length = 4096;
      b.holds[c.id] = 1;
      b.presented = false;
      b.unheld = false;
      Host::store32(h.region_ + off + kSurfaceClientsAt, 1);
      h.surfaces_by_offset_[off] = &b;
      assert(h.surface_let_go(c, off) == kIOReturnSuccess);
      assert(h.idle_surfaces_.load() == 2);
      std::unique_lock<std::mutex> g(h.mock_lock_);
      assert(h.mock_cv_.wait_for(g, std::chrono::seconds(2), [&] { return h.reclaimed_count_ == 3; }));
      assert(h.reclaimed_offset_ == off);
      assert(h.idle_surfaces_.load() == 1);
    }
    {
      std::unique_lock<std::mutex> g(h.lock_);
      c.closed = true;
      --c.calls;
      assert(c.wakes_changed.wait_for(g, std::chrono::seconds(2), [&] { return c.calls == 0; }));
    }
    h.surface_worker_.detach();
  }

  // 3. Refused async release clears b.releasing, sets b.release_refused, and keeps the block.
  {
    auto& h = *new Host();
    h.next_status_ = RGFX_STATUS_REFUSED;
    h.surface_worker_ = std::thread([&] { h.surface_release_loop(); });
    Client c;
    c.calls = 1;
    const uint64_t off = 3 * kSurfaceTotal;
    auto& b = h.surfaces_[77];
    b.surface = 77;
    b.offset = off;
    b.size = 4096;
    b.holds[c.id] = 1;
    b.unheld = true;  // trigger immediate async release path
    h.surfaces_by_offset_[off] = &b;

    assert(h.surface_let_go(c, off) == kIOReturnSuccess);
    {
      std::unique_lock<std::mutex> g(h.lock_);
      c.closed = true;
      --c.calls;
      assert(c.wakes_changed.wait_for(g, std::chrono::seconds(2), [&] { return c.calls == 0; }));
    }
    assert(h.reclaimed_count_ == 0);
    assert(h.surfaces_.count(77) == 1 && !h.surfaces_.at(77).releasing &&
           h.surfaces_.at(77).release_refused);
    h.surface_worker_.detach();
  }

  // 4. Full GPU region: a client's delayed async surface release supplies space for an
  //    immediate replacement allocation even when the device reply exceeds the 200 ms interval.
  {
    auto& h = *new Host();
    h.surface_worker_ = std::thread([&] { h.surface_release_loop(); });
    Client c;
    c.calls = 1;
    const uint64_t off = kSurfaceTotal;
    auto& b = h.surfaces_[104];
    b.surface = 104;
    b.offset = off;
    b.size = 4096;
    b.holds[c.id] = 1;
    b.unheld = true;  // direct async surface release path
    Host::store32(h.region_ + off + kSurfaceClientsAt, 1);
    h.surfaces_by_offset_[off] = &b;
    {
      std::lock_guard<std::mutex> g(h.mock_lock_);
      h.block_release_ = true;
    }

    assert(h.surface_let_go(c, off) == kIOReturnSuccess);
    {
      std::unique_lock<std::mutex> g(h.mock_lock_);
      assert(h.mock_cv_.wait_for(g, std::chrono::seconds(2), [&] { return h.release_entered_; }));
    }

    // Release device reply after 260 ms (> 200 ms wait_for_blocks interval).
    std::thread unblocker([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(260));
      {
        std::lock_guard<std::mutex> g(h.mock_lock_);
        h.block_release_ = false;
      }
      h.mock_cv_.notify_all();
    });

    uint64_t got = 0;
    bool allocated = false;
    Host::BlockDeadline deadline{};
    {
      std::unique_lock<std::mutex> blocks(h.blocks_lock_);
      for (;;) {
        if (h.take_block(kSurfaceTaken, 4096, &got, &c, deadline.through, deadline.surface_through)) {
          allocated = true;
          break;
        }
        if (!h.wait_for_blocks(blocks, deadline, &c, kSurfaceTaken, 4096)) break;
      }
    }
    unblocker.join();
    assert(allocated && got == off);
    {
      std::unique_lock<std::mutex> g(h.lock_);
      c.closed = true;
      --c.calls;
      assert(c.wakes_changed.wait_for(g, std::chrono::seconds(2), [&] { return c.calls == 0; }));
    }
    h.surface_worker_.detach();
  }

  // 5. Full GPU region: a refused async surface release wakes the waiting allocator promptly.
  {
    auto& h = *new Host();
    h.next_status_ = RGFX_STATUS_REFUSED;
    h.surface_worker_ = std::thread([&] { h.surface_release_loop(); });
    Client c;
    c.calls = 1;
    const uint64_t off = kSurfaceTotal;
    auto& b = h.surfaces_[105];
    b.surface = 105;
    b.offset = off;
    b.size = 4096;
    b.holds[c.id] = 1;
    b.unheld = true;  // direct async surface release path
    Host::store32(h.region_ + off + kSurfaceClientsAt, 1);
    h.surfaces_by_offset_[off] = &b;
    {
      std::lock_guard<std::mutex> g(h.mock_lock_);
      h.block_release_ = true;
    }

    assert(h.surface_let_go(c, off) == kIOReturnSuccess);
    {
      std::unique_lock<std::mutex> g(h.mock_lock_);
      assert(h.mock_cv_.wait_for(g, std::chrono::seconds(2), [&] { return h.release_entered_; }));
    }

    std::thread refuser([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
      {
        std::lock_guard<std::mutex> g(h.mock_lock_);
        h.block_release_ = false;
      }
      h.mock_cv_.notify_all();
    });

    uint64_t got = 0;
    bool allocated = false;
    Host::BlockDeadline deadline{};
    const auto t0 = std::chrono::steady_clock::now();
    {
      std::unique_lock<std::mutex> blocks(h.blocks_lock_);
      for (;;) {
        if (h.take_block(kSurfaceTaken, 4096, &got, &c, deadline.through, deadline.surface_through)) {
          allocated = true;
          break;
        }
        if (!h.wait_for_blocks(blocks, deadline, &c, kSurfaceTaken, 4096)) break;
      }
    }
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    refuser.join();
    assert(!allocated && elapsed_ms < 500);
    {
      std::unique_lock<std::mutex> g(h.lock_);
      c.closed = true;
      --c.calls;
      assert(c.wakes_changed.wait_for(g, std::chrono::seconds(2), [&] { return c.calls == 0; }));
    }
    h.surface_worker_.detach();
  }

  // 6. Drop-before-first-present: promoting an idle non-presented block via
  //    mark_surface_presented_locked enforces presented-tier limits immediately
  //    and never leaks or underflows idle_surfaces_.
  {
    auto& h = *new Host();
    h.surface_worker_ = std::thread([&] { h.surface_release_loop(); });
    Client c;
    c.calls = 1;
    // Fill presented tier to kMaxIdlePresentedBlocks (2).
    for (uint32_t i = 0; i < 2; ++i) {
      const uint32_t id = 200 + i;
      const uint64_t off = (i + 1) * kSurfaceTotal;
      auto& b = h.surfaces_[id];
      b.surface = id;
      b.offset = off;
      b.size = 4096;
      b.length = 4096;
      b.holds[c.id] = 1;
      b.presented = true;
      h.surfaces_by_offset_[off] = &b;
      assert(h.surface_let_go(c, off) == kIOReturnSuccess);
    }
    // Drop a non-presented surface (enters idle short tier).
    const uint64_t off3 = 3 * kSurfaceTotal;
    auto& b3 = h.surfaces_[202];
    b3.surface = 202;
    b3.offset = off3;
    b3.size = 4096;
    b3.length = 4096;
    b3.holds[c.id] = 1;
    b3.presented = false;
    h.surfaces_by_offset_[off3] = &b3;
    assert(h.surface_let_go(c, off3) == kIOReturnSuccess);
    assert(h.idle_surfaces_.load() == 3);

    // Promote b3 while idle: oldest presented (200) evicts immediately.
    std::vector<Host::SurfaceReturn> evict;
    {
      std::lock_guard<std::mutex> g(h.surface_lock_);
      h.mark_surface_presented_locked(h.surfaces_.at(202), &evict);
    }
    assert(evict.size() == 1 && evict[0].surface == 200);
    h.enqueue_surface_releases(std::move(evict), /*allow_sync_fallback=*/false);
    {
      std::unique_lock<std::mutex> g(h.mock_lock_);
      assert(h.mock_cv_.wait_for(g, std::chrono::seconds(2), [&] { return h.reclaimed_count_ == 1; }));
      assert(h.reclaimed_offset_ == kSurfaceTotal);
    }
    // Clearing b3 and b2 later must leave idle_surfaces_ at 0.
    {
      std::lock_guard<std::mutex> g(h.surface_lock_);
      h.clear_idle_locked(h.surfaces_.at(202));
      h.clear_idle_locked(h.surfaces_.at(201));
    }
    assert(h.idle_surfaces_.load() == 0);
    {
      std::unique_lock<std::mutex> g(h.lock_);
      c.closed = true;
      --c.calls;
      assert(c.wakes_changed.wait_for(g, std::chrono::seconds(2), [&] { return c.calls == 0; }));
    }
    h.surface_worker_.detach();
  }

  // 7. Full-region pressure evicts live idle surface, tracks it in pending_surface_blocks_,
  //    and wait_for_blocks() waits until reclamation returns the block.
  {
    auto& h = *new Host();
    h.surface_worker_ = std::thread([&] { h.surface_release_loop(); });
    Client c;
    c.calls = 1;
    const uint64_t off = kSurfaceTotal;
    auto& b = h.surfaces_[300];
    b.surface = 300;
    b.offset = off;
    b.size = 4096;
    b.length = 4096;
    b.holds[c.id] = 1;
    b.presented = true;
    h.surfaces_by_offset_[off] = &b;
    assert(h.surface_let_go(c, off) == kIOReturnSuccess);
    assert(h.idle_surfaces_.load() == 1 && h.free_.empty());
    {
      std::lock_guard<std::mutex> g(h.mock_lock_);
      h.block_release_ = true;
    }
    std::vector<Host::SurfaceReturn> evict;
    {
      std::lock_guard<std::mutex> g(h.surface_lock_);
      evict = h.collect_idle_evictions_locked(0, 0, std::chrono::steady_clock::now(), false);
    }
    assert(evict.size() == 1);
    h.enqueue_surface_releases(std::move(evict), /*allow_sync_fallback=*/true);
    {
      std::unique_lock<std::mutex> g(h.mock_lock_);
      assert(h.mock_cv_.wait_for(g, std::chrono::seconds(2), [&] { return h.release_entered_; }));
      assert(h.last_flags_ == 0);  // live surface eviction preserves normal writeback
    }
    std::thread unblocker([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(40));
      {
        std::lock_guard<std::mutex> g(h.mock_lock_);
        h.block_release_ = false;
      }
      h.mock_cv_.notify_all();
    });
    uint64_t got = 0;
    bool allocated = false;
    Host::BlockDeadline deadline{};
    {
      std::unique_lock<std::mutex> blocks(h.blocks_lock_);
      for (;;) {
        if (h.take_block(kSurfaceTaken, 4096, &got, &c, deadline.through, deadline.surface_through)) {
          allocated = true;
          break;
        }
        if (!h.wait_for_blocks(blocks, deadline, &c, kSurfaceTaken, 4096)) break;
      }
    }
    unblocker.join();
    assert(allocated && got == off);
    {
      std::unique_lock<std::mutex> g(h.lock_);
      c.closed = true;
      --c.calls;
      assert(c.wakes_changed.wait_for(g, std::chrono::seconds(2), [&] { return c.calls == 0; }));
    }
    h.surface_worker_.detach();
  }

  // 8. Queue bound: enqueue_surface_releases enforces kMaxSurfaceReturns; nonblocking
  //    overflow re-parks as idle and drains automatically once worker unblocks.
  {
    auto& h = *new Host();
    h.surface_worker_ = std::thread([&] { h.surface_release_loop(); });
    Client c;
    c.calls = 1;
    {
      std::lock_guard<std::mutex> g(h.mock_lock_);
      h.block_release_ = true;
    }
    const uint32_t total = static_cast<uint32_t>(Host::kMaxSurfaceReturns) + 2;
    std::vector<Host::SurfaceReturn> items;
    for (uint32_t i = 0; i < total; ++i) {
      const uint32_t id = 400 + i;
      const uint64_t off = (i + 1) * kSurfaceTotal;
      auto& b = h.surfaces_[id];
      b.surface = id;
      b.offset = off;
      b.size = 4096;
      b.length = 4096;
      b.presented = true;
      b.unheld = true;
      b.releasing = true;
      h.surfaces_by_offset_[off] = &b;
      items.push_back({nullptr, c.context, id, off, 0});
    }
    // Enqueue first item and wait for worker to pop it and block inside post().
    h.enqueue_surface_releases({items[0]}, /*allow_sync_fallback=*/false);
    {
      std::unique_lock<std::mutex> g(h.mock_lock_);
      assert(h.mock_cv_.wait_for(g, std::chrono::seconds(2), [&] { return h.release_entered_; }));
    }
    // Enqueue kMaxSurfaceReturns + 1 more nonblocking items: at most kMaxSurfaceReturns stay queued,
    // overflow re-parks without blocking.
    std::vector<Host::SurfaceReturn> rest(items.begin() + 1, items.end());
    const auto t0 = std::chrono::steady_clock::now();
    h.enqueue_surface_releases(std::move(rest), /*allow_sync_fallback=*/false);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    assert(elapsed_ms < 50);
    {
      std::lock_guard<std::mutex> g(h.lock_);
      assert(h.surface_returns_.size() == Host::kMaxSurfaceReturns);
    }
    assert(h.idle_surfaces_.load() == 1);
    // Unblock worker: all total items (including re-parked overflow) must reclaim.
    {
      std::lock_guard<std::mutex> g(h.mock_lock_);
      h.block_release_ = false;
    }
    h.mock_cv_.notify_all();
    {
      std::unique_lock<std::mutex> g(h.mock_lock_);
      assert(h.mock_cv_.wait_for(g, std::chrono::seconds(2),
                                 [&] { return h.reclaimed_count_ == static_cast<int>(total); }));
    }
    assert(h.idle_surfaces_.load() == 0 && h.surfaces_.empty());
    {
      std::unique_lock<std::mutex> g(h.lock_);
      c.closed = true;
      --c.calls;
      assert(c.wakes_changed.wait_for(g, std::chrono::seconds(2), [&] { return c.calls == 0; }));
    }
    h.surface_worker_.detach();
  }

  // Deferred surface release behavior:
  //   a) unheld deferred dirty surface skips ATTACH and releases with UNHELD directly;
  //   b) clean live deferred surface skips ATTACH and releases directly;
  //   c) dirty live deferred surface sends ATTACH before BLOCK_RELEASE;
  //   d) failed ATTACH aborts release, preserves deferred, marks release_refused, counts refusal.
  {
    auto& h = *new Host();
    // (a) unheld + deferred + written -> no ATTACH, direct UNHELD release.
    {
      const uint64_t off = kSurfaceTotal;
      auto& b = h.surfaces_[501];
      b.surface = 501;
      b.offset = off;
      b.size = 4096;
      b.length = 4096;
      b.releasing = true;
      b.unheld = true;
      b.deferred = true;
      b.written = true;
      h.surfaces_by_offset_[off] = &b;
      assert(h.surface_release(7, 501, off));
      assert(h.attach_count_ == 0 && h.release_count_ == 1);
      assert(h.last_flags_ == (RGFX_BLOCK_RELEASE_NO_CLIENT | RGFX_BLOCK_RELEASE_UNHELD));
      assert(h.surface_unheld_releases_ == 1 && h.surface_deferred_attached_ == 0);
    }
    // (b) live clean deferred -> no ATTACH, direct BLOCK_RELEASE.
    {
      const uint64_t off = 2 * kSurfaceTotal;
      auto& b = h.surfaces_[502];
      b.surface = 502;
      b.offset = off;
      b.size = 4096;
      b.length = 4096;
      b.releasing = true;
      b.unheld = false;
      b.deferred = true;
      b.written = false;
      h.surfaces_by_offset_[off] = &b;
      assert(h.surface_release(7, 502, off));
      assert(h.attach_count_ == 0 && h.release_count_ == 2);
      assert(h.last_flags_ == 0 && h.surface_deferred_attached_ == 0);
    }
    // (c) live dirty deferred -> ATTACH first, then BLOCK_RELEASE.
    {
      h.posted_cmds_.clear();
      const uint64_t off = 3 * kSurfaceTotal;
      auto& b = h.surfaces_[503];
      b.surface = 503;
      b.offset = off;
      b.size = 4096;
      b.length = 4096;
      b.releasing = true;
      b.unheld = false;
      b.deferred = true;
      b.written = true;
      h.surfaces_by_offset_[off] = &b;
      assert(h.surface_release(7, 503, off));
      assert(h.attach_count_ == 1 && h.release_count_ == 3);
      assert(h.surface_deferred_attached_ == 1);
      assert(h.posted_cmds_.size() == 2 &&
             h.posted_cmds_[0] == RGFX_CMD_SURFACE_PAGES &&
             h.posted_cmds_[1] == RGFX_CMD_BLOCK_RELEASE);
    }
    // (d) live dirty deferred with ATTACH refused -> no BLOCK_RELEASE, deferred kept, release_refused set.
    {
      h.posted_cmds_.clear();
      h.next_attach_status_ = RGFX_STATUS_REFUSED;
      const uint64_t off = 4 * kSurfaceTotal;
      auto& b = h.surfaces_[504];
      b.surface = 504;
      b.offset = off;
      b.size = 4096;
      b.length = 4096;
      b.releasing = true;
      b.unheld = false;
      b.deferred = true;
      b.written = true;
      h.surfaces_by_offset_[off] = &b;
      assert(!h.surface_release(7, 504, off));
      assert(h.posted_cmds_.size() == 1 && h.posted_cmds_[0] == RGFX_CMD_SURFACE_PAGES);
      assert(h.surfaces_.count(504) == 1);
      assert(b.deferred && !b.releasing && b.release_refused);
      assert(h.surfaces_refused_ == 1 && h.surface_deferred_attached_ == 1);
      h.next_attach_status_ = RGFX_STATUS_OK;
    }
  }

  // Write lock on an existing clean block must survive idle eviction so a delayed replacement
  // surface_block() carrying a stale kSurfaceBlockDefer bit cannot defer its pages while the
  // writer has not yet touched the sparse memfd hole.
  {
    auto& h = *new Host();
    h.surface_worker_ = std::thread([&] { h.surface_release_loop(); });
    h.give_block(kSurfaceTotal, 4 * kSurfaceTotal);
    char tmpl[] = "/tmp/idroid-surface-hole-XXXXXX";
    const int ram_fd = mkstemp(tmpl);
    assert(ram_fd >= 0);
    unlink(tmpl);
    assert(ftruncate(ram_fd, 4 * kPage) == 0);
    h.ram_fd_ = ram_fd;
    h.ram_size_ = 4 * kPage;
    assert(h.surface_range_is_hole(0, kPage));

    Client c;
    c.id = 1;
    c.context = 7;
    c.calls = 1;
    // 1. Initial registration on untouched sparse hole creates a deferred block.
    const uint64_t in_defer[8] = {0, 0, kPage, 1, 601, 1u | gpulink::kSurfaceBlockDefer, 0, kPage};
    gpulink::Reply rp{};
    assert(h.surface_block(c, in_defer, nullptr, 0, rp, [] { return false; }) == kIOReturnSuccess);
    assert(h.surfaces_.count(601) == 1 && h.surfaces_.at(601).deferred);
    assert(h.last_pages_run_count_ == 0 &&
           h.last_pages_flags_ == (RGFX_SURFACE_PAGES_CACHED | RGFX_SURFACE_PAGES_DEFERRED));
    const uint64_t old_off = rp.out[0];

    // 2. Write lock on the existing clean block records 601 in cpu_written_surfaces_ and attaches
    //    the old block; the CPU writer has not written pixels yet, so memfd is still a sparse hole.
    assert(h.surface_lock(-1, 601, false) == kIOReturnSuccess);
    assert(!h.surfaces_.at(601).deferred && h.cpu_written_surfaces_.count(601) == 1);
    assert(h.surface_range_is_hole(0, kPage));

    // 3. Old block loses its GPU holder (idle) and is evicted before the CPU writes pixels.
    assert(h.surface_let_go(c, old_off) == kIOReturnSuccess);
    assert(h.surfaces_.at(601).idle);
    {
      std::vector<Host::SurfaceReturn> evict;
      {
        std::lock_guard<std::mutex> hold(h.surface_lock_);
        evict = h.collect_idle_evictions_locked(0, 0, std::chrono::steady_clock::now(), false);
      }
      assert(evict.size() == 1);
      h.enqueue_surface_releases(std::move(evict), /*allow_sync_fallback=*/true);
    }
    {
      std::unique_lock<std::mutex> g(h.mock_lock_);
      assert(h.mock_cv_.wait_for(g, std::chrono::seconds(2), [&] { return h.reclaimed_count_ == 1; }));
    }
    assert(h.surfaces_.count(601) == 0 && h.cpu_written_surfaces_.count(601) == 1);

    // 4. Delayed registration with stale kSurfaceBlockDefer arrives while memfd is still a hole:
    //    replacement block must attach pages immediately (not defer).
    gpulink::Reply rp2{};
    assert(h.surface_block(c, in_defer, nullptr, 0, rp2, [] { return false; }) == kIOReturnSuccess);
    assert(h.surfaces_.count(601) == 1 && !h.surfaces_.at(601).deferred);
    assert(h.last_pages_run_count_ == 1 && h.last_pages_flags_ == RGFX_SURFACE_PAGES_CACHED);

    // 5. Subsequent CPU pixel write lands in the attached memfd; retiring via surface_gone()
    //    releases the replacement block and clears cpu_written_surfaces_.
    const uint8_t px = 0x7f;
    assert(pwrite(ram_fd, &px, 1, 0) == 1);
    assert(!h.surface_range_is_hole(0, kPage));
    assert(h.surface_let_go(c, rp2.out[0]) == kIOReturnSuccess);
    assert(h.surface_gone(-1, 601) == kIOReturnSuccess);
    assert(h.surfaces_.count(601) == 0 && h.cpu_written_surfaces_.count(601) == 0);

    // 6. Control: a clean surface that was ONLY read-locked and idle-evicted is NOT marked
    //    CPU-written and can still defer on replacement registration.
    const uint64_t in_clean[8] = {0, 0, kPage, 1, 602, 1u | gpulink::kSurfaceBlockDefer, kPage, kPage};
    gpulink::Reply rpc1{};
    assert(h.surface_block(c, in_clean, nullptr, 0, rpc1, [] { return false; }) == kIOReturnSuccess);
    assert(h.surfaces_.at(602).deferred);
    assert(h.surface_lock(-1, 602, true) == kIOReturnSuccess);
    assert(h.surfaces_.at(602).deferred && !h.cpu_written_surfaces_.count(602));
    assert(h.surface_let_go(c, rpc1.out[0]) == kIOReturnSuccess);
    {
      std::vector<Host::SurfaceReturn> evict;
      {
        std::lock_guard<std::mutex> hold(h.surface_lock_);
        evict = h.collect_idle_evictions_locked(0, 0, std::chrono::steady_clock::now(), false);
      }
      assert(evict.size() == 1);
      h.enqueue_surface_releases(std::move(evict), /*allow_sync_fallback=*/true);
    }
    {
      std::unique_lock<std::mutex> g(h.mock_lock_);
      assert(h.mock_cv_.wait_for(g, std::chrono::seconds(2), [&] { return h.reclaimed_count_ == 3; }));
    }
    assert(h.surfaces_.count(602) == 0 && !h.cpu_written_surfaces_.count(602));
    gpulink::Reply rpc2{};
    assert(h.surface_block(c, in_clean, nullptr, 0, rpc2, [] { return false; }) == kIOReturnSuccess);
    assert(h.surfaces_.at(602).deferred && h.last_pages_run_count_ == 0 &&
           h.last_pages_flags_ == (RGFX_SURFACE_PAGES_CACHED | RGFX_SURFACE_PAGES_DEFERRED));
    assert(h.surface_let_go(c, rpc2.out[0]) == kIOReturnSuccess);
    assert(h.surface_gone(-1, 602) == kIOReturnSuccess);
    close(ram_fd);
    h.surface_worker_.detach();
  }

  // 9. Selector 8 overflow on live client: when surface_returns_ is full and gpu-surf-rel
  //    is blocked in post(RGFX_CMD_BLOCK_RELEASE), surface_let_go() must never fall back to
  //    synchronous surface_release() or wait on surface_changed_ (which deadlocks
  //    RgfxCompletionThread on g_ordered_lock against kRgfxSelDoorbell).
  {
    auto& h = *new Host();
    h.surface_worker_ = std::thread([&] { h.surface_release_loop(); });
    Client c;
    c.calls = 1;
    {
      std::lock_guard<std::mutex> g(h.mock_lock_);
      h.block_release_ = true;
    }
    // 1 in-flight on worker + kMaxSurfaceReturns queued.
    const uint32_t queued_total = static_cast<uint32_t>(Host::kMaxSurfaceReturns) + 1;
    std::vector<Host::SurfaceReturn> items;
    for (uint32_t i = 0; i < queued_total; ++i) {
      const uint32_t id = 700 + i;
      const uint64_t off = (i + 1) * kSurfaceTotal;
      auto& b = h.surfaces_[id];
      b.surface = id;
      b.offset = off;
      b.size = 4096;
      b.length = 4096;
      b.presented = true;
      b.unheld = true;
      b.releasing = true;
      h.surfaces_by_offset_[off] = &b;
      items.push_back({nullptr, c.context, id, off, 0});
    }
    h.enqueue_surface_releases({items[0]}, /*allow_sync_fallback=*/false);
    {
      std::unique_lock<std::mutex> g(h.mock_lock_);
      assert(h.mock_cv_.wait_for(g, std::chrono::seconds(2), [&] { return h.release_entered_; }));
    }
    std::vector<Host::SurfaceReturn> rest(items.begin() + 1, items.end());
    h.enqueue_surface_releases(std::move(rest), /*allow_sync_fallback=*/false);
    {
      std::lock_guard<std::mutex> g(h.lock_);
      assert(h.surface_returns_.size() == Host::kMaxSurfaceReturns);
    }

    // 33rd unheld surface dropped via selector 8 while client is live.
    const uint32_t overflow_id = 800;
    const uint64_t overflow_off = (queued_total + 1) * kSurfaceTotal;
    {
      auto& b = h.surfaces_[overflow_id];
      b.surface = overflow_id;
      b.offset = overflow_off;
      b.size = 4096;
      b.length = 4096;
      b.holds[c.id] = 1;
      b.presented = true;
      b.unheld = true;
      b.syncing = true;  // must not block selector 8 either
      Host::store32(h.region_ + overflow_off + kSurfaceClientsAt, 1);
      h.surfaces_by_offset_[overflow_off] = &b;
    }
    const auto t0 = std::chrono::steady_clock::now();
    assert(h.surface_let_go(c, overflow_off) == kIOReturnSuccess);
    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();
    assert(elapsed_ms < 50);
    assert(h.load32(overflow_off + kSurfaceClientsAt) == 0);
    assert(h.surfaces_.at(overflow_id).idle && !h.surfaces_.at(overflow_id).releasing);
    assert(c.calls == 1);  // not pinned by parked overflow

    // Also test live (!unheld) surface eviction overflow via selector 8.
    for (uint32_t i = 0; i < 3; ++i) {
      const uint32_t id = 810 + i;
      const uint64_t off = (queued_total + 2 + i) * kSurfaceTotal;
      auto& b = h.surfaces_[id];
      b.surface = id;
      b.offset = off;
      b.size = 4096;
      b.length = 4096;
      b.holds[c.id] = 1;
      b.presented = true;
      b.unheld = false;
      Host::store32(h.region_ + off + kSurfaceClientsAt, 1);
      h.surfaces_by_offset_[off] = &b;
      const auto tl = std::chrono::steady_clock::now();
      assert(h.surface_let_go(c, off) == kIOReturnSuccess);
      assert(std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - tl).count() < 50);
    }

    // Clear syncing and unblock worker: all queued + overflow unheld surfaces and the
    // excess live presented surface (3 > kMaxIdlePresentedBlocks == 2) drain cleanly.
    {
      std::lock_guard<std::mutex> g(h.surface_lock_);
      h.surfaces_.at(overflow_id).syncing = false;
    }
    h.surface_changed_.notify_all();
    {
      std::lock_guard<std::mutex> g(h.mock_lock_);
      h.block_release_ = false;
    }
    h.mock_cv_.notify_all();
    {
      std::unique_lock<std::mutex> g(h.mock_lock_);
      assert(h.mock_cv_.wait_for(g, std::chrono::seconds(2),
                                 [&] { return h.reclaimed_count_ >= static_cast<int>(queued_total + 2); }));
    }
    {
      std::lock_guard<std::mutex> g(h.surface_lock_);
      assert(h.surfaces_.count(overflow_id) == 0);
    }
    {
      std::unique_lock<std::mutex> g(h.lock_);
      c.closed = true;
      --c.calls;
      assert(c.wakes_changed.wait_for(g, std::chrono::seconds(2), [&] { return c.calls == 0; }));
    }
    h.surface_worker_.detach();
  }

  // 10. Non-presented idle byte cap keeps 56 MiB on <= 6.5 GiB devices, raises to
  //     128 MiB above that, and enforces LRU eviction by byte cap independently of
  //     the presented tier.
  {
    assert(Host::idle_other_bytes_for_ram(0) == Host::kMaxIdleOtherBytes);
    assert(Host::idle_other_bytes_for_ram(6ull << 30) == Host::kLowRamIdleOtherBytes);
    assert(Host::idle_other_bytes_for_ram(Host::kLowRamBytes) == Host::kLowRamIdleOtherBytes);
    assert(Host::idle_other_bytes_for_ram(Host::kLowRamBytes + 1) == Host::kMaxIdleOtherBytes);
    assert(Host::idle_other_bytes_for_ram(8ull << 30) == Host::kMaxIdleOtherBytes);

    auto& h = *new Host();
    h.idle_other_bytes_ = 8192;
    const auto t0 = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < 3; ++i) {
      const uint32_t id = 900 + i;
      auto& b = h.surfaces_[id];
      b.surface = id;
      b.offset = (i + 1) * kSurfaceTotal;
      b.size = 4096;
      b.length = 4096;
      b.presented = false;
      h.enter_idle_locked(b, t0 + std::chrono::milliseconds(i));
    }
    auto evict = h.collect_idle_evictions_locked(
        Host::kMaxIdlePresentedBlocks, Host::kMaxIdlePresentedBytes, t0 + std::chrono::milliseconds(5), true);
    assert(evict.size() == 1 && evict[0].surface == 900);
    assert(h.idle_surfaces_.load() == 2);
  }

  return 0;
}
'''


class SurfaceReleaseTest(unittest.TestCase):
    def test_async_and_unheld_release(self):
        with tempfile.TemporaryDirectory() as tmp:
            output = Path(tmp) / 'surface-release'
            subprocess.run(
                [os.environ.get('CXX', 'c++'), '-std=c++20', '-O1', '-UNDEBUG',
                 '-pthread', '-Wall', '-Wextra', '-Werror', '-I', str(ROOT),
                 '-x', 'c++', '-', '-o', str(output)],
                input=HARNESS, text=True, check=True, timeout=60)
            subprocess.run([str(output)], timeout=10, check=True)


if __name__ == '__main__':
    unittest.main()
