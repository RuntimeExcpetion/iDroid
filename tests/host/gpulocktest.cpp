// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the GPU client's lock around a connection handshake (kernel/gpu.cpp): a
// call that has to make a connection waits for the host's reply, and the client's close
// must not wait behind it, nor leave that connection unseen: the close is what shuts it
// down. Against an in-process AF_UNIX SOCK_SEQPACKET mock gpu-host whose open reply is
// held, a close from another thread returns at once and the waiting call ends.
//   scripts/test-host.sh
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../../kernel/gpu.h"
#include "../../kernel/gpu_link.h"
#include "../../kernel/gpu_shm_rpc.h"
#include "../../kernel/shm.h"
#include "../../kernel/vm.h"

namespace idroid {
bool thread_ending() { return false; }
char g_exe_path[1024] = "gpulocktest";
uint32_t g_log_mask = 0;
std::atomic<int> gone_lines{0};
void logf(const char* fmt, ...) {
  if (strstr(fmt, "the GPU's host at")) ++gone_lines;
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
  abort();
}
namespace path {
const char* root() { return ""; }
const char* shm_dir() { return "/tmp"; }
}  // namespace path
namespace vm {
uint64_t allocate(uint64_t len, uint64_t, uint64_t, bool) {
  void* p = mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? 0 : reinterpret_cast<uint64_t>(p);
}
void release(uint64_t addr, uint64_t len) { munmap(reinterpret_cast<void*>(addr), len); }
}  // namespace vm
namespace iosurface {
int32_t event_token(uint32_t id, bool exporting, std::span<const uint64_t> in, std::span<uint64_t> out) {
  if (id != 7 || in.size() != 3 || in[2] != 9 || out.size() != (exporting ? 1u : 2u)) return -1;
  out[0] = 0;
  if (!exporting) out[1] = 42;
  return 0;
}
std::atomic<uint64_t> unconfirmed{0};
bool retain_texture_token(uint32_t, bool) { return false; }
void release_texture_token(uint32_t) {}
std::atomic<bool> mock_may_defer{false};
bool pages_for_gpu(uint32_t id, uint64_t, uint64_t, uint64_t* at, uint64_t* bytes, bool* may_defer) {
  *at = *bytes = 16384;
  if (may_defer) *may_defer = mock_may_defer.load(std::memory_order_acquire);
  return id == 11 || id == 12;
}
void registration_done(uint32_t id, uint64_t client) {
  if (id == 11) unconfirmed = client;
}
}  // namespace iosurface
namespace shm {
void* alloc(size_t n) {
  // As in the kernel arena, processes see the same GPU host state after fork.
  void* p = mmap(nullptr, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (p == MAP_FAILED) abort();
  return p;
}
void* alloc_raw(size_t n) { return calloc(1, n); }
void free(void*) {}
void zero(void*, size_t) {}
void Lock::lock() {
  while (s_.exchange(1, std::memory_order_acquire) != 0) {
  }
}
void Lock::unlock() { s_.store(0, std::memory_order_release); }
void wake_all(std::atomic<uint32_t>* word) { word->fetch_add(1, std::memory_order_release); }
void futex_wake_one(std::atomic<uint32_t>*) {}
void futex_wake_all(std::atomic<uint32_t>*) {}
bool wait(std::atomic<uint32_t>*, uint32_t, int64_t, bool*) { return true; }
void quiesce_others() {}
void reset_after_fork() {}
QuiesceGuard::QuiesceGuard() {}
QuiesceGuard::~QuiesceGuard() {}
}  // namespace shm
}  // namespace idroid

using namespace idroid;

namespace idroid::gpu {
void set_alloc_retry_timeout_for_test(int64_t ms);
}

namespace {

int failures;
void check(bool ok, const char* what) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++failures;
}

int64_t now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

bool send_reply(int fd, const gpulink::Reply& rp, const void* extra, size_t extra_len, int pass_fd = -1) {
  iovec iov[2] = {{const_cast<gpulink::Reply*>(&rp), sizeof rp}, {const_cast<void*>(extra), extra_len}};
  msghdr msg{};
  msg.msg_iov = iov;
  msg.msg_iovlen = extra_len ? 2 : 1;
  alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int))];
  if (pass_fd >= 0) {
    memset(cbuf, 0, sizeof cbuf);
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof cbuf;
    cmsghdr* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &pass_fd, sizeof pass_fd);
  }
  ssize_t n;
  do n = sendmsg(fd, &msg, MSG_NOSIGNAL);
  while (n < 0 && errno == EINTR);
  return n == static_cast<ssize_t>(sizeof rp + extra_len);
}

// The device record (kernel/gpu.cpp's Record), then device info version 3 with the GPU
// host's row alignment, and no video caps.
struct Record {
  uint32_t magic, wire_version;
  uint64_t region_size, features, taken;
  uint32_t features_ext, device_info_size, video_caps_size, reserved;
};
static_assert(sizeof(Record) == 48);

struct MockHost {
  int listen_fd = -1;
  int region_fd = -1;
  std::string name;
  std::atomic<bool> open_seen{false};
  std::atomic<bool> advertise_one_way{false};
  std::atomic<bool> advertise_shm_rpc{false};
  std::atomic<bool> advertise_shm_rpc_watch{false};
  std::atomic<bool> refuse_shm_rpc_watch{false};
  std::atomic<bool> crash_after_shm_attach{false};
  std::atomic<uint32_t> shm_calls{0};
  std::atomic<uint32_t> shm_v1_attaches{0};
  std::atomic<uint32_t> shm_v2_attaches{0};
  std::atomic<bool> registering{false}, complete{false}, drained{false};
  std::atomic<bool> gate_blocking_calls{false};
  std::atomic<bool> blocked_call_entered{false};
  std::atomic<bool> doorbell_seen_while_blocked{false};
  std::atomic<uint64_t> last_surface_flags{UINT64_MAX};
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> next_seqno{41};
  std::atomic<int> surface_hold_count{1};
  std::atomic<uint32_t> hold_selector{0};
  std::atomic<bool> held_selector_entered{false};
  std::atomic<bool> held_doorbell_seen{false};
  std::atomic<bool> region_full{false};  // until the Free that waits for the Doorbell is done
  std::atomic<bool> keep_region_full{false};
  std::atomic<bool> free_entered{false};
  std::atomic<int> refused_allocs{0};
  std::mutex log_lock;
  std::vector<std::pair<uint32_t, uint32_t>> seen;  // (op, selector)
  std::thread thread;
  std::vector<std::thread> workers;

