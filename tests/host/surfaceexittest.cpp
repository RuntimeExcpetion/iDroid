// SPDX-License-Identifier: GPL-3.0-or-later

// What becomes of a process's IOSurface references when it ends: the real process and IPC tables,
// arena and surface table with Linux children, as proclifecycle.cpp, whose helpers this uses.
// References left behind fill the surface RAM; one returned too many gives a surface that is
// still used to another.
//   scripts/test-host.sh
#define IDROID_REAL_IOSURFACE
#define main proclifecycle_main
#include "proclifecycle.cpp"
#undef main

#include <sys/mman.h>
#include <sys/stat.h>

#include <filesystem>
#include <functional>
#include <random>

#include "../../kernel/gpu.h"
#include "../../kernel/iosurface.h"

namespace idroid {
char g_exe_path[1024] = "surfaceexittest";
namespace path {
static char g_dir[256];
const char* shm_dir() { return g_dir; }
}  // namespace path
namespace vm {
// As in the kernel, a released range is reserved still, and a later allocation gets it: here the next
// of its length. (Both are called with the mappings' lock, or by a process's only thread.)
std::vector<std::pair<uint64_t, uint64_t>> g_released;
uint64_t allocate(uint64_t len, uint64_t, uint64_t, bool) {
  for (size_t i = g_released.size(); i-- > 0;)
    if (g_released[i].second == len) {
      const uint64_t addr = g_released[i].first;
      g_released.erase(g_released.begin() + static_cast<long>(i));
      return addr;
    }
  void* p = mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  return p == MAP_FAILED ? 0 : reinterpret_cast<uint64_t>(p);
}
void release(uint64_t addr, uint64_t len) {
  mmap(reinterpret_cast<void*>(addr), len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  g_released.emplace_back(addr, len);
}
int deallocate(uint64_t, uint64_t) { fatal("unexpected guest memory"); }
}  // namespace vm
namespace trap {
int32_t audit_auid_of(int32_t) { return -1; }
}
namespace gpu {
int g_ram = -1;
uint64_t g_ram_bytes = 0;
std::atomic<uint32_t>* g_host_holds;  // shared: the surface a block of the host's still names
uint32_t surface_row_alignment() { return 64; }
SurfacePlaneLayout surface_plane_layout() { return {64, 64, 0, 0}; }
bool surface_ram(int* fd, uint64_t* size, bool* polling) {
  if (polling) *polling = true;
  *fd = g_ram;
  *size = g_ram_bytes;
  return true;
}
bool surface_gone(uint32_t) { return true; }
bool surface_client_gone(uint64_t) { return true; }
uint32_t released_surfaces(std::span<const uint32_t> ids) {
  uint32_t mask = 0;
  for (size_t i = 0; i < ids.size(); ++i)
    if (ids[i] != g_host_holds->load()) mask |= 1u << i;
  return mask;
}
std::atomic<bool> g_lock_waits, g_lock_waiting;  // for a GPU that is not done with the surface
void surface_lock(uint32_t, bool) {
  if (!g_lock_waits) return;
  g_lock_waiting = true;
  for (;;) pause();
}
void surface_publish(uint32_t) {}
}  // namespace gpu
}  // namespace idroid

namespace {
namespace ios = idroid::iosurface;
constexpr uint64_t kBytes = 2 * idroid::vm::kPage;  // a surface's state page, and one of pixels

struct Made { uint32_t id = 0; uint32_t* pixels = nullptr; };

Made made(int32_t result, const std::vector<uint8_t>& reply) {
  Made m;
  if (result) return m;
  memcpy(&m.pixels, reply.data(), 8);
  memcpy(&m.id, reply.data() + 0x18, 4);
  return m;
}
Made create() {
  ios::Props p{};
  p.width = p.height = 16;
  p.pixel_format = 0x42475241;  // 'BGRA'
  std::vector<uint64_t> out;
  std::vector<uint8_t> reply;
  return made(ios::method(0, {}, "", &p, out, reply), reply);
}
Made lookup(uint32_t selector, uint64_t name) {
  std::vector<uint64_t> out;
  std::vector<uint8_t> reply;
  return made(ios::method(selector, {name}, "", nullptr, out, reply), reply);
}
bool release(uint32_t id) {
  const uint64_t args[6] = {id};
  return ios::trap(5, args) == 0;
}
// Whether the table has it, even where its creator was killed before it made the file.
bool exists(uint32_t id) {
  std::vector<uint64_t> out;
  std::vector<uint8_t> reply;
  const int32_t result = ios::method(4, {id}, "", nullptr, out, reply);
  return result != static_cast<int32_t>(0xe00002f0) /*kIOReturnNotFound*/ && (result || release(id));
}
bool in_ram(const Made& m) {
  uint64_t at;
  return m.id && ios::ram_pixels(m.id, reinterpret_cast<uint64_t>(m.pixels), 1, &at);
}

// A guest process: runs `body`, says so, and then waits to be killed, or ends by itself.
struct Process : Child { int32_t said = 0; };
Process start(const std::function<int32_t()>& body, bool exits = false) {
  Process c;
  static_cast<Child&>(c) = reserve_child(false);
  int ready[2];
  check(!pipe(ready), "pipe");
  ios::before_fork();
  c.host = ::fork();
  ios::after_fork(c.host == 0);
  check(c.host >= 0, "fork");
  if (!c.host) {
    alarm(60);
    shm::reset_after_fork();
    p::g_self = c.slot;
    ipc::become_task(c.task);
    ios::reset_after_fork();
    ios::finish_fork_cleanup();
    const int32_t said = body();
    check(write(ready[1], &said, sizeof said) == sizeof said, "child report");
    if (!exits) for (;;) pause();
    p::on_exit(0);
    _exit(0);
  }
  close(ready[1]);
  {
    shm::Hold h(p::g->lock);
    p::g->procs[c.slot].host_pid = c.host;
  }
  if (read(ready[0], &c.said, sizeof c.said) != sizeof c.said) c.said = -1;
  close(ready[0]);
  return c;
}
void reap(const Process& c, bool by_wait = false) {
  int status;
  if (!by_wait) {
    host_ended(c);
    p::poll_children();
  }
  check(wait_guest(c.pid, 0, &status).v0 == static_cast<uint64_t>(c.pid), "process collected");
}
void end(const Process& c, bool by_wait = false) {
  check(!::kill(c.host, SIGKILL), "SIGKILL");
  reap(c, by_wait);
}

constexpr int kRoom = 4;  // surfaces the RAM has room for

// Every end of a process gives the RAM of its surfaces to the next one, however many have ended.
void ended_processes() {
  for (int i = 0; i < 24; ++i) {
    const bool exits = i % 3 == 0;
    Process c = start([] {
      int32_t n = 0;
      for (int k = 0; k < kRoom; ++k) {
        const Made m = create();
        n += in_ram(m) && lookup(4, m.id).id == m.id;  // two references to each
      }
      return n;
    }, exits);
    check(c.said == kRoom, "the surfaces of the ended processes are out of the surface RAM");
    if (exits) reap(c, i % 2);
    else end(c, i % 2);
  }
  puts("ok exits and SIGKILLs return every reference");
}

void shared_surfaces() {
  // The living one looked it up; then the living one made it.
  Process c = start([] {
    const Made m = create();
    m.pixels[0] = 0x1234;
    return static_cast<int32_t>(m.id);
  });
  Made mine = lookup(4, c.said);
  check(mine.id, "lookup of another process's surface");
  end(c);
  Made next = create();
  check(exists(mine.id) && mine.pixels[0] == 0x1234 && next.pixels[0] == 0, "a surface outlives its creator");
  check(release(mine.id) && !exists(mine.id), "and ends with its last holder");
  mine = next;
  mine.pixels[0] = 0x5678;
  // More holders than are counted for one surface, each with several references.
  Process many[10];
  for (auto& other : many)
    other = start([&] { return static_cast<int32_t>(lookup(4, mine.id).id && lookup(4, mine.id).id); });
  for (auto& other : many) {
    check(other.said == 1, "lookups in ten processes");
    end(other);
    check(exists(mine.id) && mine.pixels[0] == 0x5678, "killed holders leave the owner's reference");
  }
  check(release(mine.id), "owner's release");
  puts("ok surfaces shared with a living process");
}

// A process in the task slot of one that ended keeps its own, whatever is said of the old one.
void reused_slot() {
  Process a = start([] { return static_cast<int32_t>(create().id); });
  end(a);
  Process b = start([] { return static_cast<int32_t>(create().id); });
  check(b.task == a.task && b.slot == a.slot, "the slots are used again");
  p::finish_cleanup(a.slot, a.task, a.pid);
  p::poll_children();
  check(!exists(a.said) && exists(b.said), "only the old process's surface is gone");
  end(b);
  check(!exists(b.said), "the new process's surface goes with it");
  puts("ok reused process and task slots");
}

void port_in_flight() {
  uint32_t bootstrap;
  check(!ipc::special_port_get(0, 4, &bootstrap), "receiving port");
  Process c = start([] {
    const Made m = create();
    std::vector<uint64_t> out;
    std::vector<uint8_t> none;
    uint32_t to;
    if (ios::method(35, {m.id}, "", nullptr, out, none) || ipc::special_port_get(ipc::current_task(), 4, &to)) return 0;
    // MACH_MSGH_BITS_COMPLEX with one port descriptor, MOVE_SEND.
    const struct { uint32_t bits, size, remote, local, voucher, id, count, name, pad; uint16_t pad2; uint8_t disposition, type; }
        msg{0x80000000u | 19, sizeof msg, to, 0, 0, 1, 1, static_cast<uint32_t>(out[0]), 0, 0, 17, 0};
    return ipc::kernel_send(to, 19, reinterpret_cast<const uint8_t*>(&msg), sizeof msg) == ipc::MACH_MSG_SUCCESS
               ? static_cast<int32_t>(m.id) : 0;
  });
  check(c.said > 0, "surface port sent");
  end(c);
  check(exists(c.said), "a port on its way keeps the surface of a dead sender");
  uint8_t got[256] = {};
  uint32_t size;
  check(ipc::receive_into(bootstrap, 2 /*MACH_RCV_MSG*/, reinterpret_cast<uint64_t>(got), sizeof got, &size) ==
            ipc::MACH_MSG_SUCCESS, "surface port received");
  uint32_t name;
  memcpy(&name, got + 28, 4);
  const Made m = lookup(34, name);
  check(m.id == static_cast<uint32_t>(c.said) && release(m.id) && exists(m.id), "lookup by the port");
  check(!ipc::port_deallocate(name) && !exists(m.id), "the port's end is the surface's");
  ipc::port_deallocate(bootstrap);
  puts("ok a port in flight");
}

// exec: what proc.cpp does with the surfaces as the address space goes, in a process that runs on.
void exec_image() {
  int32_t* ids = static_cast<int32_t*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  Process c = start([&] {
    ids[0] = static_cast<int32_t>(create().id);
    ids[1] = static_cast<int32_t>(create().id);
    lookup(4, ids[1]);
    ios::reset();
    return static_cast<int32_t>(create().id);
  });
  check(c.said > 0 && ids[0] && ids[1], "surfaces of both images");
  check(!exists(ids[0]) && !exists(ids[1]), "exec returns the old image's references");
  check(exists(c.said), "and not the new one's");
  end(c);
  check(!exists(c.said), "which go at its end");
  puts("ok exec");
}

void forked_child() {
  const Made m = create();
  Process c = start([&] { return static_cast<int32_t>(!release(m.id) && lookup(4, m.id).id == m.id); });
  check(c.said == 1, "a fork's child has none of its parent's references");
  end(c);
  check(exists(m.id), "nor takes one with it");
  check(release(m.id) && !exists(m.id), "the parent's was the last");
  puts("ok fork");
}

// The GPU's host may have a dead process's block, or its request for one, still before it.
void gpu_host() {
  uint64_t at, bytes;
  Process c = start([&] {
    const Made m = create();
    if (!ios::pages_for_gpu(m.id, reinterpret_cast<uint64_t>(m.pixels), idroid::vm::kPage, &at, &bytes)) return 0;
    ios::registration_done(m.id, 0);
    return static_cast<int32_t>(m.id);
  });
  check(c.said > 0, "a surface registered with the GPU's host");
  idroid::gpu::g_host_holds->store(c.said);
  end(c);
  check(!exists(c.said), "a registered surface goes with its process");
  Made m[kRoom];
  int room = 0;
  for (auto& s : m) room += in_ram(s = create());
  check(room == kRoom - 1, "its pages wait for the host");
  idroid::gpu::g_host_holds->store(0);
  for (auto& s : m) release(s.id);
  room = 0;
  for (auto& s : m) room += in_ram(s = create());
  check(room == kRoom, "and are given out after it");
  for (auto& s : m) release(s.id);

  c = start([&] {
    const Made s = create();
    return ios::pages_for_gpu(s.id, reinterpret_cast<uint64_t>(s.pixels), idroid::vm::kPage, &at, &bytes)
               ? static_cast<int32_t>(s.id) : 0;
  });
  end(c);
  check(c.said > 0 && exists(c.said), "pages named in an unanswered request are given to no one");

  // One that lets go too often while its request is out, and looks the surface up again.
  Made mine = create();
  c = start([&] {
    const Made s = lookup(4, mine.id);
    if (!ios::pages_for_gpu(s.id, reinterpret_cast<uint64_t>(s.pixels), idroid::vm::kPage, &at, &bytes)) return 0;
    release(s.id), release(s.id);
    const Made again = lookup(4, s.id);
    ios::registration_done(s.id, 0);
    return static_cast<int32_t>(again.id);
  });
  end(c);
  check(c.said == static_cast<int32_t>(mine.id) && exists(mine.id), "its end takes no reference of a living process's");
  check(release(mine.id) && !exists(mine.id), "whose own is the last");

  c = start([&] {
    const Made s = create();
    if (!ios::pages_for_gpu(s.id, reinterpret_cast<uint64_t>(s.pixels), idroid::vm::kPage, &at, &bytes)) return 0;
    ios::registration_done(s.id, 0);
    idroid::gpu::g_lock_waits = true;
    std::thread([s] {
      const uint64_t args[6] = {s.id, 0, 0};
      ios::trap(2, args);
    }).detach();
    while (!idroid::gpu::g_lock_waiting) usleep(100);
    return static_cast<int32_t>(s.id);
  });
  end(c);
  check(c.said > 0 && !exists(c.said), "a lock that waits for the GPU keeps nothing of a killed process's");

  // The app's video decoder writes on after the process that waits for it was killed.
  c = start([] {
    const Made s = create();
    return ios::keep(s.id) ? static_cast<int32_t>(s.id) : 0;
  });
  end(c);
  check(c.said > 0 && exists(c.said), "pages someone outside iOS may write are given to no one");
  ios::let_go(c.said);
  check(!exists(c.said), "until it is done");
  puts("ok the GPU host's holds and requests, and the video decoder's");
}

// The use count is the state page's word at 0x18, a category in each half. The kernel takes a
// process's uses back with its last reference to the surface.
struct Uses {
  // A second mapping of the page, which a fork's child keeps.
  explicit Uses(const Made& m)
      : word(static_cast<uint8_t*>(mremap(reinterpret_cast<uint8_t*>(m.pixels) - idroid::vm::kPage, 0,
                                          idroid::vm::kPage, MREMAP_MAYMOVE)) + 0x18) {}
  uint64_t operator()() const { return __atomic_load_n(reinterpret_cast<uint64_t*>(word), __ATOMIC_ACQUIRE); }
  uint8_t* word;
};
void use(uint32_t id, uint32_t category, bool more = true) {
  const uint64_t args[6] = {id, category};
  check(ios::trap(more ? 0 : 1, args) == 0, "use count call");
}

// SIGKILL at any instant of taking and returning references. At most what each thread was in the
// middle of stays behind, and a surface of the living process's never goes.
int g_kills = 200;
void random_kills() {
  const int rounds = g_kills;
  constexpr int kThreads = 3, kKept = 8, kShared = 4;
  Made shared[kShared];
  for (int i = 0; i < kShared; ++i) {
    shared[i] = create();
    shared[i].pixels[1] = 0xabc0 + i;
    use(shared[i].id, i % 2);
  }
  const uint32_t first = create().id;
  release(first);
  std::mt19937 random(27);
  for (int round = 0; round < rounds; ++round) {
    Process c = start([&] {
      for (int i = 0; i < kKept; ++i) create();
      for (int t = 0; t < kThreads; ++t)
        std::thread([&, t] {
          for (uint32_t n = t;; ++n) {
            // One use a thread at a time, for the bound below. The first thread has a surface of its
            // own, whose last reference takes the use along.
            const Made& s = shared[t ? n % (kShared - 1) : kShared - 1];
            const uint64_t args[6] = {s.id, 0, 0};
            ios::Props layout;
            void* base;
            lookup(4, s.id);
            use(s.id, n / kShared % 2);
            if (t) use(s.id, n / kShared % 2, false);
            ios::trap(2, args);
            ios::trap(3, args);
            const Made own = create();
            if (ios::hold(own.id, &layout, &base)) ios::unhold(own.id);
            release(s.id);
            release(own.id);
          }
        }).detach();
      return 1;
    });
    usleep(random() % 3000);
    end(c);
    for (int i = 0; i < kShared; ++i) {
      const Made again = lookup(4, shared[i].id);
      check(again.id && again.pixels[1] == 0xabc0u + i && release(again.id), "a living process's surface was taken");
    }
  }
  int left = 0, used = 0;
  for (int i = 0; i < kShared; ++i) {
    const uint64_t now = Uses(shared[i])() - (uint64_t{1} << (32 * (i % 2)));
    check(now >> 32 < 1u << 20 && static_cast<uint32_t>(now) < 1u << 20, "a living process's use was taken");
    used += static_cast<int>((now >> 32) + static_cast<uint32_t>(now));
  }
  const uint32_t last = create().id;
  for (uint32_t id = first; id < last; ++id) left += exists(id);
  release(last);
  printf("   %d kills, %u surfaces made, %d left behind, and %d uses\n", rounds, last - first, left, used);
  check(used <= rounds * kThreads, "only uses being counted are left behind");
  check(left <= rounds * kThreads, "only references being taken or returned are left behind");
  for (const Made& s : shared) check(release(s.id), "the shared surfaces are still the owner's");
  puts("ok kills at random moments");
}

void use_counts(bool ram) {
  constexpr uint64_t kFirst = 1, kSecond = uint64_t{1} << 32;
  if (!ram) idroid::gpu::g_ram_bytes = 0;  // as without the GPU's host: a file each
  const Made m = create();
  check(m.id && in_ram(m) == ram, "surface for use counts");
  const Uses uses(m);
  use(m.id, 1);
  check(uses() == kSecond, "a use of the second category is not one of the first");
  use(m.id, 1, false);
  check(uses() == 0, "and goes from the one it was of");
  use(m.id, 0);
  // A player killed with a frame on the screen, or one that ends by itself.
  for (int i = 0; i < 6; ++i) {
    Process c = start([&] {
      const bool found = lookup(4, m.id).id && lookup(4, m.id).id;
      use(m.id, 0), use(m.id, 0), use(m.id, 1);
      return static_cast<int32_t>(found);
    }, i % 3 == 0);
    check(c.said == 1 && (i % 3 == 0 || uses() == 3 * kFirst + kSecond), "uses in another process");
    if (i % 3) end(c, i % 2);
    else reap(c, i % 2);
    check(uses() == kFirst, "an ended process uses no surface, and the living one still does");
  }
  // The last holder's end too: a process that looks the surface up just then finds no use of its.
  Process c = start([&] {
    const uint32_t id = create().id;
    use(id, 0);
    return static_cast<int32_t>(id);
  });
  const Made theirs = lookup(4, c.said);
  const Uses last(theirs);
  check(last() == kFirst && release(theirs.id), "a use of the only holder's");
  end(c);
  check(last() == 0 && !exists(theirs.id), "ends with it");
  c = start([&] {
    lookup(4, m.id), lookup(4, m.id);
    use(m.id, 0), use(m.id, 1);
    release(m.id);
    if (uses() != 2 * kFirst + kSecond) return 1;
    release(m.id);
    if (uses() != kFirst) return 2;
    lookup(4, m.id);
    use(m.id, 1);
    ios::reset();
    return uses() == kFirst ? 3 : 4;
  });
  check(c.said != 1, "uses last while there is a reference");
  check(c.said != 2, "a process's last reference takes its uses along");
  check(c.said == 3, "and so does exec");
  end(c);
  if (ram) {  // A request to the GPU's host keeps the mapping after the last reference.
    c = start([&] {
      const Made s = lookup(4, m.id);
      uint64_t at, bytes;
      if (!ios::pages_for_gpu(s.id, reinterpret_cast<uint64_t>(s.pixels), idroid::vm::kPage, &at, &bytes)) return 0;
      release(s.id);
      const uint64_t args[6] = {s.id, 0};
      ios::trap(1, args);
      ios::registration_done(s.id, 0);
      return 1;
    });
    end(c);
    check(c.said == 1 && uses() == kFirst, "a process that let go of it takes no use of another's");
  }
  use(m.id, 0, false);
  use(m.id, 0, false);
  check(uses() == 0 && release(m.id) && !exists(m.id), "no use is left, nor the surface");
  const Made next = create();
  check(Uses(next)() == 0 && release(next.id), "nor in the next surface");
  puts(ram ? "ok use counts in the surface RAM" : "ok use counts in files");
}

// A thread uses a surface while another lets go of it, which unmaps it, looks another one up, which
// gets that address, and then the first again. A signal stops the first thread anywhere in its call.
std::atomic<int> g_stops, g_goes, g_ends;  // how often it was stopped, let go on, and went on
void stop_here(int) {
  const int n = ++g_stops;
  timespec from, now;
  clock_gettime(CLOCK_MONOTONIC, &from);
  do {  // (not for good: it may have a lock that the other thread waits for)
    clock_gettime(CLOCK_MONOTONIC, &now);
  } while (g_goes < n && (now.tv_sec - from.tv_sec) * 1000000000ll + now.tv_nsec - from.tv_nsec < 3000000);
  ++g_ends;
}
void reused_mapping() {
  const Made one = create(), two = create();
  use(one.id, 0), use(two.id, 0);
  const Uses of_one(one), of_two(two);
  int* rounds = static_cast<int*>(
      mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  check(rounds != MAP_FAILED, "shared page");
  Process c = start([&] {
    signal(SIGUSR1, stop_here);
    std::atomic<bool> stop{false};
    std::thread user([&] {
      const uint64_t args[6] = {one.id, 0};
      while (!stop) ios::trap(0, args);
    });
    int32_t right = 1;
    for (; *rounds < 1500 && right == 1; ++*rounds) {
      lookup(4, one.id);
      pthread_kill(user.native_handle(), SIGUSR1);
      while (g_stops <= *rounds) sched_yield();
      release(one.id), lookup(4, two.id), lookup(4, one.id);
      ++g_goes;
      while (g_ends <= *rounds) sched_yield();
      release(two.id), release(one.id);
      if (of_one() != 1 || of_two() != 1) right = 2;
    }
    stop = true;
    user.join();
    return right;
  });
  printf("   %d rounds, uses %llu and %llu\n", *rounds, static_cast<unsigned long long>(of_one()),
         static_cast<unsigned long long>(of_two()));
  check(c.said != -1, "a use count call wrote to memory that was unmapped");
  check(c.said == 1, "a use was counted for another surface than it was recorded for");
  end(c);
  check(of_one() == 1 && of_two() == 1, "the living process's uses are left");
  munmap(rounds, 4096);
  puts("ok a use while another thread lets go of the surface");
}

// A process that came when eight others held the surface is not counted. Once one of them has ended
// it can have a counted reference beside the first: that one's end takes no use of its along.
enum class Crowded { Undone, Killed, LetGo };
void crowded_uses(Crowded how) {
  const Made m = create();
  const Uses uses(m);
  use(m.id, 0);
  auto* step = static_cast<std::atomic<int>*>(
      mmap(nullptr, sizeof(std::atomic<int>), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  check(step != MAP_FAILED, "shared page");
  auto until = [&](int n) {
    while (step->load() < n) usleep(1000);
  };
  Process others[7];
  for (auto& other : others) other = start([&] { return static_cast<int32_t>(lookup(4, m.id).id); });
  Process last = start([&] {
    lookup(4, m.id);
    std::thread([&, step] {  // goes on once the process has said it is ready
      until(1);
      lookup(4, m.id), use(m.id, 0), use(m.id, 0), release(m.id);
      if (how == Crowded::LetGo) release(m.id);
      *step = 2;
      until(3);
      use(m.id, 0, false), lookup(4, m.id), release(m.id), use(m.id, 0, false);
      *step = 4;
    }).detach();
    return 1;
  });
  end(others[0]);
  *step = 1;
  until(2);
  check(uses() > 1, "uses last while the process has a reference that is not counted");
  if (how == Crowded::Killed) {
    end(last);
    check(uses() == 1, "a killed process's recorded uses go, though its counted reference went before");
    for (int i = 1; i < 7; ++i) end(others[i]);
    check(uses() == 1 && exists(m.id), "and nobody else's");
  } else if (how == Crowded::LetGo) {
    // The surface goes before that process does, and another gets its slot in the table.
    for (int i = 1; i < 7; ++i) end(others[i]);
    check(release(m.id) && !exists(m.id), "the surface ends with its last holder");
    const Made next = create();
    const Uses of_next(next);
    for (int i = 0; i < 3; ++i) use(next.id, 0);
    end(last);
    check(of_next() == 3 && exists(next.id), "uses of a surface that is gone are not the next one's");
    check(release(next.id) && !exists(next.id), "nor is a reference left on it");
  } else {
    *step = 3;
    until(4);
    check(uses() == 1, "and are taken back by the process that added them, and no other's");
    Process late = start([&] { return lookup(4, m.id), use(m.id, 0), use(m.id, 0), 1; });
    check(uses() == 3, "uses of one that comes then");
    end(late);
    check(uses() == 1, "which has the place of the uses that are gone, and is counted");
    for (int i = 1; i < 7; ++i) end(others[i]);
    end(last);
  }
  munmap(step, sizeof *step);
}

// Each test has a system of its own, with a process table, an arena and a surface RAM.
int run(void (*test)()) {
  const pid_t pid = ::fork();
  if (!pid) {
    alarm(100);
    shm::init(); p::init_first(1); ipc::init(1);
    const uint32_t name = ipc::port_allocate(1);
    check(name && !ipc::port_insert_right(name, name, 20) && !ipc::special_port_set(0, 4, name), "bootstrap port");
    ios::init();
    idroid::gpu::g_host_holds = shm::make<std::atomic<uint32_t>>();
    idroid::gpu::g_ram = static_cast<int>(syscall(SYS_memfd_create, "surface-ram", 0));
    idroid::gpu::g_ram_bytes = kRoom * kBytes;
    check(!ftruncate(idroid::gpu::g_ram, static_cast<off_t>(idroid::gpu::g_ram_bytes)), "surface RAM");
    test();
    _exit(0);
  }
  int status = -1;
  waitpid(pid, &status, 0);
  return status;
}
}  // namespace

int main(int argc, char** argv) {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  idroid::log_init();
  const char* tmp = getenv("TMPDIR");
  snprintf(idroid::path::g_dir, sizeof idroid::path::g_dir, "%s/surfaceexittest.%d",
           tmp ? tmp : access("/data/local/tmp", W_OK) ? "/tmp" : "/data/local/tmp", getpid());
  if (argc > 2) g_kills = atoi(argv[2]);
  const struct { const char* name; void (*run)(); } tests[] = {
      {"ended", ended_processes}, {"shared", shared_surfaces}, {"slot", reused_slot}, {"port", port_in_flight},
      {"exec", exec_image}, {"fork", forked_child}, {"gpu", gpu_host}, {"random", random_kills},
      {"uses", [] { use_counts(true); }}, {"usesfile", [] { use_counts(false); }},
      {"mapping", reused_mapping},
      {"crowded", [] {
        crowded_uses(Crowded::Undone), crowded_uses(Crowded::Killed), crowded_uses(Crowded::LetGo);
        puts("ok uses of more processes than are counted");
      }}};
  int failed = 0;
  for (const auto& t : tests) {
    if (argc > 1 && strcmp(argv[1], t.name)) continue;
    check(!mkdir(idroid::path::g_dir, 0700), "directory for surfaces");
    if (run(t.run)) printf("FAIL %s\n", t.name), ++failed;
    std::error_code ignored;
    std::filesystem::remove_all(idroid::path::g_dir, ignored);
  }
  puts(failed ? "failed" : "done");
  return failed != 0;
}
