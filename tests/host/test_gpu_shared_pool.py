# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for the Android Shared pool lifecycle in kernel/gpu.cpp and gpu/host/gpu-host.cpp.

Exercises the real fork cleanup (before_fork / after_fork / reset_after_fork) and the
generation/owner-pinned connection guards (take_connection / take_ordered) extracted directly
from kernel/gpu.cpp, plus protocol checks on gpu-host.cpp and the GPU link contract.
"""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
GPU_CPP = ROOT / "kernel/gpu.cpp"
GPU_HOST = ROOT / "gpu/host/gpu-host.cpp"
GPU_LINK = ROOT / "kernel/gpu_link.h"
GPU_DOC = ROOT / "docs/contracts/gpu.md"


def extract_function(text: str, signature: str) -> str:
    start = text.index(signature)
    brace = text.index("{", start)
    end, depth = brace + 1, 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


class GpuSharedPoolLifecycleTest(unittest.TestCase):
    def test_fork_cleanup_and_generation_guard(self):
        compiler = shutil.which("c++")
        if not compiler:
            self.skipTest("requires a host C++ compiler")
        gpu = GPU_CPP.read_text(encoding="utf-8")
        before_fork = extract_function(gpu, "void before_fork()")
        after_fork = extract_function(gpu, "void after_fork(bool child)")
        reset_after_fork = extract_function(gpu, "void reset_after_fork()")
        close_pending_locked = extract_function(gpu, "void close_pending_pool_fd_locked(")
        close_pending = extract_function(gpu, "void close_pending_pool_fd(")
        send_only = extract_function(gpu, "bool send_only(")
        exchange = extract_function(gpu, "bool exchange(")
        take_connection = extract_function(gpu, "int take_connection(")
        take_ordered = extract_function(gpu, "int take_ordered(")
        pool_watch_host_step = extract_function(gpu, "uint32_t pool_watch_host_step()")
        pool_watch_drain_inflight = extract_function(gpu, "void pool_watch_drain_inflight()")
        pool_watch_unprotect = extract_function(gpu, "void pool_watch_unprotect_run_locked(")
        pool_watch_reset = extract_function(gpu, "void pool_watch_reset_locked(")

        source = r'''
#include <algorithm>
#include <atomic>
#include <bit>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <mutex>
#include <new>
#include <poll.h>
#include <string>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0
#endif
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

#include "kernel/gpu_link.h"

namespace idroid {
namespace gpulink {
inline constexpr uint32_t kShmRpcVersion = 1;
inline constexpr uint32_t kShmRpcWatchVersion = 2;
inline constexpr uint64_t kPoolWatchMaxBytes = 1024ull << 20;
inline constexpr uint32_t kPoolWatchPages = static_cast<uint32_t>(kPoolWatchMaxBytes >> 12);
inline constexpr uint32_t kPoolWatchWords = kPoolWatchPages / 64;
struct ShmRpc { uint32_t magic; uint32_t version; uint8_t pad[56]; };
struct ShmRpcWatch {
  ShmRpc base;
  std::atomic<uint64_t> pool_prot[kPoolWatchWords];
  std::atomic<uint64_t> pool_dirty[kPoolWatchWords];
};
inline void shm_rpc_close(ShmRpc*) {}
inline void shm_rpc_pause() { std::atomic_signal_fence(std::memory_order_seq_cst); }
}  // namespace gpulink
void logf(const char*, ...) {}
namespace fileport { constexpr int kPrivate = 64; }
namespace vm {
struct ReleaseRecord { uint64_t va; uint64_t size; };
std::vector<ReleaseRecord> g_releases;
void release(uint64_t va, uint64_t size) {
  g_releases.push_back({va, size});
  void* r = mmap(reinterpret_cast<void*>(va), size, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  assert(r != MAP_FAILED);
}
}  // namespace vm

namespace gpu {
struct Record { uint64_t region_size = 64 * 1024; };
Record g_record{};
std::string g_host = "@pool-test";
std::atomic<uint32_t> g_releases_begun{0}, g_releases_ended{0};
std::mutex g_lock, g_connect_lock, g_ordered_lock, g_plain_lock, g_ram_lock, g_calls_lock, g_color_lock;
bool g_color_unsupported = false, g_color_sent = false, g_color_in_flight = false, g_color_pending = false;
uint64_t g_color_gen = 0;
float g_color_last[9] = {}, g_color_next[9] = {};
int g_ram_fd = -1;
uint64_t g_ram_size = 0;
struct CallStats {};
CallStats g_calls{};
std::vector<int> g_idle, g_busy, g_connecting;
int g_ordered_fd = -1;
gpulink::ShmRpc* g_ordered_rpc = nullptr;
bool g_ordered_busy = false;
bool g_one_way = false;
bool g_shm_rpc_supported = false;
bool g_shm_rpc_watch_supported = false;
std::atomic<bool> g_ordered_dirty{false};
uint64_t g_context = 0;
std::vector<uint64_t> g_queues;
int g_region_fd = -1;
uint64_t g_client = 0, g_key = 0;
uint32_t g_generation = 0;
std::map<uint64_t, uint64_t> g_blocks;
struct PoolBlock { uint64_t va; uint64_t size; };
std::map<uint64_t, PoolBlock> g_pool_blocks;
std::vector<int> g_pending_pool_fds;
uint64_t g_window = 0;
int g_opens = 0;
std::atomic<uint32_t> g_refusals_val{0};
std::atomic<uint32_t>* g_refusals = &g_refusals_val;

constexpr size_t kMaxWatchBlocks = 256;
enum PoolPageState : uint8_t {
  kPoolPageNone = 0, kPoolPageProtecting = 1, kPoolPagePublishing = 2,
  kPoolPageProtected = 3, kPoolPageRestoring = 4, kPoolPageRestored = 5,
  kPoolPageGuestBlocked = 6, kPoolPageCancel = 7,
};
struct WatchBlock { std::atomic<uint32_t> active{0}; uint64_t va = 0, end = 0, pool_offset = 0; };
struct PoolHeapInfo { uint64_t pool_offset = 0, size = 0; };
struct PoolBufferInfo { uint64_t pool_offset = 0, offset = 0, length = 0; };
struct PoolTextureWatch { uint64_t block_va = 0, block_pool_offset = 0; uint32_t first_page = 0, end_page = 0; };
WatchBlock g_watch_blocks[kMaxWatchBlocks];
std::atomic<gpulink::ShmRpcWatch*> g_watch_rpc{nullptr};
std::atomic<uint32_t> g_pool_watch_active{0};
std::atomic<uint32_t> g_watch_fault_inflight{0};
std::atomic<bool> g_pool_watch_need_reprotect{false};
std::atomic<uint8_t> g_watch_page_faults[gpulink::kPoolWatchPages];
std::atomic<uint8_t> g_watch_page_state[gpulink::kPoolWatchPages];
std::atomic<uint32_t> g_watch_host_step{0};
uint16_t g_pool_page_refs[gpulink::kPoolWatchPages];
std::map<uint64_t, PoolHeapInfo> g_pool_heaps;
std::map<uint64_t, PoolBufferInfo> g_pool_buffers;
std::map<uint64_t, PoolTextureWatch> g_pool_textures;
std::vector<uint64_t> g_pool_pending_protect;

int g_dial_calls = 0;
int dial() { ++g_dial_calls; return -1; }
bool thread_ending() { return false; }
void close_plain() {}
bool owns_low_ram_fd() { return false; }
void give_back() {}
inline size_t shm_rpc_map_bytes(const gpulink::ShmRpc* rpc) {
  return (rpc && rpc->version == gpulink::kShmRpcWatchVersion) ? sizeof(gpulink::ShmRpcWatch)
                                                               : sizeof(gpulink::ShmRpc);
}
enum class ShmUpgrade { kOk, kFallback, kBroken };
ShmUpgrade attach_shm_rpc(int, bool, bool, gpulink::ShmRpc**, gpulink::ShmRpcWatch**) {
  return ShmUpgrade::kFallback;
}
void pool_watch_set_rpc_locked(gpulink::ShmRpcWatch*) {}
''' + "\n" + pool_watch_host_step + "\n" + pool_watch_drain_inflight + "\n" + pool_watch_unprotect + "\n" + pool_watch_reset + "\n" + close_pending_locked + "\n" + close_pending + "\n" + send_only + "\n" + exchange + "\n" + take_connection + "\n" + take_ordered + "\n" + before_fork + "\n" + after_fork + "\n" + reset_after_fork + r'''
}  // namespace gpu
}  // namespace idroid

int main() {
  using namespace idroid::gpu;
  // 1. Generation/owner guard: a close + reopen between unmap and send must not reuse
  // the reopened client's socket or dial a new one.
  int pipe_a[2], pipe_b[2];
  assert(pipe(pipe_a) == 0 && pipe(pipe_b) == 0);
  g_opens = 1;
  g_generation = 7;
  g_client = 101;
  g_ordered_fd = pipe_a[0];
  g_idle.push_back(pipe_b[0]);

  uint32_t out_gen = 0;
  uint64_t out_owner = 0;
  idroid::gpulink::ShmRpc* out_rpc = nullptr;
  uint32_t stale_gen = 6;
  uint64_t stale_owner = 99;
  assert(take_ordered(&out_gen, &out_owner, &out_rpc, true, &stale_gen, &stale_owner) == -3);
  assert(take_connection(&out_gen, &out_owner, false, &stale_gen, &stale_owner) == -3);
  // Same generation but reopened client id must also be rejected.
  uint32_t cur_gen = 7;
  uint64_t wrong_owner = 100;
  assert(take_ordered(&out_gen, &out_owner, &out_rpc, true, &cur_gen, &wrong_owner) == -3);
  assert(take_connection(&out_gen, &out_owner, false, &cur_gen, &wrong_owner) == -3);
  assert(g_dial_calls == 0);

  // Matching generation and owner succeeds without dialing.
  uint64_t cur_owner = 101;
  int got_ord = take_ordered(&out_gen, &out_owner, &out_rpc, true, &cur_gen, &cur_owner);
  assert(got_ord == pipe_a[0] && out_gen == 7 && out_owner == 101);
  g_ordered_busy = false;
  int got_conn = take_connection(&out_gen, &out_owner, false, &cur_gen, &cur_owner);
  assert(got_conn == pipe_b[0] && out_gen == 7 && out_owner == 101);
  g_busy.clear();
  g_idle.push_back(pipe_b[0]);

  // 2. Fork lifecycle: child drops inherited writable pool mappings and clears g_pool_blocks
  // without touching parent's mapping or sending PoolGive.
  const size_t kLen = 64 * 1024;
  char tmpl[] = "/tmp/idroid-pool-fork-XXXXXX";
  int backing = mkstemp(tmpl);
  assert(backing >= 0);
  unlink(tmpl);
  assert(ftruncate(backing, kLen) == 0);
  void* va = mmap(nullptr, kLen, PROT_READ | PROT_WRITE, MAP_SHARED, backing, 0);
  assert(va != MAP_FAILED);
  volatile uint32_t* words = static_cast<volatile uint32_t*>(va);
  words[0] = 0x11223344u;
  g_pool_blocks[0x20000] = {reinterpret_cast<uint64_t>(va), kLen};

  // Simulate an active parent fault-handler thread (nonzero inherited g_watch_fault_inflight)
  // plus a texture stuck in kPoolPageRestoring at the moment of fork: child must not hang!
  g_watch_fault_inflight.store(2, std::memory_order_relaxed);
  g_pool_textures[42] = {reinterpret_cast<uint64_t>(va), 0x20000, 32, 36};
  g_watch_page_state[32].store(kPoolPageRestoring, std::memory_order_relaxed);

  before_fork();
  pid_t pid = fork();
  assert(pid >= 0);
  after_fork(pid == 0);
  if (pid == 0) {
    idroid::vm::g_releases.clear();
    reset_after_fork();
    assert(g_watch_fault_inflight.load() == 0);
    assert(g_pool_textures.empty());
    assert(g_watch_page_state[32].load() == kPoolPageNone);
    assert(g_pool_blocks.empty());
    assert(idroid::vm::g_releases.size() == 1);
    assert(idroid::vm::g_releases[0].va == reinterpret_cast<uint64_t>(va));
    assert(idroid::vm::g_releases[0].size == kLen);
    assert(g_dial_calls == 0);
    // Verify the inherited mapping is now PROT_NONE (a probe write via pipe/mincore or mprotect check).
    // Calling msync or checking write via child-of-child SIGSEGV proves it is unmapped/PROT_NONE.
    pid_t probe = fork();
    assert(probe >= 0);
    if (probe == 0) {
      words[0] = 0xdeadbeefu;
      _exit(0);
    }
    int pst = 0;
    assert(waitpid(probe, &pst, 0) == probe);
    assert(WIFSIGNALED(pst));  // must fault, not mutate parent's shared backing!
    _exit(0);
  }
  int status = 0;
  assert(waitpid(pid, &status, 0) == pid);
  assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  // Parent still holds its intact mapping and pool block entry.
  g_watch_fault_inflight.store(0, std::memory_order_relaxed);
  g_pool_textures.clear();
  g_watch_page_state[32].store(kPoolPageNone, std::memory_order_relaxed);
  assert(words[0] == 0x11223344u);
  assert(g_pool_blocks.size() == 1);
  // 3. Fork between PoolTake descriptor receipt (exchange with track_pool_fd=true) and
  // mapping publication: child must close the inherited in-flight dma-buf fd.
  int sp[2];
  assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, sp) == 0);
  int send_pipe[2];
  assert(pipe(send_pipe) == 0);
  // Pre-queue reply with SCM_RIGHTS on sp[1] so exchange() receives it on sp[0].
  {
    idroid::gpulink::Reply srp{};
    srp.result = 0;
    srp.map_size = kLen;
    srp.scalars_out = 3;
    srp.out[1] = 0x40000;
    srp.out[2] = kLen;
    iovec iov{&srp, sizeof srp};
    alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int))] = {};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof cbuf;
    cmsghdr* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &send_pipe[0], sizeof(int));
    assert(sendmsg(sp[1], &msg, 0) == static_cast<ssize_t>(sizeof srp));
  }
  idroid::gpulink::Request trq{};
  trq.magic = idroid::gpulink::kMagic;
  trq.op = idroid::gpulink::kMethod;
  idroid::gpulink::Reply trp{};
  std::vector<uint8_t> tbytes;
  int recv_fd = -1;
  assert(exchange(sp[0], trq, nullptr, trp, tbytes, &recv_fd, nullptr, true));
  assert(recv_fd >= 0);
  assert(g_pending_pool_fds.size() == 1 && g_pending_pool_fds[0] == recv_fd);

  before_fork();
  pid_t pid2 = fork();
  assert(pid2 >= 0);
  after_fork(pid2 == 0);
  if (pid2 == 0) {
    reset_after_fork();
    assert(g_pending_pool_fds.empty());
    // Inherited in-flight PoolTake descriptor must be closed in the child.
    assert(fcntl(recv_fd, F_GETFD) == -1 && errno == EBADF);
    _exit(0);
  }
  int status2 = 0;
  assert(waitpid(pid2, &status2, 0) == pid2);
  assert(WIFEXITED(status2) && WEXITSTATUS(status2) == 0);
  // Parent still holds recv_fd until mapping/close removes it.
  assert(fcntl(recv_fd, F_GETFD) != -1);
  close_pending_pool_fd(recv_fd);
  assert(recv_fd == -1 && g_pending_pool_fds.empty());
  close(send_pipe[0]); close(send_pipe[1]);
  close(sp[0]); close(sp[1]);

  munmap(va, kLen);
  close(backing);
  close(pipe_a[0]); close(pipe_a[1]);
  close(pipe_b[0]); close(pipe_b[1]);
  printf("gpu shared pool lifecycle ok\n");
  return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "pool_lifecycle.cpp"
            exe = Path(tmp) / "pool_lifecycle"
            src.write_text(source, encoding="utf-8")
            subprocess.run(
                [compiler, "-std=c++20", "-O2", f"-I{ROOT}", str(src), "-o", str(exe)],
                check=True,
            )
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("gpu shared pool lifecycle ok", res.stdout)

    def test_gpu_host_rejects_failed_dmabuf_dup(self):
        text = GPU_HOST.read_text(encoding="utf-8")
        on_add = extract_function(text, "static void on_pool_add_fd(")
        self.assertIn("if (duped < 0)", on_add)
        self.assertIn("h->pool_events_.push_back({false, gpa});", on_add)
        self.assertNotIn("pool_pieces_[gpa] = {-1", on_add)

    def test_gpu_link_and_contract_document_pool(self):
        link = GPU_LINK.read_text(encoding="utf-8")
        doc = GPU_DOC.read_text(encoding="utf-8")
        self.assertIn("kRgfxAccelMethodPoolTake", link)
        self.assertIn("kRgfxAccelMethodPoolGive", link)
        self.assertIn("PoolTake", doc)
        self.assertIn("PoolGive", doc)

    def test_pool_watch_protect_fault_destroy_and_hysteresis(self):
        compiler = shutil.which("c++")
        if not compiler:
            self.skipTest("requires a host C++ compiler")
        gpu = GPU_CPP.read_text(encoding="utf-8")
        funcs = "\n".join(
            extract_function(gpu, sig)
            for sig in [
                "uint32_t pool_watch_host_step()",
                "void pool_watch_drain_inflight()",
                "void pool_watch_update_active_locked()",
                "void pool_watch_unprotect_run_locked(",
                "void pool_watch_protect_tex_locked(",
                "void pool_watch_flush_pending_locked()",
                "bool pool_watch_add_block_locked(",
                "void pool_watch_remove_block_locked(",
                "void pool_watch_set_rpc_locked(",
                "void pool_watch_reset_locked(",
                "void pool_watch_destroy_object_locked(",
                "void pool_watch_note_texture_locked(",
                "void pool_watch_note_message_locked(",
                "bool handle_pool_write_fault(",
                "bool prepare_write(",
                "uint64_t first_protected(",
                "bool is_watched_writable(",
                "void pool_watch_invalidate_guest_range(",
                "void on_protect(",
                "void on_unmap(",
            ]
        )
        # Synchronize the two test writers after their loads, before either can restore RW.
        # A barrier outside prepare_write lets the second writer see only Restored.
        observed = (
            "          changed = true;\n"
            "          break;\n"
            "        }\n"
            "        if (st == kPoolPagePublishing || st == kPoolPageRestoring || st == kPoolPageCancel) {"
        )
        self.assertEqual(funcs.count(observed), 1)
        funcs = funcs.replace(observed, (
            "          changed = true;\n"
            "          break;\n"
            "        }\n"
            "        if (auto* writers = std::exchange(g_observed, nullptr))\n"
            "          writers->arrive_and_wait();\n"
            "        if (st == kPoolPagePublishing || st == kPoolPageRestoring || st == kPoolPageCancel) {"
        ))
        source = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <latch>
#include <map>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

static thread_local std::latch* g_observed = nullptr;
static thread_local std::atomic<uint32_t>* g_tls_pause_counter = nullptr;
static void (*g_before_mprotect_ro_hook)(void*, size_t) = nullptr;
static void (*g_after_mprotect_ro_hook)(void*, size_t) = nullptr;
static void (*g_before_mprotect_rw_hook)(void*, size_t) = nullptr;
static int test_mprotect(void* addr, size_t len, int prot) {
  if (prot == PROT_READ && g_before_mprotect_ro_hook) {
    auto hook = g_before_mprotect_ro_hook;
    g_before_mprotect_ro_hook = nullptr;
    hook(addr, len);
  }
  if (prot == (PROT_READ | PROT_WRITE) && g_before_mprotect_rw_hook) {
    auto hook = g_before_mprotect_rw_hook;
    g_before_mprotect_rw_hook = nullptr;
    hook(addr, len);
  }
  int r = ::mprotect(addr, len, prot);
  if (r == 0 && prot == PROT_READ && g_after_mprotect_ro_hook) {
    auto hook = g_after_mprotect_ro_hook;
    g_after_mprotect_ro_hook = nullptr;
    hook(addr, len);
  }
  return r;
}
#define mprotect test_mprotect

namespace idroid {
namespace gpulink {
inline constexpr uint64_t kPoolWatchMaxBytes = 1024ull << 20;
inline constexpr uint32_t kPoolWatchPages = static_cast<uint32_t>(kPoolWatchMaxBytes >> 12);
inline constexpr uint32_t kPoolWatchWords = kPoolWatchPages / 64;
struct ShmRpc { uint32_t magic; uint32_t version; uint8_t pad[56]; };
struct ShmRpcWatch {
  ShmRpc base;
  std::atomic<uint64_t> pool_prot[kPoolWatchWords];
  std::atomic<uint64_t> pool_dirty[kPoolWatchWords];
};
inline void shm_rpc_pause() {
  if (g_tls_pause_counter) g_tls_pause_counter->fetch_add(1, std::memory_order_release);
  std::atomic_signal_fence(std::memory_order_seq_cst);
}
}  // namespace gpulink

namespace gpu {
constexpr uint32_t kRgfxCmdObjectDestroy = 513;
constexpr uint32_t kRgfxCmdBufferAtOffset = 518;
constexpr uint32_t kRgfxCmdTextureFromBuffer = 520;
constexpr uint32_t kRgfxCmdLinearTextureFromBuffer = 539;
constexpr uint32_t kRgfxCmdHeapOverPool = 572;
constexpr uint32_t kRgfxMsgHeaderSize = 16;
constexpr uint32_t kRgfxObjectDestroySize = 24;
constexpr uint32_t kRgfxBufferAtOffsetSize = 56;
constexpr uint32_t kRgfxHeapOverPoolSize = 56;
constexpr uint32_t kRgfxTextureFromBufferMinSize = 104;
constexpr uint32_t kRgfxLinearTextureFromBufferMinSize = 112;

struct PoolBlock { uint64_t va; uint64_t size; bool watched = false; };
std::map<uint64_t, PoolBlock> g_pool_blocks;

constexpr size_t kMaxWatchBlocks = 256;
constexpr uint8_t kPoolWatchMaxFaults = 4;
enum PoolPageState : uint8_t {
  kPoolPageNone = 0, kPoolPageProtecting = 1, kPoolPagePublishing = 2,
  kPoolPageProtected = 3, kPoolPageRestoring = 4, kPoolPageRestored = 5,
  kPoolPageGuestBlocked = 6, kPoolPageCancel = 7,
};
struct WatchBlock {
  std::atomic<uint32_t> active{0};
  uint64_t va = 0;
  uint64_t end = 0;
  uint64_t pool_offset = 0;
};
struct PoolHeapInfo { uint64_t pool_offset = 0; uint64_t size = 0; };
struct PoolBufferInfo { uint64_t pool_offset = 0; uint64_t offset = 0; uint64_t length = 0; };
struct PoolTextureWatch { uint64_t block_va = 0; uint64_t block_pool_offset = 0; uint32_t first_page = 0; uint32_t end_page = 0; };

WatchBlock g_watch_blocks[kMaxWatchBlocks];
std::atomic<gpulink::ShmRpcWatch*> g_watch_rpc{nullptr};
std::atomic<uint32_t> g_pool_watch_active{0};
std::atomic<uint32_t> g_watch_fault_inflight{0};
std::atomic<bool> g_pool_watch_need_reprotect{false};
std::atomic<uint8_t> g_watch_page_faults[gpulink::kPoolWatchPages];
std::atomic<uint8_t> g_watch_page_state[gpulink::kPoolWatchPages];
std::atomic<uint32_t> g_watch_host_step{0};
uint16_t g_pool_page_refs[gpulink::kPoolWatchPages];
std::map<uint64_t, PoolHeapInfo> g_pool_heaps;
std::map<uint64_t, PoolBufferInfo> g_pool_buffers;
std::map<uint64_t, PoolTextureWatch> g_pool_textures;
std::vector<uint64_t> g_pool_pending_protect;
''' + "\n" + funcs + r'''
}  // namespace gpu
}  // namespace idroid
#undef mprotect

static void segv_handler(int sig, siginfo_t* si, void*) {
#ifdef __APPLE__
  int pass_sig = (sig == SIGBUS) ? SIGSEGV : sig;
  int pass_code = (sig == SIGBUS) ? SEGV_ACCERR : si->si_code;
#else
  int pass_sig = sig;
  int pass_code = si->si_code;
#endif
  if (idroid::gpu::handle_pool_write_fault(pass_sig, pass_code, 0,
                                           reinterpret_cast<uint64_t>(si->si_addr)))
    return;
  _exit(99);
}

int main() {
  using namespace idroid::gpu;
  // On macOS arm64 host pages are 16 KiB (4 x 4 KiB pages); align all test ranges to host page size.
  const size_t hp = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  const size_t blk_size = std::max<size_t>(64 * 1024, hp * 4);
  void* mem = mmap(nullptr, blk_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(mem != MAP_FAILED);
  auto* rpc = static_cast<idroid::gpulink::ShmRpcWatch*>(
      mmap(nullptr, sizeof(idroid::gpulink::ShmRpcWatch), PROT_READ | PROT_WRITE,
           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  assert(rpc != MAP_FAILED);

  struct sigaction sa{};
  sa.sa_sigaction = segv_handler;
  sa.sa_flags = SA_SIGINFO;
  assert(sigaction(SIGSEGV, &sa, nullptr) == 0);
  assert(sigaction(SIGBUS, &sa, nullptr) == 0);

  const uint64_t va = reinterpret_cast<uint64_t>(mem);
  const uint64_t poff = 0x10000;  // 64 KiB -> page 16
  const bool watched0 = pool_watch_add_block_locked(poff, va, blk_size);
  assert(watched0);
  g_pool_blocks[poff] = {va, blk_size, watched0};

  // Create heap at poff and two buffers sharing host page 1 (offset hp..2*hp).
  uint8_t heap_msg[kRgfxHeapOverPoolSize] = {};
  uint32_t t = kRgfxCmdHeapOverPool; memcpy(heap_msg, &t, 4);
  uint64_t heap_id = 1, po = poff, sz = blk_size;
  memcpy(heap_msg + 16, &heap_id, 8);
  memcpy(heap_msg + 32, &po, 8);
  memcpy(heap_msg + 40, &sz, 8);
  pool_watch_note_message_locked(heap_msg, sizeof heap_msg);

  auto make_buf = [&](uint64_t bid, uint64_t off, uint64_t len) {
    uint8_t m[kRgfxBufferAtOffsetSize] = {};
    uint32_t ty = kRgfxCmdBufferAtOffset; memcpy(m, &ty, 4);
    memcpy(m + 16, &bid, 8); memcpy(m + 24, &heap_id, 8);
    memcpy(m + 32, &off, 8); memcpy(m + 40, &len, 8);
    pool_watch_note_message_locked(m, sizeof m);
  };
  auto make_tex = [&](uint64_t tid, uint64_t bid, uint64_t len) {
    uint8_t m[kRgfxLinearTextureFromBufferMinSize] = {};
    uint32_t ty = kRgfxCmdLinearTextureFromBuffer; memcpy(m, &ty, 4);
    uint64_t bpr = 256; uint32_t h = static_cast<uint32_t>(len / 256), mips = 1, arr = 1;
    memcpy(m + 16, &tid, 8); memcpy(m + 32, &bid, 8);
    memcpy(m + 48, &bpr, 8); memcpy(m + 76, &h, 4);
    memcpy(m + 84, &mips, 4); memcpy(m + 88, &arr, 4);
    pool_watch_note_message_locked(m, sizeof m);
  };
  auto destroy_obj = [&](uint64_t oid) {
    uint8_t m[kRgfxObjectDestroySize] = {};
    uint32_t ty = kRgfxCmdObjectDestroy; memcpy(m, &ty, 4);
    memcpy(m + 16, &oid, 8);
    pool_watch_note_message_locked(m, sizeof m);
  };

  // Socket fallback (no watch RPC yet): creating textures must NOT accumulate pending IDs,
  // and attaching the watch RPC later must rebuild pending work from live textures.
  make_buf(2, 0, hp * 2);
  make_buf(3, hp, hp);
  make_tex(10, 2, hp * 2);
  make_tex(11, 3, hp);
  assert(g_pool_pending_protect.empty());
  pool_watch_set_rpc_locked(rpc);
  assert(g_pool_pending_protect.size() == 2);
  pool_watch_flush_pending_locked();

  const uint32_t p_shared = static_cast<uint32_t>((poff + hp) >> 12);
  const uint32_t p_only10 = static_cast<uint32_t>(poff >> 12);
  assert(g_pool_page_refs[p_only10] == 1);
  assert(g_pool_page_refs[p_shared] == 2);
  assert((rpc->pool_prot[p_shared >> 6].load() >> (p_shared & 63)) & 1);
  assert((rpc->pool_dirty[p_shared >> 6].load() >> (p_shared & 63)) & 1);

  // Destroy tex 10: p_only10 must drop to 0 and unprotect, while p_shared must stay refs==1 & prot==1!
  destroy_obj(10);
  assert(g_pool_page_refs[p_only10] == 0);
  assert(((rpc->pool_prot[p_only10 >> 6].load() >> (p_only10 & 63)) & 1) == 0);
  assert(g_pool_page_refs[p_shared] == 1);
  assert(((rpc->pool_prot[p_shared >> 6].load() >> (p_shared & 63)) & 1) == 1);

  // Real CPU store into protected p_shared triggers SIGSEGV -> handle_pool_write_fault restores RW!
  rpc->pool_dirty[p_shared >> 6].store(0);
  volatile uint32_t* shared_ptr = reinterpret_cast<volatile uint32_t*>(va + hp);
  *shared_ptr = 0xCAFEBABEu;
  assert(*shared_ptr == 0xCAFEBABEu);
  assert(((rpc->pool_prot[p_shared >> 6].load() >> (p_shared & 63)) & 1) == 0);
  assert(((rpc->pool_dirty[p_shared >> 6].load() >> (p_shared & 63)) & 1) == 1);

  // Flush re-protects (fault count is 1 < 4), then prepare_write + stores hit hot-page hysteresis at 4.
  for (int i = 1; i < kPoolWatchMaxFaults; ++i) {
    pool_watch_flush_pending_locked();
    assert(((rpc->pool_prot[p_shared >> 6].load() >> (p_shared & 63)) & 1) == 1);
    if (i == 1) {
      // Asking for the first protected byte changes nothing and counts no fault.
      const uint8_t faults = g_watch_page_faults[p_shared].load();
      assert(first_protected(va + hp + 8, va + hp + 16) == va + hp + 8);
      assert(first_protected(va + hp - 8, va + hp + 16) <= va + hp);
      assert(g_watch_page_state[p_shared].load() == kPoolPageProtected);
      assert(g_watch_page_faults[p_shared].load() == faults);
      assert(prepare_write(va + hp, 64));
      assert(first_protected(va + hp, va + hp + 64) == va + hp + 64);
    } else {
      *shared_ptr = 0x1000u + static_cast<uint32_t>(i);
    }
  }
  assert(g_watch_page_faults[p_shared].load() == kPoolWatchMaxFaults);
  pool_watch_flush_pending_locked();
  // After kPoolWatchMaxFaults, page stays permanently writable (prot == 0).
  assert(((rpc->pool_prot[p_shared >> 6].load() >> (p_shared & 63)) & 1) == 0);

  // Destroying tex 11 resets refcount and fault counter to 0.
  destroy_obj(11);
  assert(g_pool_page_refs[p_shared] == 0);
  assert(g_watch_page_faults[p_shared].load() == 0);

  // Concurrent race #1: force a real write fault on a second thread RIGHT AFTER
  // mprotect(PROT_READ) and BEFORE pool_watch_protect_tex_locked publishes pool_prot.
  // The writable page must NOT end up marked protected (pool_prot must stay 0, dirty == 1)!
  make_buf(4, 0, hp);
  make_tex(12, 4, hp);
  rpc->pool_prot[p_only10 >> 6].store(0);
  rpc->pool_dirty[p_only10 >> 6].store(0);
  {
    static void* post_fault_addr = nullptr;
    static std::atomic<bool> post_fault_done{false};
    static std::thread post_fault_thread;
    post_fault_done.store(false);
    g_after_mprotect_ro_hook = [](void* addr, size_t) {
      post_fault_addr = addr;
      post_fault_thread = std::thread([] {
        *reinterpret_cast<volatile uint32_t*>(post_fault_addr) = 0x55AA55AAu;
        post_fault_done.store(true, std::memory_order_release);
      });
      while (idroid::gpu::g_watch_page_state[16].load(std::memory_order_acquire) !=
             idroid::gpu::kPoolPageCancel) {}
      assert(!post_fault_done.load(std::memory_order_acquire));
    };
    pool_watch_flush_pending_locked();
    post_fault_thread.join();
    assert(post_fault_done.load(std::memory_order_acquire));
  }
  assert(*reinterpret_cast<volatile uint32_t*>(va) == 0x55AA55AAu);
  assert(((rpc->pool_prot[p_only10 >> 6].load() >> (p_only10 & 63)) & 1) == 0);
  assert(((rpc->pool_dirty[p_only10 >> 6].load() >> (p_only10 & 63)) & 1) == 1);
  assert(g_watch_page_state[p_only10].load() == kPoolPageRestored);
  // Subsequent store succeeds without faulting (fault count stays 1).
  const uint8_t fc_before = g_watch_page_faults[p_only10].load();
  *reinterpret_cast<volatile uint32_t*>(va) = 0x66BB66BBu;
  assert(g_watch_page_faults[p_only10].load() == fc_before);

  // Concurrent race #2: a delayed hardware fault from a previous cycle enters
  // handle_pool_write_fault AFTER the next cycle claims kPoolPageProtecting and BEFORE
  // mprotect(PROT_READ) executes. It must cancel and wait for the protector to restore RW so a
  // real store completes without stranding the page read-only!
  {
    rpc->pool_prot[p_only10 >> 6].store(0);
    rpc->pool_dirty[p_only10 >> 6].store(0);
    static uint64_t delay_va = 0;
    static std::atomic<bool> delay_done{false};
    static std::thread delay_thread;
    delay_va = va;
    delay_done.store(false);
    g_before_mprotect_ro_hook = [](void*, size_t) {
      delay_thread = std::thread([] {
        assert(idroid::gpu::handle_pool_write_fault(SIGSEGV, SEGV_ACCERR, 0, delay_va));
        delay_done.store(true, std::memory_order_release);
      });
      while (idroid::gpu::g_watch_page_state[16].load(std::memory_order_acquire) !=
             idroid::gpu::kPoolPageCancel) {}
      assert(!delay_done.load(std::memory_order_acquire));
    };
    g_pool_watch_need_reprotect.store(true);
    pool_watch_flush_pending_locked();
    delay_thread.join();
    assert(delay_done.load(std::memory_order_acquire));
    assert(((rpc->pool_prot[p_only10 >> 6].load() >> (p_only10 & 63)) & 1) == 0);
    assert(((rpc->pool_dirty[p_only10 >> 6].load() >> (p_only10 & 63)) & 1) == 1);
    assert(g_watch_page_state[p_only10].load() == kPoolPageRestored);
    // Real store must complete immediately without faulting (PTE is RW, not stranded RO)!
    const uint8_t fc_pre = g_watch_page_faults[p_only10].load();
    *reinterpret_cast<volatile uint32_t*>(va) = 0x67BC67BCu;
    assert(*reinterpret_cast<volatile uint32_t*>(va) == 0x67BC67BCu);
    assert(g_watch_page_faults[p_only10].load() == fc_pre);
  }

  // Concurrent race #3: TWO writers call prepare_write on the same page BETWEEN claiming
  // kPoolPageProtecting and calling mprotect(PROT_READ). One claims Cancel and the second waits
  // on Cancel; synchronize deterministically on w2's pause counter so w2 is guaranteed to have
  // observed kPoolPageCancel before the protector runs, and verify BOTH return true!
  {
    rpc->pool_prot[p_only10 >> 6].store(0);
    rpc->pool_dirty[p_only10 >> 6].store(0);
    static uint64_t race_va = 0;
    static size_t race_len = 0;
    static std::atomic<bool> w1_done{false};
    static std::atomic<uint32_t> w2_pauses{0};
    static std::atomic<bool> w2_done{false};
    static std::thread race_w1;
    static std::thread race_w2;
    race_va = va;
    race_len = hp;
    w1_done.store(false);
    w2_pauses.store(0);
    w2_done.store(false);
    g_before_mprotect_ro_hook = [](void*, size_t) {
      race_w1 = std::thread([] {
        assert(idroid::gpu::prepare_write(race_va, race_len));
        w1_done.store(true, std::memory_order_release);
      });
      while (idroid::gpu::g_watch_page_state[16].load(std::memory_order_acquire) !=
             idroid::gpu::kPoolPageCancel) {}
      // Start second prepare_write while page is already in kPoolPageCancel and wait until w2
      // deterministically executes shm_rpc_pause() inside the Cancel wait loop.
      race_w2 = std::thread([] {
        g_tls_pause_counter = &w2_pauses;
        assert(idroid::gpu::prepare_write(race_va + 64, 64));
        g_tls_pause_counter = nullptr;
        w2_done.store(true, std::memory_order_release);
      });
      while (w2_pauses.load(std::memory_order_acquire) == 0) {}
      assert(!w1_done.load(std::memory_order_acquire));
      assert(!w2_done.load(std::memory_order_acquire));
    };
    g_pool_watch_need_reprotect.store(true);
    pool_watch_flush_pending_locked();
    race_w1.join();
    race_w2.join();
    assert(w1_done.load(std::memory_order_acquire));
    assert(w2_done.load(std::memory_order_acquire));
    assert(((rpc->pool_prot[p_only10 >> 6].load() >> (p_only10 & 63)) & 1) == 0);
    assert(((rpc->pool_dirty[p_only10 >> 6].load() >> (p_only10 & 63)) & 1) == 1);
    assert(g_watch_page_state[p_only10].load() == kPoolPageRestored);
    // Already Restored: still true, as the caller's host call may have failed before that.
    assert(prepare_write(va, 64));
    // Real store must succeed immediately without faulting!
    const uint8_t fc_pre = g_watch_page_faults[p_only10].load();
    *reinterpret_cast<volatile uint32_t*>(va) = 0x77CC77CCu;
    assert(*reinterpret_cast<volatile uint32_t*>(va) == 0x77CC77CCu);
    assert(g_watch_page_faults[p_only10].load() == fc_pre);
  }

  // Concurrent race #4: two writers race on a Protected page (covering both Restoring wait and
  // lost CAS -> Restored interleavings); both prepare_write calls must return true.
  {
    for (int iter = 0; iter < 16; ++iter) {
      g_watch_page_faults[p_only10].store(0);
      g_pool_watch_need_reprotect.store(true);
      pool_watch_flush_pending_locked();
      assert(g_watch_page_state[p_only10].load() == kPoolPageProtected);
      std::latch observed(2);
      auto run_writer = [&](uint64_t off) {
        g_observed = &observed;
        assert(prepare_write(va + off, 64));
      };
      std::thread ta(run_writer, 0);
      std::thread tb(run_writer, 128);
      ta.join();
      tb.join();
      assert(g_watch_page_state[p_only10].load() == kPoolPageRestored);
    }
    // One writer restores the page after the other's host call failed on it and before that
    // one's prepare_write: the failed call must still be tried again, and then succeed.
    {
      g_watch_page_faults[p_only10].store(0);
      g_pool_watch_need_reprotect.store(true);
      pool_watch_flush_pending_locked();
      assert(g_watch_page_state[p_only10].load() == kPoolPageProtected);
      const int zero = open("/dev/zero", O_RDONLY);
      assert(zero >= 0);
      void* at = reinterpret_cast<void*>(va);
      assert(read(zero, at, 64) == -1 && errno == EFAULT);
      std::thread([&] { *reinterpret_cast<volatile uint32_t*>(va + 128) = 1; }).join();
      assert(g_watch_page_state[p_only10].load() == kPoolPageRestored);
      assert(prepare_write(va, 64));
      assert(read(zero, at, 64) == 64);
      close(zero);
    }
    // Also deterministically verify waiting on Restoring via g_before_mprotect_rw_hook.
    g_watch_page_faults[p_only10].store(0);
    g_pool_watch_need_reprotect.store(true);
    pool_watch_flush_pending_locked();
    assert(g_watch_page_state[p_only10].load() == kPoolPageProtected);
    static uint64_t rw_va = 0;
    static std::atomic<uint32_t> rw_waiter_pauses{0};
    static std::atomic<bool> rw_waiter_done{false};
    static std::thread rw_waiter;
    rw_va = va;
    rw_waiter_pauses.store(0);
    rw_waiter_done.store(false);
    g_before_mprotect_rw_hook = [](void*, size_t) {
      rw_waiter = std::thread([] {
        g_tls_pause_counter = &rw_waiter_pauses;
        assert(idroid::gpu::prepare_write(rw_va + 64, 64));
        g_tls_pause_counter = nullptr;
        rw_waiter_done.store(true, std::memory_order_release);
      });
      while (rw_waiter_pauses.load(std::memory_order_acquire) == 0) {}
      assert(!rw_waiter_done.load(std::memory_order_acquire));
    };
    assert(prepare_write(va, 64));
    rw_waiter.join();
    assert(rw_waiter_done.load(std::memory_order_acquire));
    g_watch_page_faults[p_only10].store(0);
  }

  // Guest protection change (BSD/Mach ordering: on_protect BEFORE host mprotect):
  // 1) If host mprotect FAILS after on_protect on a protected page, the page must already be
  //    restored to its original logical RW permission so a subsequent store succeeds!
  g_pool_watch_need_reprotect.store(true);
  pool_watch_flush_pending_locked();
  assert(((rpc->pool_prot[p_only10 >> 6].load() >> (p_only10 & 63)) & 1) == 1);
  assert(is_watched_writable(va, va + hp));
  on_protect(va, hp, PROT_READ | PROT_WRITE | PROT_EXEC);
  assert(!is_watched_writable(va, va + hp));
  assert(((rpc->pool_prot[p_only10 >> 6].load() >> (p_only10 & 63)) & 1) == 0);
  assert(((rpc->pool_dirty[p_only10 >> 6].load() >> (p_only10 & 63)) & 1) == 1);
  // Simulated failed host mprotect: real store still succeeds because on_protect restored RW!
  *reinterpret_cast<volatile uint32_t*>(va) = 0x88DD88DDu;
  assert(*reinterpret_cast<volatile uint32_t*>(va) == 0x88DD88DDu);
  // 2) If host mprotect(PROT_NONE) succeeds after on_protect, handle_pool_write_fault returns false.
  assert(mprotect(reinterpret_cast<void*>(va), hp, PROT_NONE) == 0);
  assert(!handle_pool_write_fault(SIGSEGV, SEGV_ACCERR, 0, va));
  // Re-flushing or destroying the texture must NOT re-protect or override guest PROT_NONE.
  g_pool_watch_need_reprotect.store(true);
  pool_watch_flush_pending_locked();
  assert(((rpc->pool_prot[p_only10 >> 6].load() >> (p_only10 & 63)) & 1) == 0);
  destroy_obj(12);
  assert(!handle_pool_write_fault(SIGSEGV, SEGV_ACCERR, 0, va));
  assert(mprotect(reinterpret_cast<void*>(va), hp, PROT_READ | PROT_WRITE) == 0);

  // Guest unmap / MAP_FIXED (on_unmap BEFORE replacement mmap):
  // Invalidates watch state, clears pool_prot, AND restores RW so if MAP_FIXED subsequently
  // fails (e.g. bad fd), the original Shared pool mapping stays writable without faulting!
  make_buf(5, hp, hp);
  make_tex(13, 5, hp);
  pool_watch_flush_pending_locked();
  assert(((rpc->pool_prot[p_shared >> 6].load() >> (p_shared & 63)) & 1) == 1);
  on_unmap(va + hp, hp);
  assert(((rpc->pool_prot[p_shared >> 6].load() >> (p_shared & 63)) & 1) == 0);
  assert(((rpc->pool_dirty[p_shared >> 6].load() >> (p_shared & 63)) & 1) == 1);
  assert(!handle_pool_write_fault(SIGSEGV, SEGV_ACCERR, 0, va + hp));
  assert(!prepare_write(va + hp, hp));
  // Simulated failed MAP_FIXED: original Shared mapping is still RW, store completes cleanly!
  *reinterpret_cast<volatile uint32_t*>(va + hp) = 0x99EE99EEu;
  assert(*reinterpret_cast<volatile uint32_t*>(va + hp) == 0x99EE99EEu);

  // Watch-table exhaustion: occupy all 256 g_watch_blocks slots, then add a 257th PoolBlock.
  // pool_watch_add_block_locked must return false and textures over the unregistered 257th
  // block must NOT be watch-protected (leaving them RW on the conservative unprotected path).
  {
    for (size_t i = 0; i < kMaxWatchBlocks; ++i) {
      if (g_watch_blocks[i].active.load(std::memory_order_relaxed) == 0) {
        g_watch_blocks[i].va = 0x10000000ull + i * 0x10000ull;
        g_watch_blocks[i].end = g_watch_blocks[i].va + 0x10000ull;
        g_watch_blocks[i].pool_offset = 0x1000000ull + i * 0x10000ull;
        g_watch_blocks[i].active.store(1, std::memory_order_release);
      }
    }
    void* extra_mem = mmap(nullptr, blk_size, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(extra_mem != MAP_FAILED);
    const uint64_t extra_va = reinterpret_cast<uint64_t>(extra_mem);
    const uint64_t extra_poff = 0x8000000ull;  // 128 MiB -> page 32768
    const bool extra_watched = pool_watch_add_block_locked(extra_poff, extra_va, blk_size);
    assert(!extra_watched);
    g_pool_blocks[extra_poff] = {extra_va, blk_size, extra_watched};

    uint8_t extra_heap[kRgfxHeapOverPoolSize] = {};
    uint32_t ty = kRgfxCmdHeapOverPool; memcpy(extra_heap, &ty, 4);
    uint64_t hid = 200, epo = extra_poff, esz = blk_size;
    memcpy(extra_heap + 16, &hid, 8);
    memcpy(extra_heap + 32, &epo, 8);
    memcpy(extra_heap + 40, &esz, 8);
    pool_watch_note_message_locked(extra_heap, sizeof extra_heap);

    uint8_t extra_buf[kRgfxBufferAtOffsetSize] = {};
    ty = kRgfxCmdBufferAtOffset; memcpy(extra_buf, &ty, 4);
    uint64_t bid = 201, boff = 0, blen = hp;
    memcpy(extra_buf + 16, &bid, 8); memcpy(extra_buf + 24, &hid, 8);
    memcpy(extra_buf + 32, &boff, 8); memcpy(extra_buf + 40, &blen, 8);
    pool_watch_note_message_locked(extra_buf, sizeof extra_buf);

    uint8_t extra_tex[kRgfxLinearTextureFromBufferMinSize] = {};
    ty = kRgfxCmdLinearTextureFromBuffer; memcpy(extra_tex, &ty, 4);
    uint64_t tid = 202, bpr = 256;
    uint32_t h = static_cast<uint32_t>(hp / 256), mips = 1, arr = 1;
    memcpy(extra_tex + 16, &tid, 8); memcpy(extra_tex + 32, &bid, 8);
    memcpy(extra_tex + 48, &bpr, 8); memcpy(extra_tex + 76, &h, 4);
    memcpy(extra_tex + 84, &mips, 4); memcpy(extra_tex + 88, &arr, 4);
    pool_watch_note_message_locked(extra_tex, sizeof extra_tex);

    pool_watch_flush_pending_locked();
    const uint32_t p_extra = static_cast<uint32_t>(extra_poff >> 12);
    assert(g_pool_textures.find(tid) == g_pool_textures.end());
    assert(((rpc->pool_prot[p_extra >> 6].load() >> (p_extra & 63)) & 1) == 0);
    // Real CPU store into the 257th block succeeds directly without faulting!
    *reinterpret_cast<volatile uint32_t*>(extra_va) = 0xAA11BB22u;
    assert(*reinterpret_cast<volatile uint32_t*>(extra_va) == 0xAA11BB22u);

    g_pool_blocks.erase(extra_poff);
    munmap(extra_mem, blk_size);
  }

  pool_watch_reset_locked(false);
  munmap(rpc, sizeof(idroid::gpulink::ShmRpcWatch));
  munmap(mem, blk_size);
  printf("pool watch ok\n");
  return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "pool_watch.cpp"
            exe = Path(tmp) / "pool_watch"
            src.write_text(source, encoding="utf-8")
            subprocess.run(
                [compiler, "-std=c++20", "-O2", "-pthread", str(src), "-o", str(exe)],
                check=True,
            )
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=30)
            self.assertIn("pool watch ok", res.stdout)

    def test_gpu_host_pool_watch_uses_64k_slices(self):
        compiler = shutil.which("c++")
        if not compiler:
            self.skipTest("requires a host C++ compiler")
        text = GPU_HOST.read_text(encoding="utf-8")
        reset_fn = extract_function(text, "void reset_pool_watch_words_locked(")
        set_fn = extract_function(text, "void set_pool_watch_range(")
        clear_fn = extract_function(text, "void clear_pool_watch_range(")
        on_sync = extract_function(text, "static uint32_t on_pool_watch_sync(")

        source = r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <mutex>

namespace idroid::gpulink {
inline constexpr uint64_t kPoolWatchMaxBytes = 1024ull << 20;
inline constexpr uint32_t kPoolWatchPages = static_cast<uint32_t>(kPoolWatchMaxBytes >> 12);
inline constexpr uint32_t kPoolWatchWords = kPoolWatchPages / 64;
struct ShmRpcWatch {
  std::atomic<uint64_t> pool_prot[kPoolWatchWords];
  std::atomic<uint64_t> pool_dirty[kPoolWatchWords];
};
}  // namespace idroid::gpulink

namespace gpulink = idroid::gpulink;

struct Client {
  gpulink::ShmRpcWatch* watch_rpc = nullptr;
};

struct Host {
  uint64_t pool_base_ = 0x100000000ull;
  static constexpr uint64_t kPoolWatchSliceBytes = 64ull << 10;
  static constexpr uint32_t kPoolWatchSlices =
      static_cast<uint32_t>(gpulink::kPoolWatchMaxBytes / kPoolWatchSliceBytes);
  std::mutex pool_watch_lock_;
  gpulink::ShmRpcWatch* pool_watch_owner_[kPoolWatchSlices] = {};
''' + "\n" + reset_fn + "\n" + set_fn + "\n" + clear_fn + "\n" + on_sync + r'''
};

int main() {
  static Host host;
  static gpulink::ShmRpcWatch rpc_a{};
  static gpulink::ShmRpcWatch rpc_b{};
  Client ca{&rpc_a}, cb{&rpc_b};

  // Client A owns slice 0 [0, 64 KiB); Client B owns slice 1 [64 KiB, 128 KiB) in the same 256 KiB word.
  host.set_pool_watch_range(ca, 0, 64ull << 10);
  // Client A protects all 16 pages in slice 0 (bits 0..15) and has dirty=0 on pages 0..15.
  rpc_a.pool_prot[0].store(0xFFFFull);
  rpc_a.pool_dirty[0].store(0);

  // Client B takes slice 1 [64 KiB, 128 KiB): must NOT clear Client A's slice 0 ownership or bits!
  host.set_pool_watch_range(cb, 64ull << 10, 64ull << 10);
  // Client B protects pages 16..31 (bits 16..31) with page 18 (bit 18) dirty.
  rpc_b.pool_prot[0].store(0xFFFFull << 16);
  rpc_b.pool_dirty[0].store(1ull << 18);

  // Sync a 192 KiB texture spanning slice 0 (A, clean), slice 1 (B, 1 dirty page), slice 2 (unowned).
  const uint64_t mask[1] = {0xFFFFFFFFFFFFull};  // pages 0..47 (slices 0, 1, 2)
  uint64_t runs[16] = {};
  uint32_t n = Host::on_pool_watch_sync(&host, host.pool_base_, mask, 1, runs, 8);
  // Expected:
  //   - Slice 0 (pages 0..15): protected & clean -> NO dirty run!
  //   - Slice 1 (pages 16..31): page 18 dirty -> [18*4K, 19*4K), and bit 18 cleared in rpc_b.pool_dirty[0]!
  //   - Slice 2 (pages 32..47): unowned -> conservative [32*4K, 48*4K)!
  assert(n == 2);
  assert(runs[0] == (18ull << 12) && runs[1] == (19ull << 12));
  assert(runs[2] == (32ull << 12) && runs[3] == (48ull << 12));
  assert(rpc_b.pool_dirty[0].load() == 0);
  assert(rpc_a.pool_prot[0].load() == 0xFFFFull);

  // Second sync on slices 0..1 only: both A and B are now protected and clean -> 0 runs!
  const uint64_t mask_ab[1] = {0xFFFFFFFFull};
  uint32_t n2 = Host::on_pool_watch_sync(&host, host.pool_base_, mask_ab, 1, runs, 8);
  assert(n2 == 0);

  // Clearing Client B's slice 1 must leave Client A's slice 0 intact and mark slice 1 dirty conservatively.
  host.clear_pool_watch_range(64ull << 10, 64ull << 10);
  uint32_t n3 = Host::on_pool_watch_sync(&host, host.pool_base_, mask_ab, 1, runs, 8);
  assert(n3 == 1);
  assert(runs[0] == (16ull << 12) && runs[1] == (32ull << 12));
  printf("host 64k slice sync ok\n");
  return 0;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "host_slice_sync.cpp"
            exe = Path(tmp) / "host_slice_sync"
            src.write_text(source, encoding="utf-8")
            subprocess.run(
                [compiler, "-std=c++20", "-O2", "-pthread", str(src), "-o", str(exe)],
                check=True,
            )
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("host 64k slice sync ok", res.stdout)


if __name__ == "__main__":
    unittest.main()