  void serve() {
    while (!stop.load()) {
      pollfd ready{listen_fd, POLLIN, 0};
      if (poll(&ready, 1, 50) <= 0) continue;
      int fd = accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd < 0) continue;
      workers.emplace_back([this, fd] { connection(fd); });
    }
  }

  void connection(int fd) {
    std::vector<uint8_t> buf(sizeof(gpulink::Request) + gpulink::kStructMax);
    while (true) {
      ssize_t n;
      do n = recv(fd, buf.data(), buf.size(), 0);
      while (n < 0 && errno == EINTR);
      if (n < static_cast<ssize_t>(sizeof(gpulink::Request))) break;
      gpulink::Request rq{};
      memcpy(&rq, buf.data(), sizeof rq);
      gpulink::Reply rp{};
      std::vector<uint8_t> payload;
      int pass_fd = -1;
      switch (rq.op) {
        case gpulink::kHello: {
          Record r{};
          r.magic = 0x56444749;  // IGDV
          r.wire_version = 3;
          r.region_size = 4ull << 20;
          r.device_info_size = 0x598;  // covers architecture_name[64] at 0x558..0x598
          payload.assign(sizeof r + r.device_info_size, 0);
          memcpy(payload.data(), &r, sizeof r);
          const char* arch = "vulkan_5143_44050a31_deadbeef";
          uint32_t version = 3, arch_len = static_cast<uint32_t>(strlen(arch)), rows = 64;
          memcpy(payload.data() + sizeof r, &version, sizeof version);
          memcpy(payload.data() + sizeof r + 8, &arch_len, sizeof arch_len);
          memcpy(payload.data() + sizeof r + 0x454, &rows, sizeof rows);
          memcpy(payload.data() + sizeof r + 0x558, arch, arch_len);
          rp.struct_out_size = static_cast<uint32_t>(payload.size());
          break;
        }
        case gpulink::kSurfaceRam:
          rp.scalars_out = 2;
          rp.out[0] = 4ull << 20;
          rp.out[1] = gpulink::kSurfacePolling;
          pass_fd = region_fd;
          break;
        case gpulink::kSurfacePoll:
          rp.scalars_out = 1;
          rp.out[0] = 5;  // invalid for a one-surface call
          if (rq.scalars_in == 3 && rq.in[1] != 17) rp.result = -1;
          if (rq.in[0] == 99) rp.scalars_out = 0;
          break;
        case gpulink::kMethod:
          {
            std::lock_guard<std::mutex> hold(log_lock);
            seen.push_back({rq.op, rq.selector});
          }
          if (gate_blocking_calls.load(std::memory_order_acquire)) {
            uint32_t submit_type = 0;
            if (rq.selector == 0x105 && rq.struct_in_size >= sizeof(uint32_t))
              memcpy(&submit_type, buf.data() + sizeof(gpulink::Request), sizeof submit_type);
            if (rq.selector == 0x101 || rq.selector == 0x102 || rq.selector == 8 ||
                (rq.selector == 0x105 && submit_type == 521)) {
              blocked_call_entered.store(true, std::memory_order_release);
              const auto deadline = now_ms() + 1000;
              while (!doorbell_seen_while_blocked.load(std::memory_order_acquire) && !stop.load() &&
                     now_ms() < deadline)
                usleep(1000);
            }
          }
          if (const uint32_t held = hold_selector.load(std::memory_order_acquire);
              held != 0 && rq.selector == held) {
            held_selector_entered.store(true, std::memory_order_release);
            const auto deadline = now_ms() + 1000;
            while (!held_doorbell_seen.load(std::memory_order_acquire) && !stop.load() &&
                   now_ms() < deadline)
              usleep(1000);
          }
          if (rq.selector == 0x102 && keep_region_full.load(std::memory_order_acquire)) {
            free_entered.store(true, std::memory_order_release);
            usleep(15000);
          } else if (rq.selector == 0x102) {
            region_full.store(false, std::memory_order_release);
          }
          if (rq.selector == 0x100 && rq.scalars_out >= 5) {
            rp.scalars_out = rq.scalars_out;
            rp.out[0] = 7;  // context 7
            rp.out[1] = 7ull << 40;
            rp.out[2] = 1ull << 46;
            rp.out[4] = 4ull << 20;
          } else if (rq.selector == 0x101) {
            if (rq.scalars_in != 2 || rq.scalars_out != 1) {
              rp.result = static_cast<int32_t>(0xE00002C2);  // kIOReturnBadArgument
            } else {
              rp.scalars_out = 1;
              rp.out[0] = 0;
              if (region_full.load(std::memory_order_acquire)) {
                rp.result = static_cast<int32_t>(0xE00002BD);  // kIOReturnNoMemory
                refused_allocs.fetch_add(1);
              }
            }
          } else if (rq.selector == 0x103 && rq.scalars_out >= 1) {
            rp.scalars_out = rq.scalars_out;
            rp.out[0] = 0;  // RGFX_STATUS_OK
          } else if (rq.selector == 3 && rq.scalars_out == 3) {
            rp.scalars_out = 3;
          } else if (rq.selector == 8 && rq.scalars_in == 1) {
            if (rq.in[0] == 0x1000 && surface_hold_count.fetch_sub(1, std::memory_order_acq_rel) > 0) {
              rp.result = 0;
            } else {
              rp.result = static_cast<int32_t>(0xE00002C2);  // kIOReturnBadArgument
            }
          } else if (rq.selector == 0x105 && rq.scalars_out == 1 &&
                     (rq.struct_in_size == 16 || rq.struct_in_size == 120)) {
            rp.scalars_out = 1;
            rp.out[0] = next_seqno.fetch_add(1) + 1;
          } else if (rq.selector == 0x105 && rq.scalars_out == 1 && rq.struct_in_size == 24) {
            uint64_t obj_id = 0;
            memcpy(&obj_id, buf.data() + sizeof(gpulink::Request) + 16, sizeof obj_id);
            rp.scalars_out = 1;
            rp.out[0] = (obj_id == ((7ull << 40) | 10ull)) ? 0 : next_seqno.fetch_add(1) + 1;
          } else if (rq.selector == 0x109 && rq.scalars_in == 8 && rq.in[4] == 11) {
            registering = true;
            const auto deadline = now_ms() + 3000;
            while (!complete && !stop && now_ms() < deadline) usleep(1000);
            drained = true;
          } else if (rq.selector == 0x109 && rq.scalars_in == 8 && rq.in[4] == 12) {
            last_surface_flags.store(rq.in[5], std::memory_order_release);
            rp.scalars_out = rq.scalars_out;
          }
          break;
        case gpulink::kMethodNoReply:
          {
            std::lock_guard<std::mutex> hold(log_lock);
            seen.push_back({rq.op, rq.selector});
          }
          continue;
        case gpulink::kSurfaceClientGone:
          rp.scalars_out = 1;
          if (rq.in[0] == 1 && drained) rp.out[0] = 1;
          if (rq.in[0] == 3) {
            rp.out[0] = 3;
            rp.scalars_out = 0;
          }
          break;
        case gpulink::kOpen: {
          open_seen.store(true, std::memory_order_release);
          // Held until the test has measured its close: a handshake in flight.
          while (!stop.load() && !release_open.load(std::memory_order_acquire)) usleep(1000);
          rp.client = 1;
          rp.key = 2;
          uint64_t caps = 0;
          if (advertise_one_way.load(std::memory_order_acquire)) caps |= gpulink::kOpenOneWay;
          if (advertise_shm_rpc.load(std::memory_order_acquire)) caps |= gpulink::kOpenShmRpc;
          if (advertise_shm_rpc_watch.load(std::memory_order_acquire))
            caps |= gpulink::kOpenShmRpcWatch;
          if (caps) {
            rp.scalars_out = 1;
            rp.out[0] = caps;
          }
          pass_fd = region_fd;
          break;
        }
        case gpulink::kAttachShmRpc:
        case gpulink::kAttachShmRpcWatch: {
          const bool with_watch = (rq.op == gpulink::kAttachShmRpcWatch);
          if (with_watch && refuse_shm_rpc_watch.load(std::memory_order_acquire)) {
            rp.result = -1;
            break;
          }
          const size_t map_bytes =
              with_watch ? sizeof(gpulink::ShmRpcWatch) : sizeof(gpulink::ShmRpc);
          const int rpc_fd = memfd_create("gpulocktest-rpc", MFD_CLOEXEC);
          if (rpc_fd < 0 || ftruncate(rpc_fd, static_cast<off_t>(map_bytes)) != 0) {
            if (rpc_fd >= 0) close(rpc_fd);
            rp.result = -1;
            break;
          }
          void* mapped = mmap(nullptr, map_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, rpc_fd, 0);
          if (mapped == MAP_FAILED) {
            close(rpc_fd);
            rp.result = -1;
            break;
          }
          auto* rpc = static_cast<gpulink::ShmRpc*>(mapped);
          if (with_watch) {
            gpulink::shm_rpc_watch_init(static_cast<gpulink::ShmRpcWatch*>(mapped));
            shm_v2_attaches.fetch_add(1, std::memory_order_relaxed);
          } else {
            gpulink::shm_rpc_init(rpc);
            shm_v1_attaches.fetch_add(1, std::memory_order_relaxed);
          }
          rp.scalars_out = 1;
          rp.out[0] = map_bytes;
          const bool sent = send_reply(fd, rp, nullptr, 0, rpc_fd);
          close(rpc_fd);
          if (sent && crash_after_shm_attach.load(std::memory_order_acquire)) {
            // Simulate abrupt gpu-host crash: close companion socket without setting rpc->closed.
            munmap(mapped, map_bytes);
            close(fd);
            return;
          }
          if (sent) {
            uint32_t cons = 0;
            while (!stop.load() && !rpc->closed.load(std::memory_order_acquire)) {
              const uint32_t prod = rpc->req_prod.load(std::memory_order_acquire);
              if (cons == prod) {
                pollfd pfd{fd, POLLIN | POLLRDHUP | POLLHUP, 0};
                if (poll(&pfd, 1, 0) > 0 && (pfd.revents & (POLLRDHUP | POLLHUP | POLLERR))) break;
                const uint32_t wake_gen = rpc->host_wake_gen.load(std::memory_order_acquire);
                rpc->host_sleeping.store(1, std::memory_order_seq_cst);
                if (rpc->req_prod.load(std::memory_order_seq_cst) == cons &&
                    !rpc->closed.load(std::memory_order_acquire) &&
                    rpc->host_wake_gen.load(std::memory_order_seq_cst) == wake_gen) {
                  gpulink::shm_rpc_futex_wait(&rpc->host_wake_gen, wake_gen, 20);
                }
                rpc->host_sleeping.store(0, std::memory_order_relaxed);
                continue;
              }
              const uint32_t pos = cons & gpulink::kShmRpcRingMask;
              gpulink::ShmRpcRecordHead head{};
              memcpy(&head, rpc->req_ring + pos, sizeof head);
              if (head.record_len == 0) {
                cons += gpulink::kShmRpcRingBytes - pos;
                rpc->req_cons.store(cons, std::memory_order_seq_cst);
                continue;
              }
              gpulink::Request srq{};
              memcpy(&srq, rpc->req_ring + pos + sizeof head, sizeof srq);
              std::vector<uint8_t> sin(srq.struct_in_size);
              if (srq.struct_in_size)
                memcpy(sin.data(), rpc->req_ring + pos + sizeof head + sizeof srq, srq.struct_in_size);
              cons += head.record_len;
              rpc->req_cons.store(cons, std::memory_order_seq_cst);
              if (rpc->client_space_waiting.load(std::memory_order_seq_cst) != 0)
                gpulink::shm_rpc_futex_wake(&rpc->req_cons, 1);

              shm_calls.fetch_add(1, std::memory_order_relaxed);
              {
                std::lock_guard<std::mutex> hold(log_lock);
                seen.push_back({srq.op, srq.selector});
              }
              if (srq.op == gpulink::kMethodNoReply && srq.selector == 0 &&
                  blocked_call_entered.load(std::memory_order_acquire)) {
                doorbell_seen_while_blocked.store(true, std::memory_order_release);
              }
              if (srq.op == gpulink::kMethodNoReply && srq.selector == 0 &&
                  held_selector_entered.load(std::memory_order_acquire)) {
                held_doorbell_seen.store(true, std::memory_order_release);
              }
              if (srq.op == gpulink::kMethod && head.seq != 0) {
                gpulink::Reply srp{};
                srp.scalars_out = srq.scalars_out;
                if (srq.selector == 0x100 && srq.scalars_out >= 5) {
                  srp.out[0] = 7;
                  srp.out[1] = 7ull << 40;
                  srp.out[2] = 1ull << 46;
                  srp.out[4] = 4ull << 20;
                } else if (srq.selector == 0x10b && srq.struct_out_max >= 16) {
                  srp.struct_out_size = 16;
                  memset(rpc->reply_struct, 0x5a, 16);
                } else if (srq.selector == 5 && srq.scalars_out >= 1) {
                  srp.out[0] = srq.struct_in_size;
                } else if (srq.selector == 0x105 && srq.scalars_out == 1) {
                  srp.out[0] = next_seqno.fetch_add(1) + 1;
                }
                memcpy(&rpc->reply, &srp, sizeof srp);
                rpc->reply_seq.store(head.seq, std::memory_order_seq_cst);
                if (rpc->client_sleeping.load(std::memory_order_seq_cst) != 0)
                  gpulink::shm_rpc_futex_wake(&rpc->reply_seq, 1);
              }
            }
          }
          gpulink::shm_rpc_close(rpc);
          munmap(mapped, map_bytes);
          close(fd);
          return;
        }
        default:
          break;
      }
      if (!send_reply(fd, rp, payload.data(), payload.size(), pass_fd)) break;
    }
    close(fd);
  }

  std::atomic<bool> release_open{false};
};

}  // namespace

int main() {
  MockHost host;
  host.region_fd = memfd_create("gpulocktest-region", MFD_CLOEXEC);
  if (host.region_fd < 0 || ftruncate(host.region_fd, 4ull << 20) != 0) return 1;
  host.listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  char name[64];
  snprintf(name, sizeof name, "@yd7-gpulocktest-%d", static_cast<int>(getpid()));
  host.name = name;
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  memcpy(addr.sun_path, name, strlen(name));
  addr.sun_path[0] = 0;  // the abstract namespace
  const socklen_t len = offsetof(sockaddr_un, sun_path) + strlen(name);
  if (host.listen_fd < 0 || bind(host.listen_fd, reinterpret_cast<sockaddr*>(&addr), len) != 0 ||
      listen(host.listen_fd, 8) != 0)
    return 1;
  host.thread = std::thread([&] { host.serve(); });

  const uint64_t trap_args[6] = {};
  constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xE00002C7);
  check(gpu::trap(1, 13, trap_args) == kIOReturnUnsupported,
        "gpu::trap returns unsupported before a device is adopted");

  check(gpu::use_host(host.name.c_str()), "use_host adopts the mock device");
  check(gpu::trap(1, 13, trap_args) == 0, "IOGPU device client trap 13 succeeds");
  check(gpu::trap(0x00020001u, 13, trap_args) == 0,
        "IOGPU device client with options mask trap 13 succeeds");
  check(gpu::trap(1, 12, trap_args) == kIOReturnUnsupported,
        "IOGPU device client unknown trap index is unsupported");
  check(gpu::trap(gpu::kBundleClient, 13, trap_args) == kIOReturnUnsupported,
        "RGFX bundle client rejects trap 13");
  check(gpu::trap(5, 13, trap_args) == kIOReturnUnsupported,
        "non-device IOGPU client type 5 rejects trap 13");
  uint32_t vendor_id = 0, device_id = 0;
  check(gpu::pci_ids(&vendor_id, &device_id) && vendor_id == 0x5143u && device_id == 0x44050a31u,
        "pci_ids parses vendor and device from architecture_name");
  check(gpu::open(gpu::kBundleClient) == 0, "open of the accelerator client");

  {
    const uint64_t args[] = {1, 2, 9, 7}, too_wide[] = {1, 2, 9, (1ull << 32) | 7};
    uint64_t exported[1] = {1}, imported[2] = {1, 0};
    std::vector<uint8_t> reply;
    check(!gpu::method(gpu::kBundleClient, 28, args, "", 0, exported, reply) && !exported[0],
          "export an event through the bundle's IOSurface token selector");
    check(!gpu::method(gpu::kBundleClient, 29, args, "", 0, imported, reply) &&
              !imported[0] && imported[1] == 42, "import an event and its initial value");
    check(gpu::method(gpu::kBundleClient, 29, too_wide, "", 0, imported, reply) != 0 &&
              gpu::method(gpu::kBundleClient, 28, args, "", 0, imported, reply) != 0,
          "event token calls reject a truncated surface id and wrong reply count");
  }
  int32_t call_result = 0;
  std::atomic<int64_t> call_done{0};
  std::thread call([&] {
    std::vector<uint64_t> out;
    std::vector<uint8_t> struct_out;
    const uint64_t in[] = {0};
    call_result = gpu::method(gpu::kBundleClient, 0x102 /* free */, in, "", 0, out, struct_out);
    call_done = now_ms();
  });
  // Lets the held handshake finish if the checks below cannot: a failure is a wrong
  // answer, not a test that hangs.
  std::atomic<bool> done{false};
  std::thread watchdog([&] {
    for (int i = 0; i < 2000 && !done.load(std::memory_order_acquire); ++i) usleep(1000);
    if (!done.load(std::memory_order_acquire)) host.release_open.store(true, std::memory_order_release);
  });
  const int64_t start = now_ms();
  while (!host.open_seen.load(std::memory_order_acquire) && now_ms() - start < 2000) usleep(1000);
  check(host.open_seen.load(), "the call is in its connection handshake");

  const int64_t before_close = now_ms();
  gpu::close(gpu::kBundleClient);
  const int64_t close_ms = now_ms() - before_close;
  check(close_ms < 500, "close is not held behind the handshake");

  // The close shut the handshake's connection down, so the call ends with it.
  while (!call_done && now_ms() - before_close < 1500) usleep(1000);
  check(call_done != 0 && call_done - before_close < 1200, "the call ends with the client's close");

  done.store(true, std::memory_order_release);
  host.release_open.store(true, std::memory_order_release);
  watchdog.join();
  call.join();
  check(call_result == static_cast<int32_t>(0xE00002D8) /* NotReady */ ||
            call_result == static_cast<int32_t>(0xE00002CD) /* NotOpen */,
        "the call reports the closed client");
  int ram = -1;
  uint64_t size = 0;
  bool polling = false;
  check(gpu::surface_ram(&ram, &size, &polling) && ram >= 0 && polling,
        "the host advertises surface polling with the RAM descriptor");
  const uint32_t ids[] = {11, 17, 21}, bad[] = {99, 17, 21};
  check(gpu::released_surfaces(ids) == 5, "the surface poll preserves the order of the request");
  check(!gpu::released_surfaces({ids, 1}) && !gpu::released_surfaces(bad),
        "an invalid release mask or missing scalar cannot free pixels");
  // Hold the request before the mock worker registers the block. A separate
  // poll can already see it as absent, but the lost reply must retain a pin.
  check(gpu::open(gpu::kBundleClient) == 0, "reopen for delayed registration");
  std::thread registering([&] {
    const uint64_t in[] = {0x4000, 16384, 16384, 1, 11, 1};
    std::vector<uint64_t> out(5);
    std::vector<uint8_t> bytes;
    call_result = gpu::method(gpu::kBundleClient, 0x109, in, "", 0, out, bytes);
  });
  const auto started = now_ms();
  while (!host.registering && now_ms() - started < 2000) usleep(1000);
  check(host.registering, "the host received the surface registration");
  gpu::close(gpu::kBundleClient);
  registering.join();
  check(call_result == static_cast<int32_t>(0xe00002eb) && iosurface::unconfirmed == 1 &&
            (gpu::released_surfaces(ids) & 1) && !gpu::surface_client_gone(1),
        "a close during registration pins the old client despite a premature absence");
  host.complete = true;
  const auto finishing = now_ms();
  while (!host.drained && now_ms() - finishing < 2000) usleep(1000);
  check(gpu::surface_client_gone(1) && !gpu::surface_client_gone(2) && !gpu::surface_client_gone(3),
        "only the drained client releases its registration pin");

  // SurfaceBlock defer bit: kernel sets kSurfaceBlockDefer only when cached AND may_defer,
  // and strips any guest-supplied bit when may_defer is false.
  check(gpu::open(gpu::kBundleClient) == 0, "open for surface block defer flag checks");
  {
    std::vector<uint64_t> out(5);
    std::vector<uint8_t> bytes;
    iosurface::mock_may_defer.store(true, std::memory_order_release);
    const uint64_t cached_in[] = {0x4000, 16384, 16384, 1, 12, 1};
    check(gpu::method(gpu::kBundleClient, 0x109, cached_in, "", 0, out, bytes) == 0 &&
              host.last_surface_flags.load(std::memory_order_acquire) ==
                  (1u | gpulink::kSurfaceBlockDefer),
          "cached SurfaceBlock with may_defer sets kSurfaceBlockDefer");
    const uint64_t lists_in[] = {0x4000, 16384, 16384, 1, 12, 2};  // kRgfxSurfaceCacheableLists
    check(gpu::method(gpu::kBundleClient, 0x109, lists_in, "", 0, out, bytes) == 0 &&
              host.last_surface_flags.load(std::memory_order_acquire) ==
                  (1u | gpulink::kSurfaceBlockDefer),
          "a resident-list offer allows caching and eligible deferral");
    const uint64_t uncached_in[] = {0x4000, 16384, 16384, 1, 12, 0};
    check(gpu::method(gpu::kBundleClient, 0x109, uncached_in, "", 0, out, bytes) == 0 &&
              host.last_surface_flags.load(std::memory_order_acquire) == 0,
          "uncached SurfaceBlock does not set kSurfaceBlockDefer");
    iosurface::mock_may_defer.store(false, std::memory_order_release);
    check(gpu::method(gpu::kBundleClient, 0x109, lists_in, "", 0, out, bytes) == 0 &&
              host.last_surface_flags.load(std::memory_order_acquire) == 1u,
          "a resident-list offer alone does not authorize deferral");
    const uint64_t spoof_in[] = {0x4000, 16384, 16384, 1, 12, 1u | gpulink::kSurfaceBlockDefer};
    check(gpu::method(gpu::kBundleClient, 0x109, spoof_in, "", 0, out, bytes) == 0 &&
              host.last_surface_flags.load(std::memory_order_acquire) == 1u,
          "SurfaceBlock strips guest-supplied kSurfaceBlockDefer when may_defer is false");
  }
  gpu::close(gpu::kBundleClient);

  gpu::reset_after_fork();  // close cached idle plain connection
  host.stop.store(true, std::memory_order_release);
  host.thread.join();
  for (auto& worker : host.workers) worker.join();
  close(host.listen_fd);

  // A dead host can draw enough retries from many clients to evict the crash
  // from the previous boot's 64 KiB tail. Every call should still reach dial().
  auto request = [] {
    std::vector<uint64_t> out;
    std::vector<uint8_t> bytes;
    const uint64_t in[] = {0};
    return gpu::method(gpu::kBundleClient, 0x102, in, "", 0, out, bytes);
  };
  constexpr auto not_ready = static_cast<int32_t>(0xE00002D8);
  check(gpu::open(gpu::kBundleClient) == 0, "open with the host absent");
  bool refused = true;
  int expected = 0;
  for (int i = 1; i <= 1024; ++i) {
    if (i == 1 << expected) ++expected;
    refused &= request() == not_ready;
    refused &= gone_lines == expected;
  }
  check(refused && gone_lines == 11, "1024 refused calls report NotReady and log at powers of two");
  pid_t child = fork();
  if (child == 0) {
    gpu::reset_after_fork();
    gone_lines = 0;
    gpu::open(gpu::kBundleClient);
    for (int i = 0; i < 1023; ++i)
      if (request() != not_ready || gone_lines != 0) _exit(1);
    _exit(0);
  }
  int status = 0;
  check(child > 0 && waitpid(child, &status, 0) == child && status == 0,
        "a new process shares the same outage");
  check(request() == not_ready && gone_lines == 12,
        "the parent logs refusal 2048 including the child's 1023 calls");
  host.workers.clear();
  host.listen_fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (host.listen_fd < 0 || bind(host.listen_fd, reinterpret_cast<sockaddr*>(&addr), len) != 0 ||
      listen(host.listen_fd, 8) != 0)
    return 1;
  host.stop = false;
  host.thread = std::thread([&] { host.serve(); });
  check(request() == 0, "the first call after the host returns succeeds");
  gpu::close(gpu::kBundleClient);

  // Verify one-way kMethodNoReply FIFO ordering, queue-destroy sync fallback, and pooled drain.
  host.advertise_one_way.store(true, std::memory_order_release);
  {
    std::lock_guard<std::mutex> hold(host.log_lock);
    host.seen.clear();
  }
  check(gpu::open(gpu::kBundleClient) == 0, "open with kOpenOneWay host");
  {
    std::vector<uint64_t> out5(5, 0);
    std::vector<uint8_t> bytes;
    check(gpu::method(gpu::kBundleClient, 0x100, {}, "", 0, out5, bytes) == 0 && out5[0] == 7,
          "OpenContext learns context 7");
    const uint64_t q_id = (7ull << 40) | 10ull;
    const uint64_t q_in[] = {q_id, 0, 0, 4096, 4096, 0};
    std::vector<uint64_t> out1(1, 99);
    check(gpu::method(gpu::kBundleClient, 0x103, q_in, "", 0, out1, bytes) == 0 && out1[0] == 0,
          "QueueCreate records tracked queue");

    auto make_destroy = [](uint64_t obj_id) {
      std::string s(24, '\0');
      uint32_t words[2] = {513, 24};
      memcpy(s.data(), words, sizeof words);
      memcpy(s.data() + 16, &obj_id, sizeof obj_id);
      return s;
    };
    const uint64_t bell_in[] = {1};
    const uint64_t retire_in[] = {q_id, 42};
    const uint64_t rel_in[] = {0x1000};
    std::vector<uint64_t> none;
    check(gpu::method(gpu::kBundleClient, 0, bell_in, "", 0, none, bytes) == 0, "one-way Doorbell");
    check(gpu::method(gpu::kBundleClient, 9, retire_in, "", 0, none, bytes) == 0, "one-way SurfaceRetire");

    // SurfaceBlockRelease stays synchronous so duplicate/invalid releases preserve BadArgument.
    check(gpu::method(gpu::kBundleClient, 8, rel_in, "", 0, none, bytes) == 0,
          "first SurfaceBlockRelease succeeds synchronously");
    check(gpu::method(gpu::kBundleClient, 8, rel_in, "", 0, none, bytes) ==
              static_cast<int32_t>(0xE00002C2),
          "duplicate SurfaceBlockRelease returns kIOReturnBadArgument");

    // Non-queue single-object Submit stays synchronous and preserves the host's nonzero seqno.
    out1[0] = 0;
    check(gpu::method(gpu::kBundleClient, 0x105, {}, make_destroy((7ull << 40) | 99ull), 0, out1, bytes) == 0 &&
              out1[0] == 42,
          "synchronous Submit OBJECT_DESTROY for non-queue preserves nonzero seqno");

    std::string batch = make_destroy((7ull << 40) | 100ull) + make_destroy((7ull << 40) | 101ull);
    out1[0] = 0;
    check(gpu::method(gpu::kBundleClient, 5, {}, batch, 0, out1, bytes) == 0 && out1[0] == 2,
          "one-way destroy-only SubmitBatch returns count 2");

    // Tracked queue destroy stays synchronous kMethod and returns 0.
    out1[0] = 99;
    check(gpu::method(gpu::kBundleClient, 0x105, {}, make_destroy(q_id), 0, out1, bytes) == 0 && out1[0] == 0,
          "tracked queue OBJECT_DESTROY stays synchronous and returns 0");

    // Another one-way call followed by TakeAnswers (pooled) must drain g_ordered_fd first.
    check(gpu::method(gpu::kBundleClient, 0, bell_in, "", 0, none, bytes) == 0,
          "one-way Doorbell before pooled TakeAnswers");
    const uint64_t wait_in[] = {0};
    out1[0] = 0;
    check(gpu::method(gpu::kBundleClient, 7, wait_in, "", 64, out1, bytes) == 0,
          "pooled TakeAnswers succeeds after draining ordered socket");

    std::vector<std::pair<uint32_t, uint32_t>> expected_seq = {
        {gpulink::kMethod, 0x100},
        {gpulink::kMethod, 0x103},
        {gpulink::kMethodNoReply, 0},
        {gpulink::kMethodNoReply, 9},
        {gpulink::kMethod, 3},  // drain_ordered barrier before pooled SurfaceBlockRelease
        {gpulink::kMethod, 8},
        {gpulink::kMethod, 8},
        {gpulink::kMethod, 0x105},
        {gpulink::kMethodNoReply, 5},
        {gpulink::kMethod, 0x105},
        {gpulink::kMethodNoReply, 0},
        {gpulink::kMethod, 3},  // drain_ordered barrier
        {gpulink::kMethod, 7},
    };
    std::lock_guard<std::mutex> hold(host.log_lock);
    check(host.seen == expected_seq,
          "one-way calls arrive in exact FIFO order and drain before pooled TakeAnswers");
  }
  gpu::close(gpu::kBundleClient);
  host.advertise_one_way.store(false, std::memory_order_release);

  // Verify v1-only host compatibility (G7: host advertises kOpenShmRpc without kOpenShmRpcWatch)
  // AND v2 watch negotiation / fallback to v1.
  host.advertise_one_way.store(true, std::memory_order_release);
  host.advertise_shm_rpc.store(true, std::memory_order_release);
  host.advertise_shm_rpc_watch.store(false, std::memory_order_release);
  host.refuse_shm_rpc_watch.store(false, std::memory_order_release);
  host.shm_calls.store(0, std::memory_order_relaxed);
  host.shm_v1_attaches.store(0, std::memory_order_relaxed);
  host.shm_v2_attaches.store(0, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> hold(host.log_lock);
    host.seen.clear();
  }
  check(gpu::open(gpu::kBundleClient) == 0, "open with v1-only kOpenOneWay | kOpenShmRpc host");
  {
    std::vector<uint64_t> out5(5, 0);
    std::vector<uint8_t> bytes;
    check(gpu::method(gpu::kBundleClient, 0x100, {}, "", 0, out5, bytes) == 0 && out5[0] == 7,
          "v1-only host attaches kAttachShmRpc (v1) and returns context 7");
    check(host.shm_v1_attaches.load() == 1 && host.shm_v2_attaches.load() == 0,
          "v1-only host uses kAttachShmRpc without attempting kAttachShmRpcWatch");
  }
  gpu::close(gpu::kBundleClient);

  // Verify v2 watch host cleanly falls back to v1 if kAttachShmRpcWatch is declined.
  host.advertise_shm_rpc_watch.store(true, std::memory_order_release);
  host.refuse_shm_rpc_watch.store(true, std::memory_order_release);
  host.shm_v1_attaches.store(0, std::memory_order_relaxed);
  host.shm_v2_attaches.store(0, std::memory_order_relaxed);
  check(gpu::open(gpu::kBundleClient) == 0, "open with kOpenShmRpcWatch declined host");
  {
    std::vector<uint64_t> out5(5, 0);
    std::vector<uint8_t> bytes;
    check(gpu::method(gpu::kBundleClient, 0x100, {}, "", 0, out5, bytes) == 0 && out5[0] == 7 &&
              host.shm_v1_attaches.load() == 1 && host.shm_v2_attaches.load() == 0,
          "declined kAttachShmRpcWatch falls back cleanly to v1 kAttachShmRpc");
  }
  gpu::close(gpu::kBundleClient);
  host.refuse_shm_rpc_watch.store(false, std::memory_order_release);

  // Verify v2 shared-memory SPSC RPC ring with watch bitmaps: upgrade via kAttachShmRpcWatch,
  // struct_out payload, ring wrap-around past 256 KiB, mixed one-way + sync FIFO, and drain.
  host.shm_calls.store(0, std::memory_order_relaxed);
  host.shm_v1_attaches.store(0, std::memory_order_relaxed);
  host.shm_v2_attaches.store(0, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> hold(host.log_lock);
    host.seen.clear();
  }
  check(gpu::open(gpu::kBundleClient) == 0, "open with kOpenOneWay | kOpenShmRpc | kOpenShmRpcWatch host");
  {
    std::vector<uint64_t> out5(5, 0);
    std::vector<uint8_t> bytes;
    check(gpu::method(gpu::kBundleClient, 0x100, {}, "", 0, out5, bytes) == 0 && out5[0] == 7 &&
              host.shm_v2_attaches.load() == 1 && host.shm_v1_attaches.load() == 0,
          "shm RPC v2 watch OpenContext returns context 7");
    std::vector<uint64_t> none;
    check(gpu::method(gpu::kBundleClient, 0x10b, {}, "", 16, none, bytes) == 0 && bytes.size() == 16 &&
              bytes[0] == 0x5a && bytes[15] == 0x5a,
          "shm RPC returns struct_out bytes intact");
    // Exercise ring wrap-around (> 256 KiB total) with mixed one-way Doorbells and 4 KiB sync SubmitBatch.
    std::string big_in(4000, 'B');
    std::vector<uint64_t> out1(1, 0);
    const uint64_t bell_in[] = {1};
    bool wrap_ok = true;
    for (int i = 0; i < 80; ++i) {
      wrap_ok &= gpu::method(gpu::kBundleClient, 0, bell_in, "", 0, none, bytes) == 0;
      wrap_ok &= gpu::method(gpu::kBundleClient, 5, {}, big_in, 0, out1, bytes) == 0 && out1[0] == 4000;
    }
    check(wrap_ok && host.shm_calls.load() >= 162,
          "shm RPC handles 80 wrap-around rounds (>320 KiB) with mixed one-way and sync calls");
    // One-way call followed by pooled TakeAnswers must drain shm RPC first.
    {
      std::lock_guard<std::mutex> hold(host.log_lock);
      host.seen.clear();
    }
    check(gpu::method(gpu::kBundleClient, 0, bell_in, "", 0, none, bytes) == 0,
          "shm RPC one-way Doorbell before pooled TakeAnswers");
    const uint64_t wait_in[] = {0};
    check(gpu::method(gpu::kBundleClient, 7, wait_in, "", 64, out1, bytes) == 0,
          "pooled TakeAnswers drains shm RPC ring first");
    std::vector<std::pair<uint32_t, uint32_t>> want_drain = {
        {gpulink::kMethodNoReply, 0},
        {gpulink::kMethod, 3},
        {gpulink::kMethod, 7},
    };
    std::lock_guard<std::mutex> hold(host.log_lock);
    check(host.seen == want_drain, "shm RPC FIFO order preserved across pooled TakeAnswers drain");
  }
  // Blocking selectors that may wait on BLOCK_RELEASE / drain_context_after_published /
  // wait_for_surface_writers must not hold g_ordered_lock while waiting, or a concurrent
  // one-way Doorbell on the same process deadlocks.
  {
    host.gate_blocking_calls.store(true, std::memory_order_release);
    auto check_no_deadlock_with_doorbell = [&](const char* label, auto call_fn) {
      host.blocked_call_entered.store(false, std::memory_order_release);
      host.doorbell_seen_while_blocked.store(false, std::memory_order_release);
      int32_t rc = -1;
      const int64_t t0 = now_ms();
      std::thread worker([&] { rc = call_fn(); });
      const int64_t wait_deadline = now_ms() + 1000;
      while (!host.blocked_call_entered.load(std::memory_order_acquire) && now_ms() < wait_deadline)
        usleep(1000);
      const bool entered = host.blocked_call_entered.load(std::memory_order_acquire);
      const uint64_t bell_in[] = {1};
      std::vector<uint64_t> none;
      std::vector<uint8_t> bytes;
      const int32_t bell_rc = gpu::method(gpu::kBundleClient, 0, bell_in, "", 0, none, bytes);
      worker.join();
      const int64_t elapsed = now_ms() - t0;
      check(entered && bell_rc == 0 && rc == 0 &&
                host.doorbell_seen_while_blocked.load(std::memory_order_acquire) && elapsed < 500,
            label);
    };
    check_no_deadlock_with_doorbell("Free does not block concurrent Doorbell on shm RPC", [] {
      const uint64_t free_in[] = {0x2000};
      std::vector<uint64_t> none;
      std::vector<uint8_t> bytes;
      return gpu::method(gpu::kBundleClient, 0x102, free_in, "", 0, none, bytes);
    });
    check_no_deadlock_with_doorbell("Alloc does not block concurrent Doorbell on shm RPC", [] {
      const uint64_t alloc_in[] = {4096, 4096};
      std::vector<uint64_t> out1(1, 0);
      std::vector<uint8_t> bytes;
      return gpu::method(gpu::kBundleClient, 0x101, alloc_in, "", 0, out1, bytes);
    });
    host.surface_hold_count.store(1, std::memory_order_release);
    check_no_deadlock_with_doorbell(
        "SurfaceBlockRelease does not block concurrent Doorbell on shm RPC", [] {
          const uint64_t rel_in[] = {0x1000};
          std::vector<uint64_t> none;
          std::vector<uint8_t> bytes;
          return gpu::method(gpu::kBundleClient, 8, rel_in, "", 0, none, bytes);
        });
    check_no_deadlock_with_doorbell(
        "Submit(TEXTURE_FROM_IOSURFACE) shader-read does not block concurrent Doorbell on shm RPC",
        [] {
          std::string msg(120, '\0');
          uint32_t hdr[2] = {521, 120};
          uint32_t usage = 1;  // kShaderRead
          memcpy(msg.data(), hdr, sizeof hdr);
          memcpy(msg.data() + 96, &usage, sizeof usage);
          std::vector<uint64_t> out1(1, 0);
          std::vector<uint8_t> bytes;
          return gpu::method(gpu::kBundleClient, 0x105, {}, msg, 0, out1, bytes);
        });
    host.gate_blocking_calls.store(false, std::memory_order_release);
    // Non-shader-read TEXTURE_FROM_IOSURFACE views (render target usage=4, combined usage=5)
    // do not wait on surface writers in gpu-host and stay on the ordered ShmRpc channel
    // without triggering a synchronous Features (selector 3) drain barrier.
    for (uint32_t usage : {4u, 5u}) {
      {
        std::lock_guard<std::mutex> hold(host.log_lock);
        host.seen.clear();
      }
      const uint32_t before = host.shm_calls.load(std::memory_order_relaxed);
      const uint64_t bell_in[] = {1};
      std::vector<uint64_t> none;
      std::vector<uint8_t> bytes;
      check(gpu::method(gpu::kBundleClient, 0, bell_in, "", 0, none, bytes) == 0,
            "one-way Doorbell before non-shader-read TEXTURE_FROM_IOSURFACE");
      std::string msg(120, '\0');
      uint32_t hdr[2] = {521, 120};
      memcpy(msg.data(), hdr, sizeof hdr);
      memcpy(msg.data() + 96, &usage, sizeof usage);
      std::vector<uint64_t> out1(1, 0);
      const int32_t rc = gpu::method(gpu::kBundleClient, 0x105, {}, msg, 0, out1, bytes);
      const std::vector<std::pair<uint32_t, uint32_t>> want_seq = {
          {gpulink::kMethodNoReply, 0},
          {gpulink::kMethod, 0x105},
      };
      bool seq_ok = false;
      {
        std::lock_guard<std::mutex> hold(host.log_lock);
        seq_ok = (host.seen == want_seq);
      }
      check(rc == 0 && out1[0] > 0 &&
                host.shm_calls.load(std::memory_order_relaxed) == before + 2 && seq_ok,
            usage == 4u ? "render-target TEXTURE_FROM_IOSURFACE stays on ordered ShmRpc without barrier"
                        : "combined-usage TEXTURE_FROM_IOSURFACE stays on ordered ShmRpc without barrier");
    }
    // While a Free waits, an Alloc that there is room for is answered at once, and one that only
    // that Free's block has room for gets it, once the GPU work the Free waits for went on.
    for (const bool full : {false, true}) {
      host.held_selector_entered.store(false, std::memory_order_release);
      host.held_doorbell_seen.store(false, std::memory_order_release);
      host.refused_allocs.store(0);
      host.region_full.store(full, std::memory_order_release);
      host.hold_selector.store(0x102, std::memory_order_release);
      int32_t free_r = -1, alloc_r = -1;
      std::atomic<bool> alloc_done{false};
      std::thread freeing([&] {
        const uint64_t win[] = {0x2000};
        std::vector<uint64_t> fout;
        std::vector<uint8_t> fbytes;
        free_r = gpu::method(gpu::kBundleClient, 0x102, win, "", 0, fout, fbytes);
      });
      const auto enter_deadline = now_ms() + 1000;
      while (!host.held_selector_entered.load(std::memory_order_acquire) &&
             now_ms() < enter_deadline)
        usleep(1000);
      std::thread allocating([&] {
        const uint64_t win[] = {16384, 16384};
        std::vector<uint64_t> aout(1, 0);
        std::vector<uint8_t> abytes;
        alloc_r = gpu::method(gpu::kBundleClient, 0x101, win, "", 0, aout, abytes);
        alloc_done.store(true, std::memory_order_release);
      });
      const auto alloc_deadline = now_ms() + 500;
      while (!alloc_done.load(std::memory_order_acquire) && host.refused_allocs.load() == 0 &&
             now_ms() < alloc_deadline)
        usleep(1000);
      usleep(50000);
      const bool before_bell = alloc_done.load(std::memory_order_acquire);
      const uint64_t bell_in[] = {1};
      std::vector<uint64_t> none;
      std::vector<uint8_t> bbytes;
      const int64_t bt0 = now_ms();
      const int32_t br = gpu::method(gpu::kBundleClient, 0, bell_in, "", 0, none, bbytes);
      const int64_t bell_ms = now_ms() - bt0;
      freeing.join();
      allocating.join();
      char msg[160];
      snprintf(msg, sizeof msg, "Alloc beside a waiting Free, region %s (r=0x%x refused=%d bell=%lldms)",
               full ? "full" : "with room", static_cast<uint32_t>(alloc_r),
               host.refused_allocs.load(), (long long)bell_ms);
      check(host.held_selector_entered.load(std::memory_order_acquire) &&
                host.held_doorbell_seen.load(std::memory_order_acquire) &&
                free_r == 0 && alloc_r == 0 && br == 0 && bell_ms < 200 && before_bell == !full &&
                host.refused_allocs.load() == (full ? 1 : 0),
            msg);
    }
    host.hold_selector.store(0, std::memory_order_release);
    // Malformed Alloc (missing alignment) must be rejected with kIOReturnBadArgument.
    {
      const uint64_t bad_in[] = {16384};
      std::vector<uint64_t> aout(1, 0);
      std::vector<uint8_t> abytes;
      const int32_t r = gpu::method(gpu::kBundleClient, 0x101, bad_in, "", 0, aout, abytes);
      check(r == static_cast<int32_t>(0xE00002C2), "malformed Alloc (1 input) returns kIOReturnBadArgument");
    }
    // Repeated release completions must not extend Alloc retries past the deadline.
    {
      gpu::set_alloc_retry_timeout_for_test(120);
      host.refused_allocs.store(0);
      host.free_entered.store(false, std::memory_order_release);
      host.region_full.store(true, std::memory_order_release);
      host.keep_region_full.store(true, std::memory_order_release);
      std::atomic<bool> stop_frees{false};
      std::vector<std::thread> free_threads;
      for (int i = 0; i < 2; ++i) {
        free_threads.emplace_back([&] {
          const uint64_t win[] = {0x2000};
          std::vector<uint64_t> fout;
          std::vector<uint8_t> fbytes;
          while (!stop_frees.load(std::memory_order_acquire)) {
            (void)gpu::method(gpu::kBundleClient, 0x102, win, "", 0, fout, fbytes);
          }
        });
      }
      const auto free_deadline = now_ms() + 1000;
      while (!host.free_entered.load(std::memory_order_acquire) && now_ms() < free_deadline)
        usleep(1000);
      const int64_t t0 = now_ms();
      const uint64_t win[] = {16384, 16384};
      std::vector<uint64_t> aout(1, 0);
      std::vector<uint8_t> abytes;
      const int32_t alloc_r = gpu::method(gpu::kBundleClient, 0x101, win, "", 0, aout, abytes);
      const int64_t elapsed = now_ms() - t0;
      stop_frees.store(true, std::memory_order_release);
      for (auto& t : free_threads) t.join();
      host.keep_region_full.store(false, std::memory_order_release);
      host.region_full.store(false, std::memory_order_release);
      gpu::set_alloc_retry_timeout_for_test(5000);
      char msg[160];
      snprintf(msg, sizeof msg,
               "Alloc retry stops at deadline despite continuous Frees (r=0x%x refused=%d elapsed=%lldms)",
               static_cast<uint32_t>(alloc_r), host.refused_allocs.load(), (long long)elapsed);
      check(host.free_entered.load(std::memory_order_acquire) &&
                alloc_r == static_cast<int32_t>(0xE00002BD) && host.refused_allocs.load() >= 2 &&
                elapsed >= 100 && elapsed < 1000,
            msg);
    }
    // A zero retry deadline must return after the first refused Alloc even while Frees complete.
    {
      gpu::set_alloc_retry_timeout_for_test(0);
      host.refused_allocs.store(0);
      host.free_entered.store(false, std::memory_order_release);
      host.region_full.store(true, std::memory_order_release);
      host.keep_region_full.store(true, std::memory_order_release);
      std::atomic<bool> stop_frees{false};
      std::thread free_thread([&] {
        const uint64_t win[] = {0x2000};
        std::vector<uint64_t> fout;
        std::vector<uint8_t> fbytes;
        while (!stop_frees.load(std::memory_order_acquire)) {
          (void)gpu::method(gpu::kBundleClient, 0x102, win, "", 0, fout, fbytes);
        }
      });
      const auto free_deadline = now_ms() + 1000;
      while (!host.free_entered.load(std::memory_order_acquire) && now_ms() < free_deadline)
        usleep(1000);
      const uint64_t win[] = {16384, 16384};
      std::vector<uint64_t> aout(1, 0);
      std::vector<uint8_t> abytes;
      const int32_t alloc_r = gpu::method(gpu::kBundleClient, 0x101, win, "", 0, aout, abytes);
      stop_frees.store(true, std::memory_order_release);
      free_thread.join();
      host.keep_region_full.store(false, std::memory_order_release);
      host.region_full.store(false, std::memory_order_release);
      gpu::set_alloc_retry_timeout_for_test(5000);
      check(host.free_entered.load(std::memory_order_acquire) &&
                alloc_r == static_cast<int32_t>(0xE00002BD) && host.refused_allocs.load() == 1,
            "zero Alloc retry deadline refuses immediately without retrying despite live Frees");
    }
  }
  gpu::close(gpu::kBundleClient);

  // Verify abrupt gpu-host crash after ShmRpc attach (companion socket closes without setting
  // rpc->closed) aborts ordered sync calls promptly instead of hanging forever.
  host.crash_after_shm_attach.store(true, std::memory_order_release);
  check(gpu::open(gpu::kBundleClient) == 0, "open for abrupt ShmRpc host crash test");
  {
    std::vector<uint64_t> out5(5, 0);
    std::vector<uint8_t> bytes;
    const int64_t t0 = now_ms();
    const int32_t r = gpu::method(gpu::kBundleClient, 0x100, {}, "", 0, out5, bytes);
    const int64_t elapsed = now_ms() - t0;
    check(r == static_cast<int32_t>(0xE00002EB) /* kIOReturnAborted */ && elapsed < 500,
          "abrupt ShmRpc host crash aborts sync call via companion socket without rpc->closed");
  }
  gpu::close(gpu::kBundleClient);
  host.crash_after_shm_attach.store(false, std::memory_order_release);
  host.advertise_one_way.store(false, std::memory_order_release);
  host.advertise_shm_rpc.store(false, std::memory_order_release);
  host.advertise_shm_rpc_watch.store(false, std::memory_order_release);

  // Exercise ShmRpc ring-full host crash and host disconnect/fallback race between last check and FUTEX_WAIT.
  {
    const int rfd = memfd_create("gpulocktest-shm-race", MFD_CLOEXEC);
    check(rfd >= 0 && ftruncate(rfd, static_cast<off_t>(sizeof(gpulink::ShmRpc))) == 0,
          "create memfd for ShmRpc race tests");
    auto* rpc = static_cast<gpulink::ShmRpc*>(
        mmap(nullptr, sizeof(gpulink::ShmRpc), PROT_READ | PROT_WRITE, MAP_SHARED, rfd, 0));
    close(rfd);
    check(rpc != MAP_FAILED, "mmap ShmRpc for race tests");
    gpulink::shm_rpc_init(rpc);

    // 1) Ring-full backpressure aborts promptly when peer socket closes without rpc->closed.
    int sp[2] = {-1, -1};
    check(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, sp) == 0,
          "socketpair for ring-full peer-gone test");
    gpulink::Request rq{};
    rq.magic = gpulink::kMagic;
    rq.op = gpulink::kMethodNoReply;
    rq.struct_in_size = gpulink::kStructMax;
    std::vector<uint8_t> filler(gpulink::kStructMax, 0x11);
    // Fill ring until next enqueue must wait for space.
    while (gpulink::kShmRpcRingBytes -
               (rpc->req_prod.load(std::memory_order_relaxed) -
                rpc->req_cons.load(std::memory_order_relaxed)) >=
           gpulink::kStructMax + 256) {
      if (!gpulink::shm_rpc_enqueue(rpc, rq, filler.data(), nullptr, [] { return false; }, sp[0]))
        break;
    }
    std::thread killer([&] {
      usleep(20000);
      close(sp[1]);
    });
    const int64_t t0 = now_ms();
    const bool enq =
        gpulink::shm_rpc_enqueue(rpc, rq, filler.data(), nullptr, [] { return false; }, sp[0]);
    const int64_t elapsed = now_ms() - t0;
    killer.join();
    close(sp[0]);
    check(!enq && elapsed < 500, "ring-full shm_rpc_enqueue aborts when peer socket closes");

    // 2) Fallback wake (shm_rpc_wake_host) advances host_wake_gen without closing rpc,
    //    so an indefinite FUTEX_WAIT entered after the wake returns immediately.
    gpulink::shm_rpc_init(rpc);
    uint32_t wake_gen = rpc->host_wake_gen.load(std::memory_order_acquire);
    gpulink::shm_rpc_wake_host(rpc);
    const int64_t t1 = now_ms();
    gpulink::shm_rpc_futex_wait(&rpc->host_wake_gen, wake_gen, -1);
    check(now_ms() - t1 < 200 && rpc->closed.load(std::memory_order_acquire) == 0,
          "shm_rpc_wake_host wakes indefinite host FUTEX_WAIT without setting closed");

    // 3) Disconnect between final peer_dead() check and indefinite FUTEX_WAIT never hangs.
    wake_gen = rpc->host_wake_gen.load(std::memory_order_acquire);
    gpulink::shm_rpc_close(rpc);
    const int64_t t2 = now_ms();
    gpulink::shm_rpc_futex_wait(&rpc->host_wake_gen, wake_gen, -1);
    check(now_ms() - t2 < 200 && rpc->closed.load(std::memory_order_acquire) == 1,
          "shm_rpc_close before indefinite host FUTEX_WAIT cannot miss final wake");

    munmap(rpc, sizeof(gpulink::ShmRpc));
  }

  host.stop = true;
  host.thread.join();
  for (auto& worker : host.workers) worker.join();
  close(host.listen_fd);
  gone_lines = 0;
  gpu::open(gpu::kBundleClient);
  check(request() == not_ready && gone_lines == 1, "a second outage immediately reports its first refusal");
  gpu::close(gpu::kBundleClient);
  close(host.region_fd);
  // Check malformed architecture names leave pci_ids() false without failing use_record().
  auto check_bad_arch = [&](const char* arch, const char* label) {
    pid_t pid = fork();
    if (pid == 0) {
      const char* tmp = getenv("TMPDIR");
      if (!tmp || !tmp[0]) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
      char path[256];
      snprintf(path, sizeof path, "%s/gpulock-rec-XXXXXX", tmp);
      int fd = mkstemp(path);
      if (fd < 0) _exit(2);
      Record r{};
      r.magic = 0x56444749;
      r.wire_version = 3;
      r.region_size = 4ull << 20;
      r.device_info_size = 0x598;
      std::vector<uint8_t> rec(sizeof r + r.device_info_size, 0);
      memcpy(rec.data(), &r, sizeof r);
      uint32_t version = 3, arch_len = static_cast<uint32_t>(strlen(arch));
      memcpy(rec.data() + sizeof r, &version, sizeof version);
      memcpy(rec.data() + sizeof r + 8, &arch_len, sizeof arch_len);
      memcpy(rec.data() + sizeof r + 0x558, arch, arch_len);
      ssize_t wn = write(fd, rec.data(), rec.size());
      close(fd);
      bool ok = wn == static_cast<ssize_t>(rec.size()) && gpu::use_record(path);
      unlink(path);
      uint32_t v = 1, d = 1;
      bool has_ids = gpu::pci_ids(&v, &d);
      _exit(ok && !has_ids ? 0 : 1);
    }
    int status = 0;
    check(pid > 0 && waitpid(pid, &status, 0) == pid && status == 0, label);
  };
  check_bad_arch("metal_apple", "malformed non-vulkan architecture_name yields no pci_ids");
  check_bad_arch("vulkan_0_1234", "zero vendor in architecture_name yields no pci_ids");
  printf("gpulocktest: %s\n", failures ? "FAILED" : "all ok");
  return failures ? 1 : 0;
}
