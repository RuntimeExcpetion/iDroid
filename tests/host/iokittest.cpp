// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of IOKit's registry and property tables (kernel/iokit.cpp): a registry made
// from a small tree answers the registry MIG routines as XNU's IOUserClient does.
//   scripts/test-host.sh
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../../kernel/acm_password.h"
#include "../../kernel/aks.h"
#include "../../kernel/battery.h"
#include "../../kernel/carplay_touch.h"
#include "../../kernel/commpage.h"
#include "../../kernel/gpu.h"
#include "../../kernel/hostlink.h"
#include "../../kernel/identity.h"
#include "../../kernel/device_id.h"
#include "../../kernel/iokit.h"
#include "../../kernel/iokit_package.h"
#include "../../kernel/ipc.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/log.h"
#include "../../kernel/mig.h"
#include "../../kernel/open_guard.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/scaler.h"
#include "../../kernel/shm.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"
#include "admin_record.h"

// Objects made and not yet deleted.
static std::atomic<long> g_live_objects;
void* operator new(size_t size) {
  void* p = malloc(size ? size : 1);
  if (!p) abort();
  ++g_live_objects;
  return p;
}
void operator delete(void* p) noexcept {
  if (p) --g_live_objects;
  free(p);
}
void operator delete(void* p, size_t) noexcept { operator delete(p); }

// The rest of the kernel is not part of this unit: the host hooks iokit.cpp links against
// are stubbed here; the shared arena and its lock are the real ones (kernel/shm.cpp), and
// so is path resolution (kernel/path.cpp), which finds the registry.
namespace idroid {

char g_exe_path[1024] = {};

// No thread starts unless a test asks for them: the last body asked for is kept, for a test to
// run it itself.
static int g_thread_spawns = 0;
static bool g_run_host_threads = false;
static void* (*g_thread_body)(void*) = nullptr;
int create_host_thread(pthread_t* thread, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  ++g_thread_spawns;
  g_thread_body = fn;
  if (g_run_host_threads) return pthread_create(thread, attr, fn, arg);
  // Give the caller a thread it can detach, but leave swaps queued for inspection: a test runs
  // the body itself where it wants it run.
  return pthread_create(thread, attr, [](void*) -> void* { return nullptr; }, nullptr);
}

namespace vm {
int map_anon(uint64_t* addr, uint64_t size, uint64_t, uint32_t, int) {
  static uint32_t queues[16][0x10000 / sizeof(uint32_t)];
  static unsigned used;
  static uint32_t frame_info_queue[0x4000 / sizeof(uint32_t)];
  if (size == sizeof frame_info_queue) {
    *addr = reinterpret_cast<uint64_t>(frame_info_queue);
    return 0;
  }
  if (size != sizeof queues[0] || used == 16) return 1;
  *addr = reinterpret_cast<uint64_t>(queues[used++]);
  return 0;
}
int deallocate(uint64_t, uint64_t) { return 0; }
}  // namespace vm

namespace trap {
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (!vm::range_in_guest(src, n)) return false;
  iovec local{dst, n}, remote{reinterpret_cast<void*>(src), n};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (!vm::range_in_guest(dst, n)) return false;
  iovec local{const_cast<void*>(src), n}, remote{reinterpret_cast<void*>(dst), n};
  return process_vm_writev(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n);
}
}  // namespace trap

static bool g_test_mac = false;
static bool g_test_vision = false;
static bool g_test_tv = false;
static bool g_test_homeview = false;

static identity::Identity g_test_identity;
static bool g_test_model_overridden = false;

namespace identity {
unsigned display_scale() { return 2; }
bool mac() { return g_test_mac; }
bool vision() { return g_test_vision; }
bool homeview() { return g_test_homeview; }
bool tv() { return g_test_tv || homeview(); }
bool phone() { return !g_test_mac && !tv(); }
bool ios() { return !g_test_mac && !tv(); }
bool model_overridden() { return g_test_model_overridden; }
const Identity& get() { return g_test_identity; }
}  // namespace identity

namespace proc {
Transfers& transfers() {
  static Transfers t{};
  return t;
}
bool g_packages_enabled = true;  // the packages' IOKit services are published
int32_t self_pid() { return 4242; }
}  // namespace proc

namespace commpage {
static int time_reads;
// The guest's mach time: `now`, or the host's clock in its ticks where a test has times of
// that clock made mach times.
static uint64_t now;
static bool follows_clock;
uint64_t absolute_time() {
  ++time_reads;
  if (!follows_clock) return now;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec)) * kTimebaseDenom /
         kTimebaseNumer;
}
}  // namespace commpage

static constexpr uint32_t kSwapSurfBase = 100;
static constexpr size_t kSwapSurfCount = 128;
static constexpr uint32_t kInvalidXr10AlphaSurf = kSwapSurfBase + kSwapSurfCount - 4;
static constexpr uint32_t kInvalidTwoPlaneSurf = kSwapSurfBase + kSwapSurfCount - 3;
static constexpr uint32_t kXr10Surf = kSwapSurfBase + kSwapSurfCount - 2;
static constexpr uint32_t kInvalidLayoutSurf = kSwapSurfBase + kSwapSurfCount - 1;
static std::atomic<int> g_swap_surf_holds[kSwapSurfCount];
static std::mutex g_swap_test_lock;
static std::condition_variable g_swap_test_cv;
static pthread_t g_swap_main_tid;
static bool g_swap_track_presents = false;
static std::vector<uint32_t> g_swap_presented;
static std::vector<std::pair<uint64_t, uint64_t>> g_swap_signaled;
static uint32_t g_swap_block_on_surface = 0;
static bool g_swap_blocked = false;
static bool g_swap_release = false;
static bool (*g_swap_wait_hook)(uint64_t name, uint64_t value, uint32_t timeout_ms) = nullptr;
static bool (*g_present_surface_hook)(uint32_t surface, bool* copied) = nullptr;
static bool (*g_present_hidden_hook)(uint32_t surface, bool* copied, bool* hidden, bool pace_hidden) = nullptr;
static gpulink::SwapResult (*g_swap_surface_hook)(uint32_t surface, bool* hidden) = nullptr;

namespace gpu {
bool available = false, excluded = false, hosted = false;
uint32_t test_vendor_id = 0, test_device_id = 0;
static std::vector<Shown> shown_swaps;  // what the host's screen has shown, told once
bool present() { return available; }
bool pci_ids(uint32_t* vendor_id, uint32_t* device_id) {
  if (!available || !test_vendor_id) return false;
  if (vendor_id) *vendor_id = test_vendor_id;
  if (device_id) *device_id = test_device_id;
  return true;
}
bool has_host() { return hosted; }
bool kept_from(const char* name) { return excluded && !strcmp(name, "cameracaptured"); }
bool kept_from_here() { return excluded; }
int32_t open(uint32_t) { return 0; }
void close(uint32_t) {}
// Echo the first and last scalar and a short, unaligned structure. Deliberately
// leave the middle words untouched to check zero initialization in the reply.
int32_t method(uint32_t, uint32_t, std::span<const uint64_t> in, const std::string&, uint64_t room,
               std::span<uint64_t> out, std::vector<uint8_t>& bytes) {
  if (in.size() > gpulink::kScalars) return -1;
  if (!in.empty() && !out.empty()) {
    out.front() = in.front();
    out.back() = in.back();
  }
  if (room >= 3) bytes = {1, 2, 3};
  return 0;
}
static uint32_t last_trap_type = 0, last_trap_index = 0;
int32_t trap(uint32_t type, uint32_t index, const uint64_t*) {
  last_trap_type = type;
  last_trap_index = index;
  if ((type & 0xffff) == 1 && index == 13) return 0;
  return static_cast<int32_t>(0xE00002C7);
}
uint64_t event_port_open() { return 0; }
int32_t event_method(uint64_t name, uint32_t, std::span<const uint64_t> in, std::span<uint64_t> out) {
  if (in.size() != 3 || out.size() != 2) return -1;
  out[0] = name;
  out[1] = in[2];
  return 0;
}
bool event_wait(uint64_t name, uint64_t value, uint32_t timeout_ms) {
  if (g_swap_wait_hook) return g_swap_wait_hook(name, value, timeout_ms);
  return true;
}
void event_signal(uint64_t name, uint64_t value) {
  if (!g_swap_track_presents) return;
  {
    std::lock_guard<std::mutex> lock(g_swap_test_lock);
    g_swap_signaled.emplace_back(name, value);
  }
  g_swap_test_cv.notify_all();
}
gpulink::SwapResult swap_surface(uint32_t surface, uint64_t, uint64_t, uint64_t, uint64_t, uint32_t, uint64_t,
                                 uint64_t, uint32_t, uint64_t, bool* hidden) {
  if (hidden) *hidden = false;
  if (g_swap_surface_hook) return g_swap_surface_hook(surface, hidden);
  return gpulink::SwapResult::Separate;
}
bool present_surface(uint32_t surface, bool* copied, uint64_t, uint64_t, uint32_t, uint64_t, bool* hidden,
                     bool pace_hidden) {
  if (hidden) *hidden = false;
  if (g_present_hidden_hook) return g_present_hidden_hook(surface, copied, hidden, pace_hidden);
  if (g_present_surface_hook) return g_present_surface_hook(surface, copied);
  return false;
}
// The swaps shown, then a host with no display: the thread that carries them ends.
int shown(int*, Shown* out, int max, uint32_t, unsigned) {
  if (shown_swaps.empty()) return -2;
  int n = 0;
  for (; n < max && !shown_swaps.empty(); ++n) {
    out[n] = shown_swaps.front();
    shown_swaps.erase(shown_swaps.begin());
  }
  return n;
}
bool frame_thread(bool, bool) { return false; }
std::mutex g_color_stub_lock;
int color_matrix_calls = 0;
uint64_t last_color_gen = 0;
float last_color_matrix[9] = {};
std::vector<std::pair<uint64_t, float>> color_gen_history;
bool color_matrix(const float m[9], uint64_t generation) {
  std::lock_guard<std::mutex> hold(g_color_stub_lock);
  ++color_matrix_calls;
  last_color_gen = generation;
  memcpy(last_color_matrix, m, sizeof last_color_matrix);
  color_gen_history.emplace_back(generation, m[8]);
  return true;
}
}  // namespace gpu

static int g_changed_calls = 0;       // the panel link's own pictures
static int g_host_changed_calls = 0;  // changed(true)

static struct {
  int img_calls = 0;
  uint32_t img_w = 0, img_h = 0;
  uint8_t img_px0[4] = {};
  int pos_calls = 0;
  int32_t x = 0, y = 0;
  uint32_t w = 0, h = 0, pw = 0, ph = 0;
  bool visible = false;
} g_cursor_rec;

namespace hostlink {
int g_refresh_hz = 60;
static InputSink deliver_input;
DeviceInfo boot_keyboards[kKeyboards], boot_mice[kMice], boot_gamepads[kGamepads];
void keyboard_leds(unsigned, int, uint32_t) {}
void gamepad_owner(unsigned, int, uint32_t) {}
void gamepad_color(unsigned, uint32_t) {}
void gamepad_motion(unsigned, bool) {}
void gamepad_motor(unsigned, uint32_t) {}
void player_light(unsigned, uint32_t, uint32_t) {}
void start() {}
void set_input_sink(InputSink sink) { deliver_input = sink; }
static int g_hostlink_power_calls = 0;
static bool g_hostlink_last_power = true;
void power(bool on) {
  ++g_hostlink_power_calls;
  g_hostlink_last_power = on;
}
void brightness(uint32_t) {}
static int g_hostlink_color_calls = 0;
static float g_hostlink_last_color[9] = {};
static std::vector<float> g_hostlink_color_b_history;
void color_matrix(const float m[9]) {
  ++g_hostlink_color_calls;
  memcpy(g_hostlink_last_color, m, sizeof g_hostlink_last_color);
  g_hostlink_color_b_history.push_back(m[8]);
}
static uint32_t g_sensor_rates[hostlink::kSensors + 1] = {};
static bool g_sensor_rate_seen[hostlink::kSensors + 1] = {};
void sensor_interval(Sensor s, uint32_t us) {
  const auto idx = static_cast<unsigned>(s);
  if (idx <= kSensors) {
    g_sensor_rates[idx] = us;
    g_sensor_rate_seen[idx] = true;
  }
}
bool sensor_interval_of(Sensor s, uint32_t* out_us) {
  const auto idx = static_cast<unsigned>(s);
  if (idx == 0 || idx > kSensors || !g_sensor_rate_seen[idx]) return false;
  if (out_us) *out_us = g_sensor_rates[idx];
  return true;
}
static bool (*g_front_lock)(Picture*) = nullptr;
static void (*g_front_unlock)() = nullptr;
void set_scanout(bool (*lock)(Picture*), void (*unlock)()) {
  g_front_lock = lock;
  g_front_unlock = unlock;
}
void share_scanout(bool (*lock)(Picture*), void (*unlock)()) { set_scanout(lock, unlock); }
static void (*g_changed_hook)() = nullptr;
void changed(bool shown_by_host) {
  // The GPU host's picture, or that the link's clients dropped its last one for that: no picture of the link's.
  if (shown_by_host) {
    ++g_host_changed_calls;
    return;
  }
  ++g_changed_calls;
  if (g_changed_hook) g_changed_hook();
}
void cursor_image(uint32_t w, uint32_t h, const uint8_t* rgba) {
  ++g_cursor_rec.img_calls;
  g_cursor_rec.img_w = w;
  g_cursor_rec.img_h = h;
  if (rgba) memcpy(g_cursor_rec.img_px0, rgba, 4);
}
void cursor_pos(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t pw, uint32_t ph, bool vis) {
  ++g_cursor_rec.pos_calls;
  g_cursor_rec.x = x;
  g_cursor_rec.y = y;
  g_cursor_rec.w = w;
  g_cursor_rec.h = h;
  g_cursor_rec.pw = pw;
  g_cursor_rec.ph = ph;
  g_cursor_rec.visible = vis;
}
}  // namespace hostlink

namespace battery {
bool g_enabled = false;
int g_interest_calls = 0;
bool enabled() { return g_enabled; }
bool current(Report*, int64_t*) { return false; }
uint64_t add_interest(uint32_t, const uint64_t[8], uint64_t) {
  ++g_interest_calls;
  return 0xBEEF;
}
}  // namespace battery

namespace wifi {
bool enabled() { return false; }
}  // namespace wifi

static uint8_t g_fake_cursor_bgra[128 * 128 * 4];
static uint32_t g_fake_cursor_format = 0x42475241u;  // 'BGRA'
static uint32_t g_fake_cursor_width = 128;
static uint8_t g_fake_desktop_bgra[64 * 64 * 4];
static uint8_t g_fake_desktop_xr10[64 * 64 * 5];

namespace iosurface {
uint64_t event_name(uint32_t id) { return id == 18 ? 8 : 0; }
static int desktop_refs = 0;
static bool fail_next_desktop_hold = false;
static std::vector<uint8_t> g_reply{0x11, 0x22, 0x33, 0x44};
bool hold(uint32_t id, Props* out, void** base) {
  if (!out || !base) return false;
  if (id == 9) {
    *out = Props{};
    out->width = g_fake_cursor_width;
    out->height = 128;
    out->bytes_per_row = 128 * 4;
    out->bytes_per_element = 4;
    out->element_width = 1;
    out->element_height = 1;
    out->alloc_size = sizeof g_fake_cursor_bgra;
    out->pixel_format = g_fake_cursor_format;
    *base = g_fake_cursor_bgra;
    return true;
  }
  if (id == 7) {
    if (std::exchange(fail_next_desktop_hold, false)) return false;
    ++desktop_refs;
    *out = Props{};
    out->width = 64;
    out->height = 64;
    out->bytes_per_row = 64 * 4;
    out->bytes_per_element = 4;
    out->element_width = 1;
    out->element_height = 1;
    out->alloc_size = sizeof g_fake_desktop_bgra;
    out->pixel_format = 0x42475241u;  // 'BGRA'
    *base = g_fake_desktop_bgra;
    return true;
  }
  if (id >= kSwapSurfBase && id < kSwapSurfBase + kSwapSurfCount) {
    *out = Props{};
    out->width = 64;
    out->height = 64;
    out->bytes_per_row = 64 * 4;
    out->bytes_per_element = 4;
    out->element_width = 1;
    out->element_height = 1;
    out->alloc_size = sizeof g_fake_desktop_bgra;
    out->pixel_format = 0x42475241u;  // 'BGRA'
    *base = g_fake_desktop_bgra;
    if (id == kInvalidLayoutSurf) {
      out->plane_count = 2;  // rejected by valid_picture_layout
    } else if (id == kXr10Surf || id == kInvalidTwoPlaneSurf || id == kInvalidXr10AlphaSurf) {
      out->pixel_format = (id == kInvalidTwoPlaneSurf) ? 0x42475241u : 0x62336138u;  // 'BGRA' vs 'b3a8'
      out->plane_count = 2;
      out->alloc_size = sizeof g_fake_desktop_xr10;
      out->planes[0] = {64, 64, 0, 64 * 4, 64 * 64 * 4, 4, 1, 1};
      out->planes[1] = {64, 64, 64 * 64 * 4, 64, 64 * 64,
                        static_cast<uint16_t>(id == kInvalidXr10AlphaSurf ? 2 : 1), 1, 1};
      *base = g_fake_desktop_xr10;
    }
    g_swap_surf_holds[id - kSwapSurfBase].fetch_add(1, std::memory_order_acq_rel);
    const bool invalid_surf =
        id == kInvalidLayoutSurf || id == kInvalidTwoPlaneSurf || id == kInvalidXr10AlphaSurf;
    if (!invalid_surf && g_swap_track_presents && !pthread_equal(pthread_self(), g_swap_main_tid)) {
      std::lock_guard<std::mutex> lock(g_swap_test_lock);
      g_swap_presented.push_back(id);
      g_swap_test_cv.notify_all();
    }
    return true;
  }
  return false;
}
void unhold(uint32_t id) {
  if (id == 7) {
    --desktop_refs;
    return;
  }
  if (id >= kSwapSurfBase && id < kSwapSurfBase + kSwapSurfCount) {
    g_swap_surf_holds[id - kSwapSurfBase].fetch_sub(1, std::memory_order_acq_rel);
    std::lock_guard<std::mutex> lock(g_swap_test_lock);
    g_swap_test_cv.notify_all();
  }
}
void cpu_reads(uint32_t) {}
void cpu_writes(uint32_t) {}
static int g_surface_create_calls = 0;
static Props g_last_surface_props{};
int32_t method(uint32_t selector, const std::vector<uint64_t>&, const std::string&, const Props* props,
               std::vector<uint64_t>&, std::vector<uint8_t>& bytes) {
  if (selector == 0 && props) {
    ++g_surface_create_calls;
    g_last_surface_props = *props;
    return 0;
  }
  if (selector == 10) {
    bytes = g_reply;
    return 0;
  }
  return -1;
}
uint64_t trap(uint32_t, const uint64_t*) { return 0; }
}  // namespace iosurface

namespace scaler {
static int transfers;
int32_t method(uint32_t, const std::string&) { ++transfers; return 0; }
bool knows(const iosurface::Props&) { return false; }
void copy(const iosurface::Props&, const uint8_t*, Rect, const iosurface::Props&, uint8_t*, Box, uint32_t, bool) {}
}  // namespace scaler

namespace ipc {
uint64_t io_interest_create(uint32_t, uint64_t) { abort(); }
uint64_t io_matching_create(uint32_t, uint32_t) { abort(); }
bool io_interest_alive(uint64_t) { abort(); }
bool io_interest_notify(uint64_t, uint32_t, const void*, uint32_t) { abort(); }
mig::Kobj kobject_of(uint32_t name, uint64_t* data) {
  if (name >= 0x2000 && name < 0x2100) {
    if (data) *data = name - 0x2000;
    return mig::Kobj::kIoConnect;
  }
  if (name >= 0x3000 && name < 0x3100) {
    if (data) *data = gpu::kEventPortTag | (name - 0x3000);
    return mig::Kobj::kIoConnect;
  }
  if (name == 0x3212) {
    if (data) *data = 18;
    return mig::Kobj::kIoSurface;
  }
  if (name >= 0x4000) {
    if (data) *data = name - 0x4000;
    return mig::Kobj::kIoObject;
  }
  return mig::Kobj::kNone;
}
uint32_t kobject_port(mig::Kobj, uint64_t data) { return 0x4000 + static_cast<uint32_t>(data); }
thread_local uint64_t g_last_io_object;  // a port name keeps no generation: what it was made for
uint32_t io_object_port(uint64_t node) {
  g_last_io_object = node;
  return 0x4000 + node;
}
uint64_t kernel_send(uint32_t, uint32_t, const uint8_t*, uint32_t, uint64_t) { return 0; }
}  // namespace ipc

}  // namespace idroid

using namespace idroid;

// ---- a small OSSerializeBinary writer, for the registry file ------------------------------
// The format kernel/iokit.cpp reads (tools/fwprep/registry.go writes it): a 0xd3
// signature, then objects whose tag word is the type, the length and, on the last object
// of a collection, the end bit. A number's payload is always 8 bytes (XNU's
// OSSerializeBinary), a symbol's length counts its NUL, and payloads pad to 4.

struct Val {
  enum Kind { kStr, kNum, kBool, kData, kDict, kArr } kind = kStr;
  std::string s;
  uint64_t n = 0;
  uint32_t bits = 64;
  bool b = false;
  std::vector<std::pair<std::string, Val>> dict;
  std::vector<Val> arr;
  Val() = default;
  explicit Val(const char* x) : kind(kStr), s(x) {}
  Val(std::string x) : kind(kStr), s(std::move(x)) {}
  Val(uint64_t x) : kind(kNum), n(x) {}
  Val(int x) : kind(kNum), n(static_cast<uint64_t>(x)) {}
  Val(bool x) : kind(kBool), b(x) {}
  static Val f64(double d) {
    Val v;
    v.kind = kNum;
    v.bits = 63;
    memcpy(&v.n, &d, 8);
    return v;
  }
  static Val f32(float f) {
    Val v = f64(f);
    v.bits = 31;
    return v;
  }
  static Val data(std::string x) { Val v; v.kind = kData; v.s = std::move(x); return v; }
  static Val dictOf(std::vector<std::pair<std::string, Val>> x) { Val v; v.kind = kDict; v.dict = std::move(x); return v; }
  static Val arrOf(std::vector<Val> x) { Val v; v.kind = kArr; v.arr = std::move(x); return v; }
};

static void put32(std::string& o, uint32_t w) { o.append(reinterpret_cast<const char*>(&w), 4); }
static void put64(std::string& o, uint64_t w) { o.append(reinterpret_cast<const char*>(&w), 8); }
static void putBytes(std::string& o, const char* p, size_t n) {
  o.append(p, n);
  while (o.size() & 3) o.push_back(0);
}

static void encode(const Val& v, bool last, std::string& o) {
  const uint32_t end = last ? 0x80000000u : 0;
  switch (v.kind) {
    case Val::kStr:
      put32(o, 0x09000000u | end | static_cast<uint32_t>(v.s.size()));
      putBytes(o, v.s.data(), v.s.size());
      break;
    case Val::kData:
      put32(o, 0x0a000000u | end | static_cast<uint32_t>(v.s.size()));
      putBytes(o, v.s.data(), v.s.size());
      break;
    case Val::kNum:
      put32(o, 0x04000000u | end | v.bits);
      o.append(reinterpret_cast<const char*>(&v.n), 8);
      break;
    case Val::kBool:
      put32(o, 0x0b000000u | end | (v.b ? 1u : 0u));
      break;
    case Val::kDict:
      // The last value of a collection carries the end bit, and so does a collection
      // that is itself the last object of its parent (XNU OSSerializeBinary).
      put32(o, 0x01000000u | end | static_cast<uint32_t>(v.dict.size()));
      for (size_t i = 0; i < v.dict.size(); ++i) {
        put32(o, 0x08000000u | static_cast<uint32_t>(v.dict[i].first.size() + 1));
        putBytes(o, v.dict[i].first.c_str(), v.dict[i].first.size() + 1);
        encode(v.dict[i].second, i + 1 == v.dict.size(), o);
      }
      break;
    case Val::kArr:
      put32(o, 0x02000000u | end | static_cast<uint32_t>(v.arr.size()));
      for (size_t i = 0; i < v.arr.size(); ++i) encode(v.arr[i], i + 1 == v.arr.size(), o);
      break;
  }
}

// ---- requests -----------------------------------------------------------------------------

static void putCStr(std::string& o, const char* x) {
  put32(o, 0);
  put32(o, static_cast<uint32_t>(strlen(x) + 1));
  o.append(x, strlen(x) + 1);
  while (o.size() & 3) o.push_back(0);
}

static int32_t ask(uint32_t id, uint32_t kobj_data, const std::string& data, std::string* payload = nullptr,
                   mig::Kobj kind = mig::Kobj::kIoObject, std::vector<uint32_t>* ports = nullptr,
                   std::string* ool = nullptr) {
  mig::Request rq{};
  rq.id = id;
  rq.kobj_data = kobj_data;
  rq.data = reinterpret_cast<const uint8_t*>(data.data());
  rq.data_size = static_cast<uint32_t>(data.size());
  rq.body = rq.data;
  rq.size = 24 + rq.data_size;
  mig::ReplySpec out;
  if (!iokit::serve(kind, rq, out)) return 0x7fffffff;
  if (payload) payload->assign(out.payload.begin(), out.payload.end());
  if (ports) *ports = out.ports;
  if (ool) {
    if (out.has_ool && out.ool && out.ool_len)
      ool->assign(reinterpret_cast<const char*>(out.ool), out.ool_len);
    else
      ool->clear();
  }
  return out.ret;
}

static std::string cstrFrom(const std::string& payload) {
  if (payload.size() < 8) return {};
  uint32_t n = 0;
  memcpy(&n, payload.data() + 4, 4);
  if (8 + n > payload.size()) return {};
  std::string s = payload.substr(8, n);
  while (!s.empty() && s.back() == 0) s.pop_back();
  return s;
}

static std::string inbandFrom(const std::string& payload) {
  if (payload.size() < 4) return {};
  uint32_t n = 0;
  memcpy(&n, payload.data(), 4);
  if (4 + n > payload.size()) return {};
  return payload.substr(4, n);
}

static uint32_t u32At(const std::string& s, size_t at) {
  uint32_t v = 0;
  memcpy(&v, s.data() + at, 4);
  return v;
}

static int failures;

static void expect(const char* what, int32_t got, int32_t want) {
  if (got != want) {
    printf("FAIL %s: %#x, want %#x\n", what, static_cast<uint32_t>(got), static_cast<uint32_t>(want));
    ++failures;
  } else {
    printf("ok   %s: %#x\n", what, static_cast<uint32_t>(got));
  }
}

static constexpr int32_t kIOReturnIPCError = static_cast<int32_t>(0xe00002bf);
static constexpr int32_t kIOReturnNoResources = static_cast<int32_t>(0xe00002be);
static constexpr int32_t kIOReturnNotFound = static_cast<int32_t>(0xe00002f0);

static Val hid_node(const char* name, int id, int page, int usage) {
  return Val::dictOf({
      {"name", Val(name)},
      {"class", Val("IOHIDEventDriver")},
      {"chain", Val::arrOf({Val("IOHIDEventDriver"), Val("IOHIDEventService"), Val("IOService")})},
      {"id", Val(id)},
      {"planes", Val(1)},
      {"props", Val::dictOf({{"PrimaryUsagePage", Val(page)}, {"PrimaryUsage", Val(usage)}})},
  });
}

static mig::ReplySpec hid_request(uint32_t routine, mig::Kobj kind, uint64_t obj, uint32_t arg = 0) {
  mig::Request rq{};
  rq.id = routine;
  rq.kobj_data = obj;
  rq.data = reinterpret_cast<const uint8_t*>(&arg);
  rq.data_size = sizeof arg;
  if (routine == 2818) {
    rq.nports = 1;
    rq.ports[0] = 42;
  }
  mig::ReplySpec out;
  if (!iokit::serve(kind, rq, out)) out.ret = 0x7fffffff;
  return out;
}

static uint32_t* open_hid_queue(uint64_t node, uint64_t& conn) {
  auto opened = hid_request(2862, mig::Kobj::kIoObject, node, 0x65737563 /* esuc */);
  if (opened.ret || opened.ports.size() != 1) return nullptr;
  if (ipc::kobject_of(opened.ports[0], &conn) == mig::Kobj::kNone) return nullptr;
  auto mapped = hid_request(2863, mig::Kobj::kIoConnect, conn);
  if (mapped.ret || mapped.payload.size() < 16) return nullptr;
  uint64_t addr;
  memcpy(&addr, mapped.payload.data(), sizeof addr);
  return reinterpret_cast<uint32_t*>(addr);
}

static uint64_t ask_port(uint32_t id, mig::Kobj kind, uint64_t kobj_data, const std::string& data);

static void test_trackpad_scroll(const uint32_t* pointer) {
  using Input = hostlink::Input;
  uint64_t now = 3'000'000'000;
  auto contact = [&](uint32_t finger, uint32_t phase, float x = .5f, float y = .5f, bool same_sample = false) {
    if (!same_sample) now += 8'000'000;
    hostlink::deliver_input({.kind = Input::kTrackpad, .source = 2, .a = finger, .b = phase,
                             .x = x, .y = y, .time_ns = now});
  };
  uint32_t offset = pointer[2];
  // The queue carries a size word, a 28-byte header and a 28-byte scroll report.
  auto scrolled = [&](int x, int y, double distance = -1.0) {
    int32_t dx = 0, dy = 0;
    const uint32_t end = pointer[2];
    while (offset < end) {
      const uint32_t* entry = pointer + 3 + offset / 4;
      offset += 4 + entry[0];
      if (entry[0] != 56 || entry[9] != 6) return false;
      dx += static_cast<int32_t>(entry[12]);
      dy += static_cast<int32_t>(entry[13]);
    }
    if (distance >= 0 && std::abs((dx * x + dy * y) * 40.0 / 65536 - distance) > 0.01)
      return false;
    return offset == end && (dx > 0) - (dx < 0) == x && (dy > 0) - (dy < 0) == y;
  };
  contact(0, 0);
  contact(1, 0);
  contact(0, 1, .5002f, .5003f);
  contact(1, 1, .5002f, .5003f);
  expect("two-finger tap tolerates small motion", pointer[2], offset);
  contact(0, 2);
  contact(1, 2);
  const uint32_t* button = pointer + 3 + offset / 4;
  expect("two-finger tap is still a secondary click", button[1 + (28 + 40) / 4], 2);
  offset = pointer[2];

  contact(0, 0);
  contact(1, 0);
  contact(0, 1, .55f);
  expect("the first contact alone does not emit half a scroll", pointer[2], offset);
  contact(1, 1, .55f, .5f, true);
  expect("horizontal scroll tracks both fingers at the Mac wheel scale",
         scrolled(-1, 0, identity::get().panel_width * .05), 1);
  contact(1, 1, .55f, .45f);
  contact(0, 1, .55f, .5f, true);
  expect("scroll follows the centroid when only the second finger moves",
         scrolled(0, 1, identity::get().panel_height * .025), 1);
  contact(1, 2);
  contact(0, 1, .65f, .4f);
  contact(0, 2);
  expect("lifting one finger ends scrolling without a click", pointer[2], offset);
  offset = pointer[2];
  contact(0, 0);
  contact(1, 0);
  contact(1, 3);
  contact(0, 2);
  expect("a cancelled contact suppresses the right click", pointer[2], offset);
  offset = pointer[2];
  contact(0, 0);
  contact(1, 0);
  hostlink::deliver_input({.kind = Input::kTrackpad, .source = 2, .a = 0, .b = 1, .x = .5f, .y = .45f});
  expect("an untimestamped contact scrolls on arrival", scrolled(0, 1), 1);
  hostlink::deliver_input({.kind = Input::kTrackpad, .source = 2, .a = 1, .b = 1, .x = .5f, .y = .55f});
  expect("a later untimestamped movement cannot cancel the first", scrolled(0, -1), 1);
  contact(0, 2);
  contact(1, 2);
  offset = pointer[2];
  for (float step : {3.f, 16.f}) {
    contact(0, 0);
    contact(1, 0);
    for (int i = 1; i <= 5; ++i) {
      float dx = i * step / identity::get().panel_width;
      contact(1, 1, .5f + dx);
      contact(0, 1, .5f - dx, .5f, true);
    }
    contact(0, 2);
    contact(1, 2);
    expect("a pinch neither scrolls nor right-clicks", pointer[2], offset);
    offset = pointer[2];
  }
  iokit::g_touch_rotate = 90;
  contact(0, 0);
  contact(1, 0);
  contact(0, 1, .53f, .54f);
  contact(1, 1, .53f, .54f, true);
  contact(0, 2);
  contact(1, 2);
  expect("diagonal scrolling follows display rotation", scrolled(1, -1), 1);
  iokit::g_touch_rotate = 0;

  // A two-finger gesture often follows a tap to focus the document. The
  // contacts arrive separately; do not inject a second primary click.
  auto masks = [&](std::initializer_list<uint32_t> expected) {
    const uint32_t end = pointer[2];
    uint32_t at = offset;
    offset = end;
    for (auto mask : expected) {
      if (at + 4 + 28 + 48 > end) return false;
      const uint32_t* entry = pointer + 3 + at / 4;
      if (entry[9] != 17 || entry[1 + (28 + 40) / 4] != mask) return false;
      at += 4 + entry[0];
    }
    return at == end;
  };
  auto tap = [&] { contact(0, 0); contact(0, 2); };
  tap();
  offset = pointer[2];
  contact(0, 0);
  contact(0, 1, .5002f);
  contact(1, 0);
  contact(1, 2);
  contact(0, 2);
  expect("a secondary tap just after focus never presses the primary button", masks({2, 0}), 1);
  tap();
  offset = pointer[2];
  contact(0, 0);
  contact(1, 0);
  contact(0, 1, .5f, .45f);
  contact(1, 2);
  contact(0, 2);
  expect("scrolling immediately after a tap does not double-click", scrolled(0, 1), 1);
  tap();
  offset = pointer[2];
  contact(0, 0);
  contact(1, 0);
  contact(0, 1, .55f, .45f);
  contact(1, 1, .55f, .45f, true);
  contact(1, 2);
  contact(0, 2);
  expect("a diagonal scroll after focus emits just one wheel report",
         pointer[2] == offset + 60 && scrolled(-1, 1), 1);
  tap();
  offset = pointer[2];
  contact(0, 0);
  contact(0, 3);
  expect("cancelling a second tap does not click", masks({}), 1);
  tap();
  tap();
  expect("a deliberate double tap still clicks twice", masks({1, 0, 1, 0}), 1);
  now += 400'000'000;
  tap();
  offset = pointer[2];
  contact(0, 0);
  contact(0, 1, .5002f);
  contact(0, 1, .55f);
  contact(0, 2, .55f);
  expect("tap-and-drag presses before motion and releases on lift", masks({1, 1, 0}), 1);
  contact(0, 0);
  now += 400'000'000;
  contact(0, 1, .55f);
  contact(0, 3, .55f);
  expect("a cancelled long-press drag releases the primary button", masks({1, 1, 0}), 1);

  // The host's pointer (kPointer) moves the first connected mouse (pointer_service): here the
  // composite keyboard's, at boot in slot 1, not the trackpad's queue above. A report sent
  // before its reader opens waits for it, as a pen that has just joined as a mouse clicks at
  // once; it names the slot's current attachment.
  std::string match;
  putCStr(match, "<dict><key>Product</key><string>Composite Keyboard</string></dict>");
  const uint64_t node = ask_port(2873, mig::Kobj::kIoMain, 0, match);
  const uint32_t generation = static_cast<uint32_t>(ipc::g_last_io_object >> 32);
  hostlink::deliver_input({.kind = Input::kPointer, .source = 3, .a = 2, .b = 1, .x = .25f, .y = .75f});
  hostlink::deliver_input({.kind = Input::kPointer, .source = 3, .a = 0, .b = 1, .x = .25f, .y = .75f});
  uint64_t mouse_conn = 0;
  const uint32_t* mouse = node == ~0ull ? nullptr : open_hid_queue(node, mouse_conn);
  if (!mouse || hid_request(2818, mig::Kobj::kIoConnect, mouse_conn).ret) {
    expect("open and arm the connected mouse's queue", 0, 1);
    return;
  }
  uint32_t mouse_offset = 0;
  auto mouse_masks = [&](std::initializer_list<uint32_t> expected) {
    const uint32_t end = mouse[2];
    uint32_t at = mouse_offset;
    mouse_offset = end;
    for (auto mask : expected) {
      if (at + 4 + 28 + 48 > end) return false;
      const uint32_t* entry = mouse + 3 + at / 4;
      if (entry[9] != 17 || entry[1 + (28 + 40) / 4] != mask || entry[4] != generation) return false;
      at += 4 + entry[0];
    }
    return at == end;
  };
  expect("a click before the mouse's reader opens arrives when it opens", mouse_masks({2, 0}), 1);

  // Android reports back and forward alongside the three ordinary buttons.
  // A mouse disconnect must not release another connection's primary drag.
  hostlink::deliver_input({.kind = Input::kPointer, .source = 3, .a = 1});
  mouse_offset = mouse[2];
  hostlink::deliver_input({.kind = Input::kPointer, .source = 4, .a = 8 | 16 | 32});
  const uint32_t* side = mouse + 3 + mouse_offset / 4;
  expect("both side buttons have HID children", side[1 + 24 / 4], 3);  // header event_count
  hostlink::deliver_input({.kind = Input::kPointer, .source = 4, .a = 16});
  hostlink::deliver_input({.kind = Input::kDisconnected, .source = 4});
  hostlink::deliver_input({.kind = Input::kDisconnected, .source = 3});
  expect("side buttons preserve a drag, ignore unknown bits and release on unplug", mouse_masks({25, 17, 1, 0}), 1);

  // A stalled reader: the mouse's own reports (a boot mouse's, no connection's) and the host
  // pointer's (kPointer) wait in the same slot. Past the burst the mouse's release must not
  // merge into the pointer's report, nor the pointer's into the mouse's (submit_report).
  auto* queue = const_cast<uint32_t*>(mouse);
  constexpr uint32_t capacity = 0x10000 - 12 - 28;  // kHidQueueSize
  uint32_t relative_mask = ~0u;
  bool pen_hover = false;  // the pointer's report, at its own position
  auto consume = [&] {  // as the reader does: every entry up to the tail, wrapping as told
    const auto* entries = reinterpret_cast<const uint8_t*>(queue + 3);
    uint32_t at = __atomic_load_n(&queue[1], __ATOMIC_ACQUIRE), end = __atomic_load_n(&queue[2], __ATOMIC_ACQUIRE);
    bool any = at != end;
    while (at != end) {
      uint32_t size;
      memcpy(&size, entries + at, 4);
      if (at + 4 + size > capacity) at = 0, memcpy(&size, entries, 4);
      const uint32_t* entry = reinterpret_cast<const uint32_t*>(entries + at);
      if (entry[9] == 17 && !(entry[5] & 1)) relative_mask = entry[1 + (28 + 40) / 4];
      double x;
      memcpy(&x, entries + at + 48, sizeof x);
      if (entry[9] == 17 && (entry[5] & 1) && x == .5) pen_hover = entry[1 + (28 + 40) / 4] == 0;
      at += 4 + size;
    }
    __atomic_store_n(&queue[1], end, __ATOMIC_RELEASE);
    return any;
  };
  consume();
  relative_mask = ~0u;  // what came before is read: only what follows counts
  pen_hover = false;
  hostlink::deliver_input({.kind = Input::kMouse, .slot = 1, .source = -1, .a = 1});
  for (int i = 0; i < 1500; ++i)
    hostlink::deliver_input({.kind = Input::kMouse, .slot = 1, .source = -1, .a = 1, .motion = {1.f}});
  hostlink::deliver_input({.kind = Input::kPointer, .source = 3, .a = 0, .b = 1, .x = .5f, .y = .5f});
  hostlink::deliver_input({.kind = Input::kMouse, .slot = 1, .source = -1, .a = 0});
  for (int idle = 0, round = 0; idle < 3 && round < 200; ++round) {
    idle = consume() ? 0 : idle + 1;
    // Another connection's pointer, elsewhere: a report drains what waited before its own.
    hostlink::deliver_input({.kind = Input::kPointer, .source = 5, .a = 0, .b = 1, .x = .25f, .y = .25f});
  }
  expect("a stalled mouse's release is its own, not merged into the pointer's report", relative_mask, 0);
  expect("the pointer's report behind it arrives as its own", pen_hover, 1);
  hostlink::deliver_input({.kind = Input::kDisconnected, .source = 3});
  hostlink::deliver_input({.kind = Input::kDisconnected, .source = 5});
}

static void test_touch_startup() {
  using Input = hostlink::Input;
  uint64_t pointer_conn, touch_conn;
  const auto* pointer = open_hid_queue(4, pointer_conn);
  if (!pointer || !hostlink::deliver_input || hid_request(2818, mig::Kobj::kIoConnect, pointer_conn).ret) {
    expect("open and arm pointer queue", 0, 1);
    return;
  }
  auto send = [](Input::Kind kind, int source, uint32_t finger, uint32_t phase, uint64_t time_ns = 0) {
    hostlink::deliver_input({.kind = kind, .source = source, .a = finger, .b = phase,
                             .x = .5f, .y = .5f, .time_ns = time_ns});
  };
  auto tap_trackpad = [&](uint64_t down_ns) {
    uint32_t offset = pointer[2];
    send(Input::kTrackpad, 2, 0, 0, down_ns);
    const bool quiet_on_down = pointer[2] == offset;
    send(Input::kTrackpad, 2, 0, 2, down_ns + 50'000'000);
    if (!quiet_on_down) return false;

    // A queue entry has a size word, a 28-byte event header and a 48-byte pointer report.
    // Use the entry size to skip the button child when advancing to the next report.
    constexpr uint32_t kMinReportBytes = 28 + 48;
    constexpr uint32_t kButtonMaskWord = (28 + 40) / sizeof(uint32_t);
    const uint32_t end = pointer[2];
    for (uint32_t mask : {1u, 0u}) {
      if (end - offset < sizeof(uint32_t) + kMinReportBytes) return false;
      const uint32_t* entry = pointer + 3 + offset / sizeof(uint32_t);
      const uint32_t size = entry[0];
      if (size < kMinReportBytes || size % sizeof(uint32_t) || size > end - offset - sizeof(uint32_t))
        return false;
      if (entry[1 + kButtonMaskWord] != mask) return false;
      offset += sizeof(uint32_t) + size;
    }
    return offset == end;
  };

  // Keep the taps a second apart so the second cannot start a tap-and-drag.
  send(Input::kTouch, 1, 1, 0);  // touchscreen exists but isn't open yet
  expect("explicit trackpad tap works before touchscreen opens", tap_trackpad(1'000'000'000), 1);
  const auto* touch = open_hid_queue(5, touch_conn);
  if (!touch) {
    expect("open touchscreen queue", 0, 1);
    return;
  }
  send(Input::kTouch, 1, 0, 0);  // even an open queue is not ready before its notification port
  expect("arm touchscreen queue", hid_request(2818, mig::Kobj::kIoConnect, touch_conn).ret, 0);
  send(Input::kTouch, 1, 0, 1);
  send(Input::kTouch, 1, 0, 2);
  send(Input::kTouch, 1, 1, 3);
  expect("discarded direct downs produce no orphan moves, ups or cancels", touch[2], 0);
  expect("trackpad still emits a left-click after the early touch ends", tap_trackpad(2'000'000'000), 1);
  uint32_t pointer_tail = pointer[2];
  send(Input::kTouch, 1, 0, 0);
  uint32_t touch_down_tail = touch[2];
  send(Input::kTouch, 1, 0, 2);
  expect("ready touchscreen receives both down and up", touch_down_tail != 0 && touch[2] > touch_down_tail, 1);
  expect("ready direct touch does not move the trackpad queue", pointer[2], pointer_tail);
  const uint32_t before_hover = touch[2];
  send(Input::kTouch, 3, 0, 4);
  expect("iOS ignores hover from a new source", touch[2], before_hover);
  g_test_vision = true;
  send(Input::kTouch, 3, 0, 4);
  const uint32_t hovered = touch[2];
  expect("visionOS reports range with no contact", hovered != before_hover, 1);
  send(Input::kTouch, 3, 0, 2);
  expect("hover creates no active touch", touch[2], hovered);
  send(Input::kTouch, 3, 0, 0);
  const uint32_t pressed = touch[2];
  send(Input::kTouch, 4, 0, 4);
  expect("hover cannot steal a held finger", touch[2], pressed);
  send(Input::kTouch, 3, 0, 2);
  expect("original source releases after hover", pressed != hovered && touch[2] != pressed, 1);
  g_test_vision = false;
  test_trackpad_scroll(pointer);

  const uint32_t saved = g_log_mask;
  for (bool trace : {false, true}) {
    g_log_mask = trace ? static_cast<uint32_t>(Log::kFrames) : 0;
    commpage::time_reads = 0;
    for (uint32_t phase : {0u, 1u, 2u}) send(Input::kTouch, 1, 0, phase);
    expect(trace ? "only a move samples arrival time" : "one timestamp per touch event",
           commpage::time_reads, trace ? 4 : 3);
  }
  g_log_mask = saved;
}

// A request that answers with one port: what it names.
static uint64_t ask_port(uint32_t id, mig::Kobj kind, uint64_t kobj_data, const std::string& data = {}) {
  mig::Request rq{};
  rq.id = id;
  rq.kobj_data = kobj_data;
  rq.data = reinterpret_cast<const uint8_t*>(data.data());
  rq.data_size = static_cast<uint32_t>(data.size());
  rq.body = rq.data;
  rq.size = 24 + rq.data_size;
  mig::ReplySpec out;
  if (!iokit::serve(kind, rq, out) || out.ret || out.ports.size() != 1 || out.ports[0] < 0x4000) return ~0ull;
  return out.ports[0] - 0x4000;
}

static void putInband(std::string& o, const void* p, size_t n) {
  put32(o, static_cast<uint32_t>(n));
  if (n) o.append(reinterpret_cast<const char*>(p), n);
  while (o.size() & 3) o.push_back(0);
}

static mig::ReplySpec call_method(uint64_t conn, uint32_t selector, const std::vector<uint64_t>& scalars,
                                  const void* in_data, size_t in_size, uint32_t inband_out,
                                  uint32_t scalar_out = 0, uint64_t ool_addr = 0, uint64_t ool_out = 0,
                                  bool async = false, uint64_t ool_in = 0, uint64_t ool_in_size = 0) {
  std::string body;
  if (async) put32(body, 0);  // nref = 0
  put32(body, selector);
  put32(body, static_cast<uint32_t>(scalars.size()));
  for (uint64_t s : scalars) put64(body, s);
  putInband(body, in_data, in_size);
  put64(body, ool_in);
  put64(body, ool_in_size);
  put32(body, inband_out);
  put32(body, scalar_out);
  put64(body, ool_addr);
  put64(body, ool_out);

  mig::Request rq{};
  rq.id = async ? 2866u : 2865u;
  rq.kobj_data = conn;
  rq.body = reinterpret_cast<const uint8_t*>(body.data());
  rq.size = static_cast<uint32_t>(24 + body.size());
  rq.data = reinterpret_cast<const uint8_t*>(body.data());
  rq.data_size = static_cast<uint32_t>(body.size());
  mig::ReplySpec out;
  if (!iokit::serve(mig::Kobj::kIoConnect, rq, out)) out.ret = 0x7fffffff;
  return out;
}

// Exercise the IOHIDResource producer synchronously. As on the phone,
// airplayd may send reports immediately after Create, before the reader opens.
static void test_carplay_touch() {
  constexpr int32_t unsupported = static_cast<int32_t>(0xe00002c7);
  constexpr int32_t no_device = static_cast<int32_t>(0xe00002c0);
  std::string match;
  putCStr(match, "<dict><key>IOProviderClass</key><string>IOHIDResource</string></dict>");
  auto node = ask_port(2873, mig::Kobj::kIoMain, 0, match);
  expect("find IOHIDResource", node != ~0ull, 1);
  if (node == ~0ull) return;
  auto open = [&] { return ask_port(2862, mig::Kobj::kIoObject, node, std::string(4, 0)); };
  auto first = open(), second = open();
  expect("open separate HID producers", first != ~0ull && second != ~0ull && first != second, 1);
  if (first == ~0ull || second == ~0ull) return;

  // Two absolute contacts on a 1920x1080 display (carplaytouchtest.cpp).
  constexpr char finger[] = "\x05\x0d\x09\x22\xa1\x02\x09\x38\x75\x08\x95\x01\x81\x02"
                            "\x15\x00\x25\x01\x09\x33\x75\x01\x95\x01\x81\x02\x95\x07\x81\x03"
                            "\x05\x01\x26\x80\x07\x09\x30\x75\x10\x95\x01\x81\x02\x26\x38\x04\x09\x31\x81\x02\xc0";
  std::string descriptor = "\x05\x0d\x09\x04\xa1\x01";
  for (int i = 0; i < 2; ++i) descriptor.append(finger, sizeof finger - 1);
  descriptor += '\xc0';
  auto create = [&](uint64_t conn, const std::string& desc) {
    std::string props;
    put32(props, 0xd3);
    encode(Val::dictOf({{"Transport", Val("AirPlay")}, {"isCarPlayDevice", Val(true)},
                        {"displayUUID", Val("12345678-9abc-4000-8000-0123456789ab")},
                        {"ReportDescriptor", Val::data(desc)}}), true, props);
    return call_method(conn, 0, {0}, props.data(), props.size(), 0).ret;
  };
  auto report = [](uint64_t conn) {
    constexpr uint8_t down[] = {0, 1, 0xc0, 3, 0x1c, 2, 1, 0, 0, 0, 0, 0};
    return call_method(conn, 2, {1234}, down, sizeof down, 0).ret;
  };
  strcpy(g_exe_path, "/private/tmp/airplayd");
  expect("reject unrelated HID producer", create(first, descriptor), unsupported);
  strcpy(g_exe_path, "/usr/libexec/airplayd");
  expect("reject incomplete touchscreen", create(first, descriptor.substr(0, descriptor.size() - 1)), unsupported);
  expect("rejected create cannot send", report(first), no_device);
  expect("create display touchscreen", create(first, descriptor), 0);
  expect("report before RegisterService", report(first), 0);
  // A real reader lives in a separate process. Let it exit while the
  // service is visible, then remove the producer before a new reader starts.
  auto reader_sees = [](bool attached) {
    pid_t pid = fork();
    if (pid == 0) {
      alarm(5);
      shm::reset_after_fork();
      iokit::reset_after_fork();
      strcpy(g_exe_path, "/usr/libexec/backboardd");
      g_run_host_threads = true;
      std::string buttons, display;
      putCStr(buttons, "<dict><key>IONameMatch</key><string>buttons</string></dict>");
      putCStr(display, "<dict><key>displayUUID</key><string>12345678-9abc-4000-8000-0123456789ab</string></dict>");
      const auto service = ask_port(2873, mig::Kobj::kIoMain, 0, buttons);
      if (service == ~0ull || hid_request(2862, mig::Kobj::kIoObject, service, 0x65737563).ret) _exit(2);
      while ((ask_port(2873, mig::Kobj::kIoMain, 0, display) != ~0ull) != attached) usleep(1000);
      _exit(0);
    }
    int status;
    return pid > 0 && waitpid(pid, &status, 0) == pid && status == 0;
  };
  expect("first reader publishes display", reader_sees(true), 1);
  iokit::release_process(proc::self_pid() + 1);
  expect("unrelated exit leaves display attached", report(first), 0);
  iokit::release_process(proc::self_pid());
  expect("dead producer loses report access", report(first), no_device);
  expect("new reader retires disconnected display", reader_sees(false), 1);
  expect("terminate touchscreen", call_method(first, 1, {}, nullptr, 0, 0).ret, 0);
  expect("terminated touchscreen cannot send", report(first), no_device);
  // Two threads race to reuse the same terminated client. Only one
  // Create may win; the other must see the already active source.
  std::atomic<int> ready{0};
  int32_t result[2];
  auto reuse = [&](int slot) {
    ++ready;
    while (ready.load() < 2) sched_yield();
    result[slot] = create(first, descriptor);
  };
  std::thread concurrent(reuse, 0);
  reuse(1);
  concurrent.join();
  constexpr int32_t exclusive = static_cast<int32_t>(0xe00002c5);
  expect("one concurrent Create on one client",
         (!result[0] && result[1] == exclusive) || (!result[1] && result[0] == exclusive), 1);
  expect("replace touchscreen on a new connection", create(second, descriptor), 0);
  expect("replaced touchscreen cannot send", report(first), no_device);
  expect("close old producer", hid_request(2816, mig::Kobj::kIoConnect, first).ret, 0);
  expect("replacement survives old close", report(second), 0);
  expect("close display producer", hid_request(2816, mig::Kobj::kIoConnect, second).ret, 0);
  expect("closed producer cannot send", report(second), no_device);
  g_exe_path[0] = 0;
}

// Stop a producer after it cleared the source but before the wake. A
// reader already waiting on this word gets no further input to wake it.
static void test_interrupted_carplay_detach() {
  struct Shared {
    shm::Lock lock;
    carplay::TouchQueue queue;
    std::atomic<uint32_t> ready, changed;
  };
  auto* s = shm::make<Shared>();
  const int32_t owner = proc::self_pid();
  const int source = s->queue.attach(owner);
  pid_t child = fork();
  if (child < 0) { expect("fork display producer", 0, 1); return; }
  if (child == 0) {
    shm::reset_after_fork();
    if (!shm::wait(&s->ready, 0, 5'000'000'000)) _exit(1);
    shm::Hold hold(s->lock);
    s->queue.detach(source, [] { _exit(42); });
    _exit(2);
  }

  bool notified = false;
  std::thread reader([&] {
    shm::wake_all(&s->ready);
    while (!s->changed.load())
      if (!shm::wait(&s->changed, 0, 5'000'000'000)) return;
    notified = !s->queue.source;
  });
  int status;
  expect("producer stopped at display wake", waitpid(child, &status, 0) == child &&
         WIFEXITED(status) && WEXITSTATUS(status) == 42, 1);
  {
    shm::Hold hold(s->lock);  // recover the producer's abandoned lock
    auto wake = [&] { shm::wake_all(&s->changed); };
    expect("source cleared before interruption", s->queue.source, 0);
    expect("unrelated cleanup leaves wake pending", s->queue.release_process(owner + 1, wake), 0);
    expect("reaper completes interrupted detach", s->queue.release_process(owner, wake), 1);
    expect("second reap has no work", s->queue.release_process(owner, wake), 0);
  }
  reader.join();
  expect("live display reader receives one detach", notified && s->changed.load() == 1, 1);
  shm::free(s);
}

// Mirror interrupted detach for controls-only sessions: if the producer dies
// after clearing controls.source/owner_gen/refs/events but before wake(), the
// reaper still sees producer_pid and wakes the waiting reader.
static void test_interrupted_carplay_controls_detach() {
  struct Shared {
    shm::Lock lock;
    carplay::ControlQueue queue;
    std::atomic<uint32_t> ready, changed;
  };
  auto* s = shm::make<Shared>();
  const int32_t owner = proc::self_pid();
  const int gen = s->queue.attach(owner);
  s->queue.publish();
  pid_t child = fork();
  if (child < 0) { expect("fork controls producer", 0, 1); return; }
  if (child == 0) {
    shm::reset_after_fork();
    if (!shm::wait(&s->ready, 0, 5'000'000'000)) _exit(1);
    shm::Hold hold(s->lock);
    s->queue.detach(gen, [] { _exit(43); });
    _exit(2);
  }
  bool notified = false;
  std::thread reader([&] {
    shm::wake_all(&s->ready);
    while (!s->changed.load())
      if (!shm::wait(&s->changed, 0, 5'000'000'000)) return;
    notified = !s->queue.source && !s->queue.owner_gen;
  });
  int status;
  expect("controls producer stopped at wake", waitpid(child, &status, 0) == child &&
         WIFEXITED(status) && WEXITSTATUS(status) == 43, 1);
  {
    shm::Hold hold(s->lock);
    auto wake = [&] { shm::wake_all(&s->changed); };
    expect("controls source cleared before interruption", s->queue.source == 0 && s->queue.owner_gen == 0, 1);
    expect("unrelated reap leaves controls wake pending", s->queue.release_process(owner + 1, wake), 0);
    expect("reaper completes interrupted controls detach", s->queue.release_process(owner, wake), 1);
    expect("second controls reap has no work", s->queue.release_process(owner, wake), 0);
  }
  reader.join();
  expect("live controls reader receives detach", notified && s->changed.load() == 1, 1);
  shm::free(s);
}

// End-to-end CarPlay physical controls tests:
// 1. Stale display UUID from a disconnected touchscreen is never inherited.
// 2. Atomic full-ring rejection preserves button state so retrying delivers all edges.
// 3. Reports sent during discovery (before backboardd opens CarPlayControls) buffer
//    through the HID delivery queue and arrive in order once the reader opens.
static void test_carplay_controls() {
  constexpr int32_t no_space = static_cast<int32_t>(0xe00002db);
  constexpr int32_t no_device = static_cast<int32_t>(0xe00002c0);
  std::string match;
  putCStr(match, "<dict><key>IOProviderClass</key><string>IOHIDResource</string></dict>");
  auto node = ask_port(2873, mig::Kobj::kIoMain, 0, match);
  expect("find IOHIDResource for controls", node != ~0ull, 1);
  if (node == ~0ull) return;
  auto open_res = [&] { return ask_port(2862, mig::Kobj::kIoObject, node, std::string(4, 0)); };

  // Two-button Consumer (Play/Pause 0xCD, Siri 0xCF) + 6 pad bits + signed 8-bit Wheel (0x38).
  static constexpr uint8_t ctrl_desc[] = {
      0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01,
      0x09, 0xcd, 0x09, 0xcf, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x02, 0x81, 0x02,
      0x75, 0x06, 0x95, 0x01, 0x81, 0x03,
      0x05, 0x01, 0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
      0xc0,
  };
  constexpr char finger[] = "\x05\x0d\x09\x22\xa1\x02\x09\x38\x75\x08\x95\x01\x81\x02"
                            "\x15\x00\x25\x01\x09\x33\x75\x01\x95\x01\x81\x02\x95\x07\x81\x03"
                            "\x05\x01\x26\x80\x07\x09\x30\x75\x10\x95\x01\x81\x02\x26\x38\x04\x09\x31\x81\x02\xc0";
  std::string touch_desc = "\x05\x0d\x09\x04\xa1\x01";
  for (int i = 0; i < 2; ++i) touch_desc.append(finger, sizeof finger - 1);
  touch_desc += '\xc0';

  auto create_hid = [&](uint64_t conn, const std::string& desc, const char* uuid) {
    std::string props;
    put32(props, 0xd3);
    std::vector<std::pair<std::string, Val>> dict = {
        {"Transport", Val("AirPlay")},
        {"isCarPlayDevice", Val(true)},
        {"ReportDescriptor", Val::data(desc)},
    };
    if (uuid) dict.emplace_back("displayUUID", Val(uuid));
    encode(Val::dictOf(std::move(dict)), true, props);
    return call_method(conn, 0, {0}, props.data(), props.size(), 0).ret;
  };
  auto send_ctrl = [](uint64_t conn, uint8_t bits, int8_t wheel) {
    uint8_t pkt[2] = {bits, static_cast<uint8_t>(wheel)};
    return call_method(conn, 2, {0}, pkt, sizeof pkt, 0).ret;
  };

  strcpy(g_exe_path, "/usr/libexec/airplayd");

  // 1. Register touchscreen A, then close it; a subsequent controls device without
  //    displayUUID must NOT inherit display A's stale UUID.
  auto touch_a = open_res();
  auto ctrl_b = open_res();
  expect("create touch A", create_hid(touch_a, touch_desc, "aaaaaaaa-bbbb-4000-8000-0123456789ab"), 0);
  expect("terminate touch A", call_method(touch_a, 1, {}, nullptr, 0, 0).ret, 0);
  expect("create controls B without UUID",
         create_hid(ctrl_b, std::string(reinterpret_cast<const char*>(ctrl_desc), sizeof ctrl_desc), nullptr), 0);
  {
    pid_t pid = fork();
    if (pid == 0) {
      alarm(5);
      shm::reset_after_fork();
      iokit::reset_after_fork();
      strcpy(g_exe_path, "/usr/libexec/backboardd");
      g_run_host_threads = true;
      std::string buttons, ctrl_match, stale_match;
      putCStr(buttons, "<dict><key>IONameMatch</key><string>buttons</string></dict>");
      putCStr(ctrl_match, "<dict><key>Product</key><string>CarPlay Controls</string></dict>");
      putCStr(stale_match, "<dict><key>displayUUID</key><string>aaaaaaaa-bbbb-4000-8000-0123456789ab</string></dict>");
      const auto service = ask_port(2873, mig::Kobj::kIoMain, 0, buttons);
      if (service == ~0ull || hid_request(2862, mig::Kobj::kIoObject, service, 0x65737563).ret) _exit(2);
      while (ask_port(2873, mig::Kobj::kIoMain, 0, ctrl_match) == ~0ull) usleep(1000);
      if (ask_port(2873, mig::Kobj::kIoMain, 0, stale_match) != ~0ull) _exit(3);
      _exit(0);
    }
    int status = 0;
    expect("controls after closed touch does not inherit stale displayUUID",
           pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, 1);
  }

  // 2. Fill the shared ControlQueue (64 slots) with 63 wheel ticks while no reader is running,
  //    then send a 2-button press; it must fail with kIOReturnNoSpace without mutating state.
  for (int i = 0; i < 63; ++i) expect("fill control ring", send_ctrl(ctrl_b, 0, 1), 0);
  expect("full control ring rejects 2-key batch atomically", send_ctrl(ctrl_b, 0x03, 0), no_space);
  // State was not mutated: sending neutral emits 0 edges (succeeds) and a 1-key press still fires.
  expect("unchanged state after no_space emits no release", send_ctrl(ctrl_b, 0x00, 0), 0);
  expect("single key still transitions after rejected batch", send_ctrl(ctrl_b, 0x01, 0), 0);

  // Close ctrl_b, create fresh ctrl_c, send press+release+wheel BEFORE reader opens queue,
  // and verify all three events arrive cleanly after open_hid_queue + 2818.
  expect("terminate ctrl B", call_method(ctrl_b, 1, {}, nullptr, 0, 0).ret, 0);
  expect("terminated ctrl cannot RegisterService", call_method(ctrl_b, 4, {}, nullptr, 0, 0).ret, no_device);
  expect("terminated ctrl cannot send", send_ctrl(ctrl_b, 0x01, 0), no_device);

  auto ctrl_c = open_res();
  expect("create ctrl C",
         create_hid(ctrl_c, std::string(reinterpret_cast<const char*>(ctrl_desc), sizeof ctrl_desc),
                    "bbbbbbbb-cccc-4000-8000-0123456789ab"), 0);
  expect("ctrl C RegisterService ok", call_method(ctrl_c, 4, {}, nullptr, 0, 0).ret, 0);
  // Press Play/Pause + Siri (2 keys) + wheel=+2, then release both keys before any reader exists.
  expect("send pre-discovery press+wheel", send_ctrl(ctrl_c, 0x03, 2), 0);
  expect("send pre-discovery release", send_ctrl(ctrl_c, 0x00, 0), 0);
  {
    pid_t pid = fork();
    if (pid == 0) {
      alarm(5);
      shm::reset_after_fork();
      iokit::reset_after_fork();
      strcpy(g_exe_path, "/usr/libexec/backboardd");
      g_run_host_threads = true;
      std::string buttons, ctrl_match;
      putCStr(buttons, "<dict><key>IONameMatch</key><string>buttons</string></dict>");
      putCStr(ctrl_match, "<dict><key>displayUUID</key><string>bbbbbbbb-cccc-4000-8000-0123456789ab</string></dict>");
      const auto service = ask_port(2873, mig::Kobj::kIoMain, 0, buttons);
      if (service == ~0ull || hid_request(2862, mig::Kobj::kIoObject, service, 0x65737563).ret) _exit(2);
      while (ask_port(2873, mig::Kobj::kIoMain, 0, ctrl_match) == ~0ull) usleep(1000);
      const uint64_t ctrl_obj = ipc::g_last_io_object;
      // Let deliver_buttons drain the shared ring into g_car_controls_pending before opening queue.
      usleep(20000);
      uint64_t qconn = 0;
      const uint32_t* q = open_hid_queue(ctrl_obj, qconn);
      if (!q || hid_request(2818, mig::Kobj::kIoConnect, qconn).ret) _exit(3);
      int scrolls = 0, downs = 0, ups = 0;
      for (int wait = 0; wait < 200 && (scrolls < 1 || downs < 2 || ups < 2); ++wait) {
        uint32_t at = 0, end = __atomic_load_n(&q[2], __ATOMIC_ACQUIRE);
        scrolls = downs = ups = 0;
        while (at < end) {
          const uint32_t* e = q + 3 + at / 4;
          uint32_t sz = e[0];
          uint32_t type = e[9];
          if (type == 6) ++scrolls;
          else if (type == 3) {
            if (e[13]) ++downs;
            else ++ups;
          }
          at += 4 + sz;
        }
        if (scrolls < 1 || downs < 2 || ups < 2) usleep(5000);
      }
      _exit((scrolls == 1 && downs == 2 && ups == 2) ? 0 : 4);
    }
    int status = 0;
    expect("pre-discovery CarPlay controls buffer and deliver on open",
           pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, 1);
  }
  expect("close ctrl C", hid_request(2816, mig::Kobj::kIoConnect, ctrl_c).ret, 0);
  expect("close touch A", hid_request(2816, mig::Kobj::kIoConnect, touch_a).ret, 0);
  expect("close ctrl B", hid_request(2816, mig::Kobj::kIoConnect, ctrl_b).ret, 0);

  // 4. Overlapping display replacement from one PID: registering controls for display E
  //    (distinct explicit UUID) while display D's controls are still open advances owner_gen,
  //    rejects late reports from D, and keeps E alive after D closes.
  auto ctrl_d = open_res();
  auto ctrl_e = open_res();
  expect("create ctrl D",
         create_hid(ctrl_d, std::string(reinterpret_cast<const char*>(ctrl_desc), sizeof ctrl_desc),
                    "dddddddd-1111-4000-8000-0123456789ab"), 0);
  expect("create overlapping ctrl E with distinct UUID",
         create_hid(ctrl_e, std::string(reinterpret_cast<const char*>(ctrl_desc), sizeof ctrl_desc),
                    "eeeeeeee-2222-4000-8000-0123456789ab"), 0);
  expect("replaced ctrl D cannot send", send_ctrl(ctrl_d, 0x01, 0), no_device);
  expect("replaced ctrl D RegisterService fails", call_method(ctrl_d, 4, {}, nullptr, 0, 0).ret, no_device);
  expect("close replaced ctrl D", hid_request(2816, mig::Kobj::kIoConnect, ctrl_d).ret, 0);
  expect("replacement ctrl E survives D close", send_ctrl(ctrl_e, 0x01, 0), 0);
  expect("close ctrl E", hid_request(2816, mig::Kobj::kIoConnect, ctrl_e).ret, 0);

  // 5. Controls-first registration without UUID followed by touchscreen supplying UUID:
  //    buffered tap and held key must survive the metadata republish and arrive once
  //    backboardd opens the republished CarPlayControls service.
  auto ctrl_f = open_res();
  auto touch_f = open_res();
  expect("create controls F without UUID",
         create_hid(ctrl_f, std::string(reinterpret_cast<const char*>(ctrl_desc), sizeof ctrl_desc), nullptr), 0);
  // Press Play/Pause (held) + Siri tap (press then release) + wheel=+1 before touchscreen arrives.
  expect("ctrl F pre-UUID press+tap+wheel", send_ctrl(ctrl_f, 0x03, 1), 0);
  expect("ctrl F pre-UUID release Siri, keep Play/Pause held", send_ctrl(ctrl_f, 0x01, 0), 0);
  {
    int to_child[2]{-1, -1}, to_parent[2]{-1, -1};
    expect("pipes for controls-first test", pipe(to_child) == 0 && pipe(to_parent) == 0, 1);
    pid_t pid = fork();
    if (pid == 0) {
      alarm(5);
      close(to_child[1]);
      close(to_parent[0]);
      shm::reset_after_fork();
      iokit::reset_after_fork();
      strcpy(g_exe_path, "/usr/libexec/backboardd");
      g_run_host_threads = true;
      std::string buttons, ctrl_any, ctrl_uuid;
      putCStr(buttons, "<dict><key>IONameMatch</key><string>buttons</string></dict>");
      putCStr(ctrl_any, "<dict><key>Product</key><string>CarPlay Controls</string></dict>");
      putCStr(ctrl_uuid,
              "<dict><key>Product</key><string>CarPlay Controls</string>"
              "<key>displayUUID</key><string>ffffffff-3333-4000-8000-0123456789ab</string></dict>");
      const auto service = ask_port(2873, mig::Kobj::kIoMain, 0, buttons);
      if (service == ~0ull || hid_request(2862, mig::Kobj::kIoObject, service, 0x65737563).ret) _exit(2);
      while (ask_port(2873, mig::Kobj::kIoMain, 0, ctrl_any) == ~0ull) usleep(1000);
      // Let deliver_buttons drain the pre-UUID events into g_car_controls_pending.
      usleep(20000);
      char ack = 1;
      if (write(to_parent[1], &ack, 1) != 1) _exit(3);
      // Wait for parent to register touchscreen F and supply the displayUUID.
      char go = 0;
      if (read(to_child[0], &go, 1) != 1) _exit(4);
      // Wait for CarPlayControls (not touchscreen) to republish with touchscreen F's UUID.
      while (ask_port(2873, mig::Kobj::kIoMain, 0, ctrl_uuid) == ~0ull) usleep(1000);
      const uint64_t ctrl_obj = ipc::g_last_io_object;
      uint64_t qconn = 0;
      uint32_t* q = open_hid_queue(ctrl_obj, qconn);
      if (!q || hid_request(2818, mig::Kobj::kIoConnect, qconn).ret) _exit(5);
      // All 4 buffered events (1 scroll, 2 downs, 1 up) must arrive intact on open.
      int scrolls = 0, downs = 0, ups = 0;
      for (int wait = 0; wait < 200 && (scrolls < 1 || downs < 2 || ups < 1); ++wait) {
        uint32_t at = 0, end = __atomic_load_n(&q[2], __ATOMIC_ACQUIRE);
        scrolls = downs = ups = 0;
        while (at < end) {
          const uint32_t* e = q + 3 + at / 4;
          uint32_t sz = e[0];
          uint32_t type = e[9];
          if (type == 6) ++scrolls;
          else if (type == 3) {
            if (e[13]) ++downs;
            else ++ups;
          }
          at += 4 + sz;
        }
        if (scrolls < 1 || downs < 2 || ups < 1) usleep(5000);
      }
      if (scrolls != 1 || downs != 2 || ups != 1) _exit(6);

      // 6. Wrapped queue reservation test (Play/Pause is currently held = 1 held key):
      //    With head=256 and tail=65488 (free=264 > (1+3)*64=256), an incoming Siri key-down
      //    wraps cleanly to offset 0..64 and leaves enough space before head=256 for BOTH
      //    held key releases (Play/Pause + Siri) on immediate detach!
      //    First verify head=192, tail=65488 (free=200 <= 256) blocks Siri down in pending,
      //    then advance head=260 (free=268 > 256) so Siri down + immediate detach releases
      //    all fit after wrapping to offset 0.
      __atomic_store_n(&q[1], 192u, __ATOMIC_RELEASE);
      __atomic_store_n(&q[2], 65488u, __ATOMIC_RELEASE);
      if (write(to_parent[1], &ack, 1) != 1) _exit(7);
      if (read(to_child[0], &go, 1) != 1) _exit(8);
      usleep(20000);
      // Must still be buffered (tail unchanged at 65488) because free=200 <= (1+3)*64.
      if (__atomic_load_n(&q[2], __ATOMIC_ACQUIRE) != 65488u) _exit(9);
      // Now advance head to 260 (free=268 > 256): retry_reports delivers Siri down at offset 0..64.
      __atomic_store_n(&q[1], 260u, __ATOMIC_RELEASE);
      for (int wait = 0; wait < 200 && __atomic_load_n(&q[2], __ATOMIC_ACQUIRE) == 65488u; ++wait)
        usleep(5000);
      if (__atomic_load_n(&q[2], __ATOMIC_ACQUIRE) != 64u) _exit(10);
      // Ask parent to detach ctrl F immediately and verify BOTH held releases (Play/Pause + Siri)
      // land at offsets 64..192 without being dropped!
      if (write(to_parent[1], &ack, 1) != 1) _exit(11);
      if (read(to_child[0], &go, 1) != 1) _exit(12);
      for (int wait = 0; wait < 200 && __atomic_load_n(&q[2], __ATOMIC_ACQUIRE) < 192u; ++wait)
        usleep(5000);
      uint32_t final_tail = __atomic_load_n(&q[2], __ATOMIC_ACQUIRE);
      if (final_tail != 192u) _exit(13);
      int wrap_downs = 0, wrap_ups = 0;
      for (uint32_t at = 0; at < final_tail; ) {
        const uint32_t* e = q + 3 + at / 4;
        if (e[9] == 3) {
          if (e[13]) ++wrap_downs;
          else ++wrap_ups;
        }
        at += 4 + e[0];
      }
      _exit((wrap_downs == 1 && wrap_ups == 2) ? 0 : 14);
    }
    close(to_child[0]);
    close(to_parent[1]);
    char ready = 0;
    expect("reader buffered pre-UUID controls", read(to_parent[0], &ready, 1) == 1, 1);
    expect("create touch F supplying UUID to ctrl F",
           create_hid(touch_f, touch_desc, "ffffffff-3333-4000-8000-0123456789ab"), 0);
    char go = 1;
    expect("signal reader after touch F create", write(to_child[1], &go, 1) == 1, 1);
    expect("reader ready for wrapped reservation test", read(to_parent[0], &ready, 1) == 1, 1);
    // Press Siri while Play/Pause is still held -> 1 down event.
    expect("send Siri down against near-wrap queue", send_ctrl(ctrl_f, 0x03, 0), 0);
    expect("signal reader after Siri down", write(to_child[1], &go, 1) == 1, 1);
    expect("reader observed wrapped Siri down", read(to_parent[0], &ready, 1) == 1, 1);
    // Immediately detach ctrl F while both Play/Pause and Siri are held.
    expect("terminate ctrl F immediately after wrap", call_method(ctrl_f, 1, {}, nullptr, 0, 0).ret, 0);
    expect("signal reader after ctrl F detach", write(to_child[1], &go, 1) == 1, 1);
    close(to_child[1]);
    close(to_parent[0]);
    int status = 0;
    expect("buffered controls survive UUID republish and wrapped detach releases fit",
           pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, 1);
  }
  expect("close touch F", hid_request(2816, mig::Kobj::kIoConnect, touch_f).ret, 0);
  expect("close ctrl F", hid_request(2816, mig::Kobj::kIoConnect, ctrl_f).ret, 0);

  // 7. Overlapping reconnect: touchscreen A still active when airplayd registers explicit
  //    controls B, then a UUID-less sibling controls B, and finally touchscreen B. The
  //    UUID-less sibling must NOT inherit A's UUID or replace/clear B's controls generation.
  auto touch_g1 = open_res();
  auto ctrl_g1 = open_res();
  auto ctrl_g2 = open_res();
  auto touch_g2 = open_res();
  const char* uuid_g1 = "11111111-4444-4000-8000-0123456789ab";
  const char* uuid_g2 = "22222222-5555-4000-8000-0123456789ab";
  expect("create touch G1 (display A)", create_hid(touch_g1, touch_desc, uuid_g1), 0);
  expect("create explicit ctrl G1 (display B)",
         create_hid(ctrl_g1, std::string(reinterpret_cast<const char*>(ctrl_desc), sizeof ctrl_desc), uuid_g2), 0);
  expect("ctrl G1 pre-sibling event", send_ctrl(ctrl_g1, 0x01, 1), 0);
  expect("create UUID-less sibling ctrl G2 (display B)",
         create_hid(ctrl_g2, std::string(reinterpret_cast<const char*>(ctrl_desc), sizeof ctrl_desc), nullptr), 0);
  // ctrl G1 must remain valid in the same controls generation, and ctrl G2 must share it.
  expect("ctrl G1 still valid after UUID-less sibling", send_ctrl(ctrl_g1, 0x00, 0), 0);
  expect("ctrl G2 sibling sends event", send_ctrl(ctrl_g2, 0x02, 0), 0);
  expect("ctrl G2 sibling releases event", send_ctrl(ctrl_g2, 0x00, 0), 0);
  expect("create touch G2 (display B)", create_hid(touch_g2, touch_desc, uuid_g2), 0);
  {
    pid_t pid = fork();
    if (pid == 0) {
      alarm(5);
      shm::reset_after_fork();
      iokit::reset_after_fork();
      strcpy(g_exe_path, "/usr/libexec/backboardd");
      g_run_host_threads = true;
      std::string buttons, ctrl_b_match, ctrl_a_match;
      putCStr(buttons, "<dict><key>IONameMatch</key><string>buttons</string></dict>");
      putCStr(ctrl_b_match,
              "<dict><key>Product</key><string>CarPlay Controls</string>"
              "<key>displayUUID</key><string>22222222-5555-4000-8000-0123456789ab</string></dict>");
      putCStr(ctrl_a_match,
              "<dict><key>Product</key><string>CarPlay Controls</string>"
              "<key>displayUUID</key><string>11111111-4444-4000-8000-0123456789ab</string></dict>");
      const auto service = ask_port(2873, mig::Kobj::kIoMain, 0, buttons);
      if (service == ~0ull || hid_request(2862, mig::Kobj::kIoObject, service, 0x65737563).ret) _exit(2);
      while (ask_port(2873, mig::Kobj::kIoMain, 0, ctrl_b_match) == ~0ull) usleep(1000);
      const uint64_t ctrl_obj = ipc::g_last_io_object;
      if (ask_port(2873, mig::Kobj::kIoMain, 0, ctrl_a_match) != ~0ull) _exit(3);
      uint64_t qconn = 0;
      uint32_t* q = open_hid_queue(ctrl_obj, qconn);
      if (!q || hid_request(2818, mig::Kobj::kIoConnect, qconn).ret) _exit(4);
      int scrolls = 0, downs = 0, ups = 0;
      for (int wait = 0; wait < 200 && (scrolls < 1 || downs < 2 || ups < 2); ++wait) {
        uint32_t at = 0, end = __atomic_load_n(&q[2], __ATOMIC_ACQUIRE);
        scrolls = downs = ups = 0;
        while (at < end) {
          const uint32_t* e = q + 3 + at / 4;
          uint32_t sz = e[0];
          uint32_t type = e[9];
          if (type == 6) ++scrolls;
          else if (type == 3) {
            if (e[13]) ++downs;
            else ++ups;
          }
          at += 4 + sz;
        }
        if (scrolls < 1 || downs < 2 || ups < 2) usleep(5000);
      }
      _exit((scrolls == 1 && downs == 2 && ups == 2) ? 0 : 5);
    }
    int status = 0;
    expect("UUID-less sibling preserves controls B generation and events while touch A is active",
           pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, 1);
  }
  expect("close touch G1", hid_request(2816, mig::Kobj::kIoConnect, touch_g1).ret, 0);
  expect("close touch G2", hid_request(2816, mig::Kobj::kIoConnect, touch_g2).ret, 0);
  expect("close ctrl G1", hid_request(2816, mig::Kobj::kIoConnect, ctrl_g1).ret, 0);
  expect("close ctrl G2", hid_request(2816, mig::Kobj::kIoConnect, ctrl_g2).ret, 0);

  // 8. HID delivery ordering for consecutive parallel touch replacements alternating
  //    between slots 0 and 1: every outgoing contact lift must be delivered BEFORE
  //    its replacement contact starts so sequential touches never appear as a
  //    transient two-finger gesture (event_count must stay 2 on every single event).
  static constexpr uint8_t par_touch_raw[] = {
      0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01,
      // Finger 0
      0x09, 0x22, 0xa1, 0x02,
      0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
      0x09, 0x51, 0x15, 0x00, 0x25, 0xff, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
      0x05, 0x01, 0x15, 0x00, 0x26, 0xe8, 0x03, 0x75, 0x10, 0x95, 0x01,
      0x09, 0x30, 0x81, 0x02, 0x09, 0x31, 0x81, 0x02,
      0xc0,
      // Finger 1
      0x05, 0x0d, 0x09, 0x22, 0xa1, 0x02,
      0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
      0x09, 0x51, 0x15, 0x00, 0x25, 0xff, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
      0x05, 0x01, 0x15, 0x00, 0x26, 0xe8, 0x03, 0x75, 0x10, 0x95, 0x01,
      0x09, 0x30, 0x81, 0x02, 0x09, 0x31, 0x81, 0x02,
      0xc0,
      0xc0,
  };
  auto send_par_touch = [](uint64_t conn, uint8_t t0, uint8_t id0, uint16_t x0, uint16_t y0,
                           uint8_t t1, uint8_t id1, uint16_t x1, uint16_t y1) {
    uint8_t pkt[12] = {
        t0, id0, static_cast<uint8_t>(x0 & 0xff), static_cast<uint8_t>(x0 >> 8),
        static_cast<uint8_t>(y0 & 0xff), static_cast<uint8_t>(y0 >> 8),
        t1, id1, static_cast<uint8_t>(x1 & 0xff), static_cast<uint8_t>(x1 >> 8),
        static_cast<uint8_t>(y1 & 0xff), static_cast<uint8_t>(y1 >> 8),
    };
    return call_method(conn, 2, {0}, pkt, sizeof pkt, 0).ret;
  };
  auto touch_h = open_res();
  const char* uuid_h = "33333333-6666-4000-8000-0123456789ab";
  expect("create parallel touch H",
         create_hid(touch_h, std::string(reinterpret_cast<const char*>(par_touch_raw), sizeof par_touch_raw), uuid_h), 0);
  {
    int to_child[2]{-1, -1}, to_parent[2]{-1, -1};
    expect("pipes for touch delivery order test", pipe(to_child) == 0 && pipe(to_parent) == 0, 1);
    pid_t pid = fork();
    if (pid == 0) {
      alarm(5);
      close(to_child[1]);
      close(to_parent[0]);
      shm::reset_after_fork();
      iokit::reset_after_fork();
      strcpy(g_exe_path, "/usr/libexec/backboardd");
      g_run_host_threads = true;
      std::string buttons, touch_match;
      putCStr(buttons, "<dict><key>IONameMatch</key><string>buttons</string></dict>");
      putCStr(touch_match,
              "<dict><key>displayUUID</key><string>33333333-6666-4000-8000-0123456789ab</string></dict>");
      const auto service = ask_port(2873, mig::Kobj::kIoMain, 0, buttons);
      if (service == ~0ull || hid_request(2862, mig::Kobj::kIoObject, service, 0x65737563).ret) _exit(2);
      while (ask_port(2873, mig::Kobj::kIoMain, 0, touch_match) == ~0ull) usleep(1000);
      const uint64_t touch_obj = ipc::g_last_io_object;
      uint64_t qconn = 0;
      uint32_t* q = open_hid_queue(touch_obj, qconn);
      if (!q || hid_request(2818, mig::Kobj::kIoConnect, qconn).ret) _exit(3);
      char ack = 1, go = 0;
      if (write(to_parent[1], &ack, 1) != 1) _exit(4);
      if (read(to_child[0], &go, 1) != 1) _exit(5);
      // Expect exactly 8 single-finger digitizer events (hand + 1 finger = 2 * 188 bytes each):
      // (slot 0 down), (slot 0 up), (slot 1 down), (slot 1 up), (slot 0 down), (slot 0 up), (slot 1 down), (slot 1 up).
      constexpr uint32_t kElemBytes = 28u + 160u;
      constexpr uint32_t kOptTouch = 1u << 17;
      struct Step { uint32_t idx; bool down; };
      constexpr Step expected[8] = {
          {1, true}, {1, false}, {2, true}, {2, false},
          {1, true}, {1, false}, {2, true}, {2, false},
      };
      int count = 0;
      for (int wait = 0; wait < 200 && count < 8; ++wait) {
        uint32_t at = 0, end = __atomic_load_n(&q[2], __ATOMIC_ACQUIRE);
        count = 0;
        while (at < end) {
          const uint32_t* e = q + 3 + at / 4;
          uint32_t sz = e[0];
          ++count;
          at += 4 + sz;
        }
        if (count < 8) usleep(5000);
      }
      if (count != 8) _exit(6);
      uint32_t at = 0, end = __atomic_load_n(&q[2], __ATOMIC_ACQUIRE);
      for (int i = 0; i < 8; ++i) {
        if (at >= end) _exit(7);
        const uint32_t* e = q + 3 + at / 4;
        uint32_t sz = e[0];
        if (sz != 2u * kElemBytes) _exit(8);  // must never emit 2 simultaneous fingers (3 * kElemBytes)
        const uint8_t* body = reinterpret_cast<const uint8_t*>(e + 1);
        uint32_t event_count = 0, finger_opts = 0, finger_idx = 0;
        memcpy(&event_count, body + 24, 4);
        memcpy(&finger_opts, body + kElemBytes + 28 + 8, 4);
        memcpy(&finger_idx, body + kElemBytes + 28 + 40, 4);
        bool down = (finger_opts & kOptTouch) != 0;
        if (event_count != 2 || finger_idx != expected[i].idx || down != expected[i].down) _exit(9 + i);
        at += 4 + sz;
      }
      _exit(at == end ? 0 : 20);
    }
    close(to_child[0]);
    close(to_parent[1]);
    char ready = 0;
    expect("touch delivery reader opened queue", read(to_parent[0], &ready, 1) == 1, 1);
    expect("par touch report 1: ID 1 down (slot 0)", send_par_touch(touch_h, 1, 1, 500, 500, 0, 0, 0, 0), 0);
    expect("par touch report 2: ID 1 up (slot 0) + ID 6 down (slot 1)",
           send_par_touch(touch_h, 0, 1, 500, 500, 1, 6, 600, 600), 0);
    expect("par touch report 3: ID 6 up (slot 1) + ID 7 down (slot 0)",
           send_par_touch(touch_h, 0, 6, 600, 600, 1, 7, 500, 500), 0);
    expect("par touch report 4: ID 7 up (slot 0) + ID 8 down (slot 1)",
           send_par_touch(touch_h, 0, 7, 500, 500, 1, 8, 700, 700), 0);
    expect("par touch report 5: ID 8 up (slot 1)", send_par_touch(touch_h, 0, 8, 700, 700, 0, 0, 0, 0), 0);
    char go = 1;
    expect("signal touch delivery reader", write(to_child[1], &go, 1) == 1, 1);
    close(to_child[1]);
    close(to_parent[0]);
    int status = 0;
    expect("alternating slot 0/1 touch replacements deliver lifts before downs without 2-finger overlap",
           pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, 1);
  }
  expect("close touch H", hid_request(2816, mig::Kobj::kIoConnect, touch_h).ret, 0);

  // 9. Reverse overlapping reconnect: touchscreen A and controls A are open, touchscreen B
  //    registers with a newer displayUUID, then UUID-less controls B register BEFORE controls A
  //    close. Controls B must inherit B's UUID, start a new controls generation, publish B's
  //    UUID even after A closes, and reject late reports from stale controls A.
  auto touch_i1 = open_res();
  auto ctrl_i1 = open_res();
  auto touch_i2 = open_res();
  auto ctrl_i2 = open_res();
  const char* uuid_i1 = "44444444-7777-4000-8000-0123456789ab";
  const char* uuid_i2 = "55555555-8888-4000-8000-0123456789ab";
  expect("create touch I1 (display A)", create_hid(touch_i1, touch_desc, uuid_i1), 0);
  expect("create ctrl I1 (display A)",
         create_hid(ctrl_i1, std::string(reinterpret_cast<const char*>(ctrl_desc), sizeof ctrl_desc), uuid_i1), 0);
  expect("create touch I2 (display B)", create_hid(touch_i2, touch_desc, uuid_i2), 0);
  expect("create UUID-less ctrl I2 (display B) before closing ctrl I1",
         create_hid(ctrl_i2, std::string(reinterpret_cast<const char*>(ctrl_desc), sizeof ctrl_desc), nullptr), 0);
  // Stale ctrl I1 submits a late Play/Pause press + release; must be rejected by the new generation.
  expect("late report from stale ctrl I1 press", send_ctrl(ctrl_i1, 0x01, 0), no_device);
  expect("late report from stale ctrl I1 release", send_ctrl(ctrl_i1, 0x00, 0), no_device);
  // Close A before spawning backboardd so B must stay published with display B's UUID.
  expect("close ctrl I1", hid_request(2816, mig::Kobj::kIoConnect, ctrl_i1).ret, 0);
  expect("close touch I1", hid_request(2816, mig::Kobj::kIoConnect, touch_i1).ret, 0);
  // Active ctrl I2 submits Next Track press + scroll + release.
  expect("ctrl I2 active press + scroll", send_ctrl(ctrl_i2, 0x02, 1), 0);
  expect("ctrl I2 active release", send_ctrl(ctrl_i2, 0x00, 0), 0);
  {
    pid_t pid = fork();
    if (pid == 0) {
      alarm(5);
      shm::reset_after_fork();
      iokit::reset_after_fork();
      strcpy(g_exe_path, "/usr/libexec/backboardd");
      g_run_host_threads = true;
      std::string buttons, ctrl_b_match, ctrl_a_match;
      putCStr(buttons, "<dict><key>IONameMatch</key><string>buttons</string></dict>");
      putCStr(ctrl_b_match,
              "<dict><key>Product</key><string>CarPlay Controls</string>"
              "<key>displayUUID</key><string>55555555-8888-4000-8000-0123456789ab</string></dict>");
      putCStr(ctrl_a_match,
              "<dict><key>Product</key><string>CarPlay Controls</string>"
              "<key>displayUUID</key><string>44444444-7777-4000-8000-0123456789ab</string></dict>");
      const auto service = ask_port(2873, mig::Kobj::kIoMain, 0, buttons);
      if (service == ~0ull || hid_request(2862, mig::Kobj::kIoObject, service, 0x65737563).ret) _exit(2);
      while (ask_port(2873, mig::Kobj::kIoMain, 0, ctrl_b_match) == ~0ull) usleep(1000);
      const uint64_t ctrl_obj = ipc::g_last_io_object;
      if (ask_port(2873, mig::Kobj::kIoMain, 0, ctrl_a_match) != ~0ull) _exit(3);
      uint64_t qconn = 0;
      uint32_t* q = open_hid_queue(ctrl_obj, qconn);
      if (!q || hid_request(2818, mig::Kobj::kIoConnect, qconn).ret) _exit(4);
      int scrolls = 0, downs = 0, ups = 0, stale_play = 0;
      for (int wait = 0; wait < 200 && (scrolls < 1 || downs < 1 || ups < 1); ++wait) {
        uint32_t at = 0, end = __atomic_load_n(&q[2], __ATOMIC_ACQUIRE);
        scrolls = downs = ups = stale_play = 0;
        while (at < end) {
          const uint32_t* e = q + 3 + at / 4;
          uint32_t sz = e[0];
          uint32_t type = e[9];
          if (type == 6) ++scrolls;
          else if (type == 3) {
            if (e[12] == 0xcd) ++stale_play;  // Play/Pause from stale ctrl I1 must never arrive
            if (e[13]) ++downs;
            else ++ups;
          }
          at += 4 + sz;
        }
        if (scrolls < 1 || downs < 1 || ups < 1) usleep(5000);
      }
      _exit((scrolls == 1 && downs == 1 && ups == 1 && stale_play == 0) ? 0 : 5);
    }
    int status = 0;
    expect("UUID-less controls B follow newer touchscreen B, publish B UUID, and reject stale A reports",
           pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0, 1);
  }
  expect("close touch I2", hid_request(2816, mig::Kobj::kIoConnect, touch_i2).ret, 0);
  expect("close ctrl I2", hid_request(2816, mig::Kobj::kIoConnect, ctrl_i2).ret, 0);
  g_exe_path[0] = 0;
}

static void test_scaler_host_fallbacks() {
  constexpr int32_t unsupported = static_cast<int32_t>(0xe00002c7);
  constexpr uint32_t event = 0x3001;
  std::string match;
  putCStr(match, "<dict><key>IOProviderClass</key><string>AppleM2ScalerCSCDriver</string></dict>");
  const auto node = ask_port(2873, mig::Kobj::kIoObject, 0, match);
  const auto driver = node == ~0ull ? ~0ull : ask_port(2862, mig::Kobj::kIoObject, node, std::string(4, 0));
  expect("open CPU scaler fallback fixture", driver != ~0ull, 1);
  if (driver == ~0ull) return;
  auto call = [&](uint64_t scalar, const std::string& bytes, size_t count = 1) {
    std::vector<uint64_t> scalars(count, 0);
    if (!scalars.empty()) scalars.back() = scalar;
    return call_method(driver, 1, scalars, bytes.data(), bytes.size(), 0).ret;
  };
  const int before = scaler::transfers;
  std::string transfer(0x1b0, 0);
  strcpy(g_exe_path, "/usr/libexec/backboardd");
  expect("CPU-only backboardd", call(0, transfer), 0);
  gpu::available = true;
  expect("record-only backboardd stays on CPU", call(0, transfer), 0);
  expect("record-only still rejects shared events", call(event, transfer), unsupported);
  gpu::hosted = true;
  expect("live Metal backboardd falls back", call(0, transfer), unsupported);
  gpu::hosted = false;
  expect("exited host allows event-free CPU transfer", call(0, transfer), 0);
  expect("exited host still rejects shared events", call(event, transfer), unsupported);
  expect("unsupported extended transfer", call(0, transfer + "more"), unsupported);
  expect("event in final scalar slot", call(event, transfer, 16), unsupported);
  expect("oversized scalar list rejected", call(0, transfer, 17), unsupported);
  gpu::hosted = true;
  gpu::excluded = true;
  expect("excluded backboardd stays on CPU", call(0, transfer), 0);
  gpu::excluded = false;
  strcpy(g_exe_path, "/usr/libexec/backboardd-helper");
  expect("only exact basename matches", call(0x4001, transfer), 0);
  expect("scalar GPU event", call(event, transfer), unsupported);
  memcpy(transfer.data() + 0x1ac, &event, 4);
  expect("last in-band GPU event", call(0, transfer), unsupported);
  expect("only supported requests reached CPU scaler", scaler::transfers - before, 5);
  gpu::hosted = false;
  gpu::available = false;
  g_exe_path[0] = 0;
}

static void* alloc_guest_ool(size_t size) {
  for (uint64_t hint : {0x200000000ull, 0x300000000ull, 0x400000000ull}) {
    void* p = mmap(reinterpret_cast<void*>(hint), size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) continue;
    if (vm::range_in_guest(reinterpret_cast<uint64_t>(p), size)) return p;
    munmap(p, size);
  }
  return nullptr;
}

static void test_gpu_pci_ids() {
  std::string match, plane, ask_vendor, ask_device;
  putCStr(match, "<dict><key>IOProviderClass</key><string>IOAcceleratorES</string></dict>");
  putCStr(plane, "IOService");
  putCStr(ask_vendor, "vendor-id");
  put32(ask_vendor, 16);
  putCStr(ask_device, "device-id");
  put32(ask_device, 16);

  const auto iter = ask_port(2804, mig::Kobj::kIoObject, 0, match);
  const auto accel = ask_port(2802, mig::Kobj::kIoIterator, iter);
  expect("GPU accelerator entry", accel != ~0ull, 1);
  if (accel == ~0ull) return;

  const auto piter = ask_port(2814, mig::Kobj::kIoObject, accel, plane);
  const auto parent = ask_port(2802, mig::Kobj::kIoIterator, piter);
  expect("GPU parent entry", parent != ~0ull, 1);
  if (parent == ~0ull) return;

  std::string reply;
  expect("GPU parent class", ask(2800, static_cast<uint32_t>(parent), "", &reply), 0);
  expect("GPU parent class is AppleARMIODevice", cstrFrom(reply) == "AppleARMIODevice", 1);
  expect("GPU parent vendor-id", ask(2812, static_cast<uint32_t>(parent), ask_vendor, &reply), 0);
  expect("GPU parent vendor-id bytes",
         reply.size() >= 8 && u32At(reply, 0) == 4 && u32At(reply, 4) == 0x5143u, 1);
  expect("GPU parent device-id", ask(2812, static_cast<uint32_t>(parent), ask_device, &reply), 0);
  expect("GPU parent device-id bytes",
         reply.size() >= 8 && u32At(reply, 0) == 4 && u32At(reply, 4) == 0x44050a31u, 1);

  std::string hid_match;
  putCStr(hid_match, "<dict><key>IOProviderClass</key><string>IOHIDResource</string></dict>");
  const auto hiter = ask_port(2804, mig::Kobj::kIoObject, 0, hid_match);
  const auto hid = ask_port(2802, mig::Kobj::kIoIterator, hiter);
  if (hid != ~0ull) {
    constexpr int32_t noResources = static_cast<int32_t>(0xe00002be);
    constexpr int32_t notFound = static_cast<int32_t>(0xe00002f0);
    expect("sibling IOHIDResource lacks vendor-id",
           ask(2812, static_cast<uint32_t>(hid), ask_vendor, &reply), noResources);
    std::string search_vendor;
    putCStr(search_vendor, "IOService");
    putCStr(search_vendor, "vendor-id");
    put32(search_vendor, 3);  // kIORegistryIterateRecursively | kIORegistryIterateParents
    expect("sibling IOHIDResource upward search lacks vendor-id",
           ask(2879, static_cast<uint32_t>(hid), search_vendor, &reply), notFound);
  }
}

// Run in a child before the parent loads its GPU-less registry.
static void test_gpu_methods() {
  std::string match, type;
  putCStr(match, "<dict><key>IOProviderClass</key><string>IOAcceleratorES</string></dict>");
  put32(type, gpu::kBundleClient);
  const auto iter = ask_port(2804, mig::Kobj::kIoObject, 0, match);
  const auto node = ask_port(2802, mig::Kobj::kIoIterator, iter);
  const auto conn = ask_port(2862, mig::Kobj::kIoObject, node, type);
  expect("open GPU client", conn != ~0ull, 1);
  if (conn == ~0ull) return;
  auto check = [](const char* label, const mig::ReplySpec& reply, const std::string& want) {
    expect(label, !reply.ret && std::string(reply.payload.begin(), reply.payload.end()) == want, 1);
  };
  check("no GPU scalars", call_method(conn, 0, {}, nullptr, 0, 0), std::string(16, 0));
  std::vector<uint64_t> words(16);
  words.front() = 0x123456789abcdef0ull;
  words.back() = 0xfedcba9876543210ull;
  std::string want;
  putInband(want, "\1\2\3", 3);
  put32(want, 16);
  for (auto v : words) put64(want, v);
  put64(want, 0);
  check("GPU reply padding and scalar limit", call_method(conn, 0, words, nullptr, 0, 4096, 17), want);
  auto* dst = static_cast<char*>(alloc_guest_ool(4));
  expect("guest memory for GPU reply", dst != nullptr, 1);
  if (dst) {
    dst[3] = 4;
    std::string ool(8, 0);
    put64(ool, 3);
    check("async GPU reply out of line",
          call_method(conn, 0, {}, nullptr, 0, 0, 0, reinterpret_cast<uint64_t>(dst), 4, true), ool);
    expect("only the GPU result is written", memcmp(dst, "\1\2\3\4", 4), 0);
    munmap(dst, 4);
  }
  words.push_back(1);
  expect("oversized GPU input reaches method intact", call_method(conn, 0, words, nullptr, 0, 0).ret, -1);

  want.clear();
  put32(want, 0);
  put32(want, 2);
  put64(want, 7);
  put64(want, 42);
  put64(want, 0);
  check("GPU event scalars", call_method(gpu::kEventPortTag | 7, 11, {1, 2, 42}, nullptr, 0, 0, 2), want);

  std::string dev_type;
  put32(dev_type, 0x00010001u);  // IOGPU device client with options in upper bits
  const auto dev_conn = ask_port(2862, mig::Kobj::kIoObject, node, dev_type);
  expect("open IOGPU device client", dev_conn != ~0ull, 1);
  if (dev_conn != ~0ull) {
    constexpr uint64_t unsupported = 0xE00002C7ull;
    const uint64_t ok_args[8] = {0x2000u + dev_conn, 13, 0};
    expect("IOGPU background role trap succeeds", iokit::user_client_trap(ok_args) == 0 ? 1 : 0, 1);
    expect("IOGPU trap forwarded connect type and index",
           gpu::last_trap_type == 0x00010001u && gpu::last_trap_index == 13 ? 1 : 0, 1);
    const uint64_t bad_idx[8] = {0x2000u + dev_conn, 99, 0};
    expect("IOGPU unknown trap index unsupported",
           iokit::user_client_trap(bad_idx) == unsupported ? 1 : 0, 1);
    const uint64_t bundle_trap[8] = {0x2000u + conn, 13, 0};
    expect("RGFX bundle client rejects IOGPU trap",
           iokit::user_client_trap(bundle_trap) == unsupported ? 1 : 0, 1);
  }
}

template <typename Fn>
static std::string capture_missing_log(Fn&& fn, bool& ok) {
  ok = false;
  int pfd[2] = {-1, -1};
  if (pipe(pfd) != 0) return {};
  const int saved_fd = dup(kLogFd);
  if (dup2(pfd[1], kLogFd) < 0) {
    close(pfd[0]);
    close(pfd[1]);
    if (saved_fd >= 0) close(saved_fd);
    return {};
  }
  close(pfd[1]);
  const uint32_t saved_mask = g_log_mask;
  g_log_mask = static_cast<uint32_t>(Log::kMissing);
  fn();
  g_log_mask = saved_mask;
  if (saved_fd >= 0) {
    dup2(saved_fd, kLogFd);
    close(saved_fd);
  } else {
    close(kLogFd);
  }
  std::string out;
  char buf[1024];
  for (;;) {
    ssize_t n = read(pfd[0], buf, sizeof buf);
    if (n <= 0) break;
    out.append(buf, static_cast<size_t>(n));
  }
  close(pfd[0]);
  ok = true;
  return out;
}

// A package's daemon, as iokit_package.h has it speak: it refuses clients of type 7, and of
// its methods 1 answers with what it was given turned around, 2 with an error of its own,
// 3 by going away and 4 with more than was asked for.
static constexpr int32_t kPackageRefusal = static_cast<int32_t>(0xe00002c1);  // kIOReturnNotPrivileged
static constexpr int32_t kPackageError = static_cast<int32_t>(0xe00002bc);    // kIOReturnError
static std::atomic<int> g_package_clients{0}, g_package_ended{0};

static void package_daemon_client(int fd) {
  using namespace iokit_package;
  bool opened = false;
  for (;;) {
    Header h;
    if (!recv_all(fd, &h, sizeof h) || h.magic != kMagic || h.scalars > kMaxScalars || h.bytes > kMaxBytes) break;
    std::vector<uint64_t> scalars(h.scalars);
    std::string bytes(h.bytes, 0);
    if (!recv_all(fd, scalars.data(), 8 * scalars.size()) || !recv_all(fd, bytes.data(), bytes.size())) break;
    Answer a = {kMagic, 0, 0, 0};
    std::vector<uint64_t> out_scalars;
    std::string out_bytes;
    if (h.kind == kOpen && !opened) {
      opened = true;
      if (bytes != "org_example_Driver" || h.pid != 4242) a.result = kPackageError;
      else if (h.code == 7) a.result = kPackageRefusal;
      else ++g_package_clients;
    } else if (h.kind == kMethod && opened && h.code == 1) {
      out_scalars.assign(scalars.rbegin(), scalars.rend());
      out_scalars.resize(std::min<size_t>(out_scalars.size(), h.scalars_wanted));
      out_bytes.assign(bytes.rbegin(), bytes.rend());
      out_bytes.resize(std::min<size_t>(out_bytes.size(), h.bytes_wanted));
    } else if (h.kind == kMethod && opened && h.code == 2) {
      a.result = kPackageError;
    } else if (h.kind == kMethod && opened && h.code == 4) {
      out_bytes.assign(size_t{h.bytes_wanted} + 1, 'x');
    } else {
      break;  // method 3, and whatever is not the protocol
    }
    a.scalars = static_cast<uint32_t>(out_scalars.size());
    a.bytes = static_cast<uint32_t>(out_bytes.size());
    if (!send_all(fd, &a, sizeof a) || !send_all(fd, out_scalars.data(), 8 * out_scalars.size()) ||
        !send_all(fd, out_bytes.data(), out_bytes.size()))
      break;
  }
  close(fd);
  ++g_package_ended;
}

static void test_package_exchange_eof() {
  using namespace iokit_package;
  std::vector<uint64_t> oscal;
  std::vector<uint8_t> obytes;

  // Clean EOF before the answer header must report kNotAttached even with stale errno == EAGAIN.
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0) {
    shutdown(sv[1], SHUT_WR);
    bool broken = false;
    errno = EAGAIN;
    const int32_t ret = exchange(sv[0], kMethod, 1, 1, {}, "", 0, 0, &oscal, &obytes, &broken);
    expect("package EOF on header ignores stale EAGAIN", ret == kNotAttached && broken ? 1 : 0, 1);
    close(sv[0]);
    close(sv[1]);
  } else {
    expect("package EOF header socketpair", -1, 0);
  }

  // Clean EOF after the answer header (truncated payload) must also report kNotAttached.
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0) {
    const Answer hdr = {kMagic, 0, 0, 8};
    const bool sent = send_all(sv[1], &hdr, sizeof hdr);
    shutdown(sv[1], SHUT_WR);
    bool broken = false;
    errno = EAGAIN;
    const int32_t ret = exchange(sv[0], kMethod, 1, 1, {}, "", 0, 8, &oscal, &obytes, &broken);
    expect("package EOF on payload ignores stale EAGAIN",
           sent && ret == kNotAttached && broken ? 1 : 0, 1);
    close(sv[0]);
    close(sv[1]);
  } else {
    expect("package EOF payload socketpair", -1, 0);
  }

  // A real SO_RCVTIMEO timeout must still report kTimeout.
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0) {
    const timeval short_timeout = {0, 10000};
    setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &short_timeout, sizeof short_timeout);
    bool broken = false;
    errno = 0;
    const int32_t ret = exchange(sv[0], kMethod, 1, 1, {}, "", 0, 0, &oscal, &obytes, &broken);
    expect("package receive timeout reports kTimeout", ret == kTimeout && broken ? 1 : 0, 1);
    close(sv[0]);
    close(sv[1]);
  } else {
    expect("package timeout socketpair", -1, 0);
  }
}

static volatile sig_atomic_t g_pkg_alarms;
static void on_pkg_alarm(int) { g_pkg_alarms = g_pkg_alarms + 1; }

static void test_package_exchange_deadline() {
  using namespace iokit_package;
  std::vector<uint64_t> oscal;
  std::vector<uint8_t> obytes;
  struct sigaction prev{}, sa{};
  sa.sa_handler = on_pkg_alarm;
  if (sigaction(SIGALRM, &sa, &prev) != 0) {
    expect("package deadline sigaction", -1, 0);
    return;
  }

  auto set_alarm = [](int ms) {
    itimerval it{};
    it.it_value.tv_usec = ms * 1000;
    it.it_interval.tv_usec = ms * 1000;
    setitimer(ITIMER_REAL, &it, nullptr);
  };

  // 1. Fragmented answer header + payload survives repeated EINTR.
  int sv[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0) {
    const Answer hdr = {kMagic, 0, 0, 4};
    const uint8_t payload[4] = {'o', 'k', '!', '!'};
    uint8_t wire[sizeof hdr + sizeof payload];
    memcpy(wire, &hdr, sizeof hdr);
    memcpy(wire + sizeof hdr, payload, sizeof payload);
    std::thread sender([&] {
      for (size_t i = 0; i < sizeof wire; i += 2) {
        usleep(15000);
        ssize_t w = send(sv[1], wire + i, 2, 0);
        (void)w;
      }
    });
    g_pkg_alarms = 0;
    set_alarm(10);
    bool broken = false;
    const int32_t ret = exchange(sv[0], kMethod, 1, 1, {}, "", 0, 4, &oscal, &obytes, &broken, 1500);
    set_alarm(0);
    sender.join();
    expect("package fragmented exchange survives EINTR",
           ret == 0 && !broken && obytes.size() == 4 && memcmp(obytes.data(), payload, 4) == 0 && g_pkg_alarms > 0 ? 1 : 0, 1);
    close(sv[0]);
    close(sv[1]);
  }

  // 2. Repeated EINTR on silent peer still returns kTimeout within the shared budget.
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0) {
    std::mutex mu;
    std::condition_variable cv;
    bool finished = false;
    std::thread watchdog([&] {
      std::unique_lock<std::mutex> lock(mu);
      if (!cv.wait_for(lock, std::chrono::milliseconds(800), [&] { return finished; }))
        shutdown(sv[1], SHUT_RDWR);
    });
    g_pkg_alarms = 0;
    const int64_t t0 = monotonic_us();
    set_alarm(10);
    bool broken = false;
    const int32_t ret = exchange(sv[0], kMethod, 1, 1, {}, "", 0, 0, &oscal, &obytes, &broken, 200);
    set_alarm(0);
    const int64_t elapsed_ms = (monotonic_us() - t0) / 1000;
    {
      std::lock_guard<std::mutex> lock(mu);
      finished = true;
    }
    cv.notify_one();
    watchdog.join();
    expect("package EINTR silence honors deadline",
           ret == kTimeout && broken && g_pkg_alarms > 0 && elapsed_ms >= 150 && elapsed_ms < 800 ? 1 : 0, 1);
    close(sv[0]);
    close(sv[1]);
  }

  // 3. Partial answer read followed by silence recomputes remaining timeout.
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0) {
    std::mutex mu;
    std::condition_variable cv;
    bool finished = false;
    std::thread watchdog([&] {
      std::unique_lock<std::mutex> lock(mu);
      if (!cv.wait_for(lock, std::chrono::milliseconds(800), [&] { return finished; }))
        shutdown(sv[1], SHUT_RDWR);
    });
    std::thread trickle([&] {
      usleep(140000);
      uint8_t byte = 'I';
      ssize_t w = send(sv[1], &byte, 1, 0);
      (void)w;
    });
    const int64_t t0 = monotonic_us();
    bool broken = false;
    const int32_t ret = exchange(sv[0], kMethod, 1, 1, {}, "", 0, 0, &oscal, &obytes, &broken, 260);
    const int64_t elapsed_ms = (monotonic_us() - t0) / 1000;
    {
      std::lock_guard<std::mutex> lock(mu);
      finished = true;
    }
    cv.notify_one();
    watchdog.join();
    trickle.join();
    expect("package trickle read honors deadline",
           ret == kTimeout && broken && elapsed_ms >= 220 && elapsed_ms < 350 ? 1 : 0, 1);
    close(sv[0]);
    close(sv[1]);
  }

  // 4. Socket timeouts are restored after exchange() so reused connections keep their limits.
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0) {
    const timeval orig{0, 350000};
    setsockopt(sv[0], SOL_SOCKET, SO_SNDTIMEO, &orig, sizeof orig);
    setsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &orig, sizeof orig);
    // Read back the kernel-rounded values (Linux rounds timeouts up to jiffies).
    timeval expected_snd{}, expected_rcv{};
    socklen_t len_snd = sizeof expected_snd, len_rcv = sizeof expected_rcv;
    const bool ok_orig_snd = getsockopt(sv[0], SOL_SOCKET, SO_SNDTIMEO, &expected_snd, &len_snd) == 0;
    const bool ok_orig_rcv = getsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &expected_rcv, &len_rcv) == 0;
    const Answer hdr = {kMagic, 0, 0, 0};
    std::thread responder([&] {
      usleep(120000);
      ssize_t w = send(sv[1], &hdr, sizeof hdr, 0);
      (void)w;
      usleep(220000);
      w = send(sv[1], &hdr, sizeof hdr, 0);
      (void)w;
    });
    bool broken = false;
    const int32_t ret1 = exchange(sv[0], kMethod, 1, 1, {}, "", 0, 0, &oscal, &obytes, &broken, 200);
    timeval after_snd{}, after_rcv{};
    len_snd = sizeof after_snd;
    len_rcv = sizeof after_rcv;
    const bool ok_snd = getsockopt(sv[0], SOL_SOCKET, SO_SNDTIMEO, &after_snd, &len_snd) == 0;
    const bool ok_rcv = getsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &after_rcv, &len_rcv) == 0;
    const int32_t ret2 = exchange(sv[0], kMethod, 1, 1, {}, "", 0, 0, &oscal, &obytes, &broken, 1000);
    responder.join();
    expect("package exchange restores socket timeouts on reuse",
           ret1 == 0 && ok_orig_snd && ok_orig_rcv && ok_snd && ok_rcv &&
                   after_snd.tv_sec == expected_snd.tv_sec && after_snd.tv_usec == expected_snd.tv_usec &&
                   after_rcv.tv_sec == expected_rcv.tv_sec && after_rcv.tv_usec == expected_rcv.tv_usec &&
                   ret2 == 0 && !broken
               ? 1
               : 0,
           1);
    close(sv[0]);
    close(sv[1]);
  }

  sigaction(SIGALRM, &prev, nullptr);
}

static void test_package_service(const char* root) {
  constexpr int32_t kUnsupported = static_cast<int32_t>(0xe00002c7);
  std::string match, type0, type7;
  putCStr(match, "<dict><key>IOProviderClass</key><string>org_example_Driver</string></dict>");
  put32(type0, 0);
  put32(type7, 7);
  const uint64_t svc = ask_port(2873, mig::Kobj::kIoObject, 0, match);  // io_service_get_matching_service
  expect("a package's service is matched", svc != ~0ull, 1);
  if (svc == ~0ull) return;
  // A class the system has is not a package's to publish: the fixture's own node still answers.
  std::string taken;
  putCStr(taken, "<dict><key>IOProviderClass</key><string>TestService</string></dict>");
  const uint64_t own = ask_port(2873, mig::Kobj::kIoObject, 0, taken);
  const uint64_t own_conn = own == ~0ull ? ~0ull : ask_port(2862, mig::Kobj::kIoObject, own, type0);
  expect("the system's class stays the system's",
         own_conn == ~0ull ? -1 : call_method(own_conn, 1, {}, nullptr, 0, 0).ret, kUnsupported);

  // No daemon yet: the client is told, at once.
  auto open_ret = [&](const std::string& type) {
    return ask(2862, static_cast<uint32_t>(svc), type, nullptr, mig::Kobj::kIoObject);
  };
  expect("open without its daemon", open_ret(type0), iokit_package::kNotReady);

  const std::string sock = std::string(root) + "/pkg.sock";
  int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  sockaddr_un un = {};
  un.sun_family = AF_UNIX;
  snprintf(un.sun_path, sizeof un.sun_path, "%s", sock.c_str());
  if (listener < 0 || bind(listener, reinterpret_cast<sockaddr*>(&un), sizeof un) != 0 || listen(listener, 8) != 0) {
    // Android's shell user may not make a socket in /data/local/tmp. The app's user may
    // (as it is run with IDROID_TARGET=app), and so may a Linux machine's.
    if (errno == EACCES || errno == EPERM) {
      printf("skip a package's daemon: no socket may be bound in %s\n", root);
      if (listener >= 0) close(listener);
      return;
    }
    expect("the test daemon's socket", -1, 0);
    return;
  }
  std::thread daemon([listener] {
    for (;;) {
      int fd = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd < 0) return;
      std::thread(package_daemon_client, fd).detach();
    }
  });

  expect("the daemon refuses a client", open_ret(type7), kPackageRefusal);
  const uint64_t conn = ask_port(2862, mig::Kobj::kIoObject, svc, type0);
  expect("open a package's service", conn == ~0ull ? -1 : 0, 0);
  if (conn != ~0ull) {
    // (scalars, a structure) in and out, in line.
    mig::ReplySpec r = call_method(conn, 1, {3, 4, 5}, "abc", 3, 16, 2);
    const std::string payload(r.payload.begin(), r.payload.end());
    expect("method of a package's service", r.ret, 0);
    expect("its structure", inbandFrom(payload) == "cba" ? 0 : -1, 0);
    uint64_t first = 0, second = 0;
    if (payload.size() >= 8 + 4 + 16) {
      memcpy(&first, payload.data() + 12, 8);
      memcpy(&second, payload.data() + 20, 8);
    }
    expect("its scalars", u32At(payload, 8) == 2 && first == 5 && second == 4 ? 0 : -1, 0);

    // A structure too large to pass in line, both ways.
    const size_t big = 6000;
    char* in = static_cast<char*>(alloc_guest_ool(big));
    char* out = static_cast<char*>(alloc_guest_ool(big));
    if (in && out) {
      for (size_t i = 0; i < big; ++i) in[i] = static_cast<char>('a' + i % 26);
      r = call_method(conn, 1, {}, nullptr, 0, 0, 0, reinterpret_cast<uint64_t>(out), big, false,
                      reinterpret_cast<uint64_t>(in), big);
      bool turned = r.ret == 0;
      for (size_t i = 0; i < big && turned; ++i) turned = out[i] == in[big - 1 - i];
      expect("a large structure in and out", turned ? 0 : -1, 0);
      const size_t pg = static_cast<size_t>(sysconf(_SC_PAGESIZE));
      const size_t out_span = (big + pg - 1) & ~(pg - 1);
      expect("protect package out buffer PROT_READ", mprotect(out, out_span, PROT_READ), 0);
      expect("package service read-only OOL output returns kIOReturnBadArgument",
             call_method(conn, 1, {}, nullptr, 0, 0, 0, reinterpret_cast<uint64_t>(out), big, false,
                         reinterpret_cast<uint64_t>(in), big)
                 .ret,
             static_cast<int32_t>(0xe00002c2));
      expect("restore package out buffer PROT_READ|PROT_WRITE",
             mprotect(out, out_span, PROT_READ | PROT_WRITE), 0);
    } else {
      expect("guest memory for a large structure", -1, 0);
    }

    expect("the daemon's own error", call_method(conn, 2, {}, nullptr, 0, 0).ret, kPackageError);
    expect("an asynchronous method is not passed on",
           call_method(conn, 1, {}, nullptr, 0, 0, 0, 0, 0, true).ret, kUnsupported);
    expect("more than was asked for", call_method(conn, 4, {}, nullptr, 0, 8).ret, iokit_package::kIPCError);
    expect("after a wrong answer the connection is lost", call_method(conn, 1, {}, nullptr, 0, 0).ret,
           iokit_package::kNotAttached);
  }

  // A daemon that goes away in the middle of a call, and a client that closes.
  const uint64_t second = ask_port(2862, mig::Kobj::kIoObject, svc, type0);
  if (second != ~0ull) {
    expect("the daemon goes away", call_method(second, 3, {}, nullptr, 0, 0).ret, iokit_package::kNotAttached);
    expect("and stays away", call_method(second, 1, {}, nullptr, 0, 0).ret, iokit_package::kNotAttached);
  }
  const uint64_t third = ask_port(2862, mig::Kobj::kIoObject, svc, type0);
  if (third != ~0ull) {
    const int ended = g_package_ended.load();
    expect("close a package's service", ask(2816, static_cast<uint32_t>(third), {}, nullptr, mig::Kobj::kIoConnect), 0);
    for (int i = 0; i < 200 && g_package_ended.load() == ended; ++i) usleep(5000);
    expect("the daemon sees the client's end", g_package_ended.load() > ended ? 0 : -1, 0);
    expect("a closed connection", call_method(third, 1, {}, nullptr, 0, 0).ret, iokit_package::kNotAttached);
  }
  expect("clients the daemon accepted", g_package_clients.load(), 3);

  shutdown(listener, SHUT_RDWR);
  close(listener);
  daemon.join();
  unlink(sock.c_str());
}

static void test_aks_ref_key_dispatch() {
  constexpr int32_t kBadArg = static_cast<int32_t>(0xe00002c2);
  constexpr int32_t kNoSpace = static_cast<int32_t>(0xe00002db);
  constexpr int32_t kUnsupported = static_cast<int32_t>(0xe00002c7);
  constexpr int32_t kNotFound = static_cast<int32_t>(0xe00002f0);
  static constexpr uint8_t kAksTestKey[aks::kMasterKeySize] = {
      0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28, 0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f, 0x30,
      0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f, 0x40,
  };
  aks::set_master_key_for_test(kAksTestKey);

  std::string match, type;
  putCStr(match, "<dict><key>IOProviderClass</key><string>AppleKeyStore</string></dict>");
  put32(type, 0);
  const uint64_t svc = ask_port(2873, mig::Kobj::kIoObject, 0, match);  // io_service_get_matching_service
  const uint64_t aks_conn = svc == ~0ull ? ~0ull : ask_port(2862, mig::Kobj::kIoObject, svc, type);
  expect("AppleKeyStore opened", aks_conn != ~0ull, 1);
  if (aks_conn == ~0ull) return;

  using namespace aks;
  auto der_s = [](const char* s) { std::vector<uint8_t> v; write_utf8(v, s); return v; };
  auto der_i = [](int64_t n) { std::vector<uint8_t> v; write_int(v, n); return v; };
  auto der_o = [](const uint8_t* p, size_t n) { std::vector<uint8_t> v; write_octet(v, p, n); return v; };
  auto der_d = [](std::vector<std::pair<const char*, std::vector<uint8_t>>> kvs) {
    std::vector<std::vector<uint8_t>> es;
    for (const auto& kv : kvs) es.push_back(make_dict_entry(kv.first, kv.second.data(), kv.second.size()));
    std::vector<uint8_t> out;
    write_dict(out, std::move(es));
    return out;
  };
  const auto ed = der_d({{"acl", der_d({{"dacl", {0x01, 0x01, 0xff}}})}});
  const auto create_in = der_d({{"o", der_s("oc")}, {"bc", der_i(10)}, {"kt", der_i(0)}, {"ed", ed}});

  // Async rejection, bad argument checks, and undersized inband output
  expect("AKS selector 43 async returns kIOReturnUnsupported",
         call_method(aks_conn, 43, {0}, create_in.data(), create_in.size(), 1024, 0, 0, 0, true).ret,
         kUnsupported);
  expect("AKS selector 43 missing keybag scalar returns kIOReturnBadArgument",
         call_method(aks_conn, 43, {}, create_in.data(), create_in.size(), 1024).ret, kBadArg);
  expect("AKS selector 43 empty input returns kIOReturnBadArgument",
         call_method(aks_conn, 43, {0}, nullptr, 0, 1024).ret, kBadArg);
  expect("AKS selector 43 short inband returns kIOReturnNoSpace",
         call_method(aks_conn, 43, {0}, create_in.data(), create_in.size(), 8).ret, kNoSpace);

  // Inband create + OOL encrypt + OOL decrypt round-trip (libaks uses 32 KiB OOL output)
  auto c_rep = call_method(aks_conn, 43, {0}, create_in.data(), create_in.size(), 1024);
  expect("AKS selector 43 inband create succeeds", c_rep.ret, 0);
  uint32_t blob_len = 0;
  if (c_rep.payload.size() >= 4) memcpy(&blob_len, c_rep.payload.data(), 4);
  if (c_rep.ret != 0 || 4 + blob_len > c_rep.payload.size()) {
    expect("AKS selector 43 create payload well-formed", 0, 1);
    return;
  }
  std::vector<uint8_t> blob(c_rep.payload.begin() + 4, c_rep.payload.begin() + 4 + blob_len);

  void* ool = alloc_guest_ool(0x8000);
  expect("guest OOL buffer mapped inside guest range", ool != nullptr, 1);

  const uint8_t secret[] = "BITWARDEN_BULK_KEY_32BYTES_TEST!";
  const auto enc_in = der_d({{"o", der_s("oe")}, {"rk", blob}, {"d", der_o(secret, 32)}});
  expect("AKS selector 43 short OOL returns kIOReturnNoSpace",
         call_method(aks_conn, 43, {0}, enc_in.data(), enc_in.size(), 0, 0,
                     ool ? reinterpret_cast<uint64_t>(ool) : 0x200000000ull, 8)
             .ret,
         kNoSpace);
  expect("AKS selector 43 null OOL address with non-zero size returns kIOReturnBadArgument",
         call_method(aks_conn, 43, {0}, enc_in.data(), enc_in.size(), 0, 0, 0, 0x8000).ret, kBadArg);
  expect("AKS selector 43 non-guest OOL address returns kIOReturnBadArgument",
         call_method(aks_conn, 43, {0}, enc_in.data(), enc_in.size(), 0, 0, 0x1000ull, 0x8000).ret,
         kBadArg);

  // OOL input validation: pass valid inband alongside invalid OOL inputs so rejection is
  // distinguished from silently ignoring bad OOL input fields.
  expect("AKS selector 43 null OOL input returns kIOReturnBadArgument",
         call_method(aks_conn, 43, {0}, create_in.data(), create_in.size(), 1024, 0, 0, 0, false, 0, 16)
             .ret,
         kBadArg);
  expect("AKS selector 43 non-guest OOL input returns kIOReturnBadArgument",
         call_method(aks_conn, 43, {0}, create_in.data(), create_in.size(), 1024, 0, 0, 0, false,
                     0x1000ull, 16)
             .ret,
         kBadArg);
  expect("AKS selector 43 oversized OOL input returns kIOReturnBadArgument",
         call_method(aks_conn, 43, {0}, create_in.data(), create_in.size(), 1024, 0, 0, 0, false,
                     ool ? reinterpret_cast<uint64_t>(ool) : 0x200000000ull, (64ull << 20) + 1)
             .ret,
         kBadArg);

  if (ool) {
    // Fault-safe guest memory checks: PROT_NONE OOL input and PROT_READ OOL output fail cleanly
    expect("protect OOL buffer PROT_NONE", mprotect(ool, 0x8000, PROT_NONE), 0);
    expect("AKS selector 43 inaccessible OOL input returns kIOReturnBadArgument",
           call_method(aks_conn, 43, {0}, create_in.data(), create_in.size(), 1024, 0, 0, 0, false,
                       reinterpret_cast<uint64_t>(ool), 16)
               .ret,
           kBadArg);
    expect("protect OOL buffer PROT_READ", mprotect(ool, 0x8000, PROT_READ), 0);
    expect("AKS selector 43 read-only OOL output returns kIOReturnBadArgument",
           call_method(aks_conn, 43, {0}, enc_in.data(), enc_in.size(), 0, 0,
                       reinterpret_cast<uint64_t>(ool), 0x8000)
               .ret,
           kBadArg);
    expect("restore OOL buffer PROT_READ|PROT_WRITE", mprotect(ool, 0x8000, PROT_READ | PROT_WRITE), 0);

    // Valid guest OOL input create round-trip
    memcpy(ool, create_in.data(), create_in.size());
    auto ool_in_rep = call_method(aks_conn, 43, {0}, nullptr, 0, 1024, 0, 0, 0, false,
                                  reinterpret_cast<uint64_t>(ool), create_in.size());
    uint32_t ool_in_blob_len = 0;
    if (ool_in_rep.payload.size() >= 4) memcpy(&ool_in_blob_len, ool_in_rep.payload.data(), 4);
    expect("AKS selector 43 valid guest OOL input create succeeds",
           ool_in_rep.ret == 0 && ool_in_blob_len > 0 && 4 + ool_in_blob_len <= ool_in_rep.payload.size(), 1);

    auto e_rep = call_method(aks_conn, 43, {0}, enc_in.data(), enc_in.size(), 0, 0,
                             reinterpret_cast<uint64_t>(ool), 0x8000);
    uint64_t e_ool_len = 0;
    if (e_rep.payload.size() >= 16) memcpy(&e_ool_len, e_rep.payload.data() + e_rep.payload.size() - 8, 8);
    expect("AKS selector 43 OOL encrypt succeeds", e_rep.ret == 0 && e_ool_len > 32 && e_ool_len <= 0x8000, 1);

    if (e_rep.ret == 0 && e_ool_len > 32 && e_ool_len <= 0x8000) {
      std::vector<uint8_t> cipher(static_cast<uint8_t*>(ool), static_cast<uint8_t*>(ool) + e_ool_len);
      const auto dec_in = der_d({{"o", der_s("od")}, {"rk", blob}, {"d", cipher}});
      auto d_rep = call_method(aks_conn, 43, {0}, dec_in.data(), dec_in.size(), 0, 0,
                               reinterpret_cast<uint64_t>(ool), 0x8000);
      uint64_t d_ool_len = 0;
      if (d_rep.payload.size() >= 16) memcpy(&d_ool_len, d_rep.payload.data() + d_rep.payload.size() - 8, 8);
      DerView plain;
      expect("AKS selector 43 OOL decrypt recovers exact plaintext",
             d_rep.ret == 0 && d_ool_len <= 0x8000 &&
                 read_exact_tlv({static_cast<uint8_t*>(ool), static_cast<size_t>(d_ool_len)}, kTagOctet, plain) &&
                 plain.len == 32 && memcmp(plain.data, secret, 32) == 0,
             1);
    }
    munmap(ool, 0x8000);
  }

  // Verify --log missing redacts raw body bytes on AppleKeyStore selectors 10, 11, and 43
  {
    bool cap_ok = false;
    const uint8_t wrap_secret[16] = {'S', 'E', 'C', 'R', 'E', 'T', '_', 'A',
                                     'K', 'S', '1', '0', 'K', 'E', 'Y', '!'};
    std::vector<uint8_t> unwrap_in;
    int32_t w_ret = -1, u_ret = -1, e43_ret = -1;
    std::string logged = capture_missing_log(
        [&] {
          auto w_rep = call_method(aks_conn, 10, {0, 10, 0}, wrap_secret, sizeof wrap_secret, 128, 1);
          w_ret = w_rep.ret;
          if (w_rep.ret == 0 && w_rep.payload.size() >= 4) {
            uint32_t wlen = 0;
            memcpy(&wlen, w_rep.payload.data(), 4);
            if (4 + wlen <= w_rep.payload.size())
              unwrap_in.assign(w_rep.payload.begin() + 4, w_rep.payload.begin() + 4 + wlen);
          }
          if (!unwrap_in.empty())
            u_ret = call_method(aks_conn, 11, {0, 10}, unwrap_in.data(), unwrap_in.size(), 128, 0).ret;
          e43_ret = call_method(aks_conn, 43, {0}, enc_in.data(), enc_in.size(), 1024).ret;
        },
        cap_ok);
    expect("AKS log capture pipe succeeded", cap_ok, 1);
    expect("AKS wrap/unwrap/ref-key calls under --log missing succeeded",
           w_ret == 0 && u_ret == 0 && e43_ret == 0, 1);
    expect("AKS selectors 10/11/43 redact raw body bytes in --log missing",
           logged.find("io_connect_method body") == std::string::npos &&
               logged.find("53 45 43 52 45 54") == std::string::npos &&
               logged.find("42 49 54 57 41 52") == std::string::npos &&
               logged.find("AppleKeyStore type 0 selector 10") != std::string::npos &&
               logged.find("AppleKeyStore type 0 selector 11") != std::string::npos &&
               logged.find("AppleKeyStore type 0 selector 43") != std::string::npos,
           1);
    expect("AKS selector 10 wraps 16B key to 24B ciphertext without leaking plaintext",
           unwrap_in.size() == 24 &&
               memmem(unwrap_in.data(), unwrap_in.size(), wrap_secret, sizeof wrap_secret) == nullptr,
           1);
    expect("AKS selector 11 rejects mismatched keybag handle",
           call_method(aks_conn, 11, {1, 10}, unwrap_in.data(), unwrap_in.size(), 128, 0).ret, kBadArg);
    expect("AKS selector 10 rejects kKeyClassAkpu with kIOReturnNotFound",
           call_method(aks_conn, 10, {0, aks::kKeyClassAkpu, 0}, wrap_secret, sizeof wrap_secret, 128, 1).ret,
           kNotFound);
    expect("AKS selector 11 rejects kKeyClassAkpu with kIOReturnNotFound",
           call_method(aks_conn, 11, {0, aks::kKeyClassAkpu}, unwrap_in.data(), unwrap_in.size(), 128, 0).ret,
           kNotFound);
  }

  // Unknown AKS selector 43 op and non-symmetric key type return kIOReturnUnsupported
  const auto bad_op = der_d({{"o", der_s("osgn")}});
  expect("AKS selector 43 unknown op returns kIOReturnUnsupported",
         call_method(aks_conn, 43, {0}, bad_op.data(), bad_op.size(), 256).ret, kUnsupported);
  const auto ec_create = der_d({{"o", der_s("oc")}, {"bc", der_i(13)}, {"kt", der_i(4)}});
  expect("AKS selector 43 non-symmetric key type returns kIOReturnUnsupported",
         call_method(aks_conn, 43, {0}, ec_create.data(), ec_create.size(), 256).ret, kUnsupported);
}

// The directory main() made for this run: tmpfile() would look for Android's, which the
// Linux machine that runs this static binary does not have.
static const char* g_scratch;

// io_connect_method with a struct in and room for `room` bytes out.
static bool acm_serve(uint64_t conn, const std::string& command, uint32_t room, mig::ReplySpec& out) {
  std::string rq_data;
  put32(rq_data, 0);  // selector
  put32(rq_data, 0);  // no scalars
  put32(rq_data, static_cast<uint32_t>(command.size()));
  rq_data += command;
  while (rq_data.size() & 3) rq_data.push_back(0);
  rq_data.append(16, 0);  // no out-of-line input
  put32(rq_data, room);
  put32(rq_data, 0);      // no scalar output
  rq_data.append(16, 0);  // no out-of-line output
  mig::Request rq{};
  rq.id = 2865;
  rq.kobj_data = conn;
  rq.data = rq.body = reinterpret_cast<const uint8_t*>(rq_data.data());
  rq.data_size = static_cast<uint32_t>(rq_data.size());
  rq.size = 24 + rq.data_size;
  return iokit::serve(mig::Kobj::kIoConnect, rq, out);
}

// The same with the log taken: the request's body must not be in it, and a reply never exceeds
// the room.
static int32_t acm_call(uint64_t conn, const std::string& command, uint32_t room,
                        std::string& reply, std::string& logged) {
  mig::ReplySpec out;
  char name[path::kMax];
  snprintf(name, sizeof name, "%s/log.XXXXXX", g_scratch);
  const int capture_fd = mkstemp(name);
  FILE* capture = capture_fd < 0 ? nullptr : fdopen(capture_fd, "w+");
  if (!capture) return 0x7fffffff;
  unlink(name);
  const int saved_fd = dup(kLogFd);
  const uint32_t saved_mask = g_log_mask;
  dup2(fileno(capture), kLogFd);
  g_log_mask = static_cast<uint32_t>(Log::kMissing);
  const bool served = acm_serve(conn, command, room, out);
  g_log_mask = saved_mask;
  dup2(saved_fd, kLogFd);
  close(saved_fd);
  logged.clear();
  rewind(capture);
  char buf[512];
  for (size_t n; (n = fread(buf, 1, sizeof buf, capture)) > 0;) logged.append(buf, n);
  fclose(capture);
  reply.assign(out.payload.begin(), out.payload.end());
  return served ? out.ret : 0x7fffffff;
}

// On a Mac the service is there too (the authorization sheet needs it), its contexts have a
// seed, and what is not satisfied names no passcode (kernel/acm_password.h).
static void test_mac_credential_manager() {
  std::string match, type;
  putCStr(match, "<dict><key>IOProviderClass</key><string>AppleCredentialManager</string></dict>");
  put32(type, 0);
  const uint64_t node = ask_port(2802, mig::Kobj::kIoIterator, ask_port(2804, mig::Kobj::kIoObject, 0, match));
  const uint64_t conn = ask_port(2862, mig::Kobj::kIoObject, node, type);
  expect("open a Mac's credential manager", node != ~0ull && conn != ~0ull, 1);
  if (node == ~0ull || conn == ~0ull) return;
  std::string reply, logged;
  auto command = [](uint8_t id) { return std::string("DRCS") + static_cast<char>(id) + std::string("\0\0\x02", 3); };
  expect("create a context", acm_call(conn, command(0x24), 21, reply, logged), 0);
  const std::string context = reply.substr(4, 16);
  std::string seed = command(0x29) + context;
  put32(seed, 0x0d);
  seed.push_back(0);
  expect("its seed", acm_call(conn, seed, 128, reply, logged), 0);
  expect("of 32 bytes", u32At(reply, 0), 32);
  std::string pool = command(0x19);
  put32(pool, 0x45);
  expect("the pool of contexts", acm_call(conn, pool, 18, reply, logged), 0);
  expect("has room", static_cast<uint8_t>(reply[4]), 32);
  const std::string policy = command(0x03) + context + std::string("DeviceOwnerAuthentication\0", 26);
  expect("a policy without a password", acm_call(conn, policy, 64, reply, logged), 0);
  expect("is not satisfied and names no requirement",
         u32At(reply, 0) == 64 && reply.substr(4, 64) == std::string(64, '\0'), 1);

  // An administrator, whose password is "correct horse" (admin_record.h).
  std::string dir = g_scratch;
  for (const char* part : {"/private", "/var", "/db", "/dslocal", "/nodes", "/Default"})
    mkdir((dir += part).c_str(), 0755);
  auto record = [&](const char* folder, const char* name, const char* hex) {
    mkdir((dir + folder).c_str(), 0755);
    const auto bytes = unhex(hex);
    FILE* f = fopen((dir + folder + name).c_str(), "wb");
    const bool written = f && fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    if (f) fclose(f);
    return written;
  };
  expect("a Mac's local accounts",
         record("/groups", "/admin.plist", kGroup) && record("/users", "/user.plist", kRecord), 1);
  // Its seed and the context's id seal a password as the sheet's client does.
  const std::string seed_bytes = [&] {
    acm_call(conn, seed, 128, reply, logged);
    return inbandFrom(reply);
  }();
  auto give = [&](const std::string& password) {
    uint8_t key[32];
    acm::transport_key(reinterpret_cast<const uint8_t*>(seed_bytes.data()),
                       reinterpret_cast<const uint8_t*>(context.data()), key);
    std::string sealed(1 + 16 + password.size() + 16, '\x5a');
    sealed[0] = 2;
    uint8_t* at = reinterpret_cast<uint8_t*>(sealed.data());
    aks::crypto::aes256_gcm(key, at + 1, 16, reinterpret_cast<const uint8_t*>(password.data()),
                            password.size(), false, at + 17, at + 17 + password.size());
    std::string request = command(0x28) + context;
    put32(request, 7);
    put32(request, static_cast<uint32_t>(sealed.size()));
    return request + sealed;
  };
  auto satisfied = [&] {
    std::string answer, ignored;
    return acm_call(conn, policy, 64, answer, ignored) == 0 && u32At(answer, 4) == 1;
  };
  // Whatever its length, a password leaves the same lines in the log.
  std::string first;
  for (const char* wrong : {"x", "a wrong one", "a wrong one, and so long that no line could hide it"}) {
    expect("a wrong password", acm_call(conn, give(wrong), 0, reply, logged), 0);
    expect("satisfies nothing", satisfied(), 0);
    expect("is logged as refused", logged.find("refuses a password") != std::string::npos, 1);
    if (first.empty()) first = logged;
    expect("and its length is not", logged == first, 1);
  }
  expect("an administrator's", acm_call(conn, give("correct horse"), 0, reply, logged), 0);
  expect("satisfies the policy", satisfied(), 1);
  expect("no descriptor is left pending", trap::g_pending_opens.empty(), 1);
  std::string back = command(0x29) + context, shorter, longer;
  put32(back, 7);
  back.push_back(0);
  expect("it is read back", acm_call(conn, back, 128, reply, shorter), 0);
  expect("sealed", u32At(reply, 0), 33 + 13);
  expect("with no size in the log either",
         acm_call(conn, back, 256, reply, longer) == 0 && shorter == longer, 1);

  // The contexts are of the program that made them. A child has none of its parent's, also
  // where another thread of the parent's was at them as it forked.
  auto child_starts_empty = [&] {
    fflush(stdout);
    trap::g_open_lock.lock();  // as proc::fork does (open_before_fork)
    pid_t child = fork();
    if (child == 0) trap::g_pending_opens.clear();
    trap::g_open_lock.unlock();
    if (child == 0) {
      alarm(10);  // for a lock no one here gives back
      shm::reset_after_fork();
      iokit::reset_after_fork();
      if (satisfied()) _exit(1);
      std::string answer, ignored;
      // It can make its own.
      if (acm_call(conn, command(0x24), 21, answer, ignored) != 0) _exit(2);
      std::string own = command(0x29) + answer.substr(4, 16);
      put32(own, 0x0d);
      own.push_back(0);
      _exit(acm_call(conn, own, 128, answer, ignored) == 0 && u32At(answer, 0) == 32 ? 0 : 3);
    }
    int status = 0;
    return child > 0 && waitpid(child, &status, 0) == child ? status : -1;
  };
  expect("a child has none of its parent's contexts", child_starts_empty(), 0);
  std::atomic<bool> stop{false};
  std::thread busy([&] {
    const std::string wrong = give("wrong");
    while (!stop) {
      mig::ReplySpec out;
      acm_serve(conn, wrong, 0, out);
    }
  });
  int statuses = 0;
  for (int i = 0; i < 20; ++i) statuses |= child_starts_empty();
  stop = true;
  busy.join();
  expect("nor waits for a thread of its parent's", statuses, 0);
  acm_call(conn, give("correct horse"), 0, reply, logged);
  expect("the parent keeps its own", satisfied(), 1);
  // As execve and POSIX_SPAWN_SETEXEC do for the image they start.
  iokit::forget_credentials();
  expect("a new image has none", satisfied(), 0);
  // One image after another in the same process leaves nothing behind.
  auto next_image = [&] {
    mig::ReplySpec out;
    acm_serve(conn, command(0x24), 21, out);
    iokit::forget_credentials();
  };
  next_image();
  const long live = g_live_objects;
  for (int i = 0; i < 100; ++i) next_image();
  expect("nor is anything of theirs kept", g_live_objects - live < 50, 1);
}

static void test_credential_manager() {
  std::string match, type;
  putCStr(match, "<dict><key>IOProviderClass</key><string>AppleCredentialManager</string></dict>");
  put32(type, 0);
  const uint64_t node = ask_port(2802, mig::Kobj::kIoIterator, ask_port(2804, mig::Kobj::kIoObject, 0, match));
  const uint64_t conn = ask_port(2862, mig::Kobj::kIoObject, node, type);
  if (node == ~0ull || conn == ~0ull) {
    expect("open the credential manager", 0, 1);
    return;
  }
  std::string reply, logged;
  auto command = [](uint8_t id) { return std::string("DRCS") + static_cast<char>(id) + std::string("\0\0\x02", 3); };
  expect("add credential", acm_call(conn, command(0x05) + "SECRETMARKER", 0, reply, logged), 0);
  expect("its command id is logged", logged.find("ACM command 0x5") != std::string::npos, 1);
  expect("its body is not", logged.find("53 45 43 52 45 54") != std::string::npos ||
                                logged.find("SECRET") != std::string::npos, 0);
  for (uint8_t id : {0x19, 0x29}) {
    expect("no room for a value", acm_call(conn, command(id), 2, reply, logged),
           static_cast<int32_t>(0xe00002db));  // kIOReturnNoSpace
    expect("room for a value", acm_call(conn, command(id), 4, reply, logged), 0);
  }
  auto env_req = [&](uint32_t var) {
    std::string req = command(0x19);
    put32(req, var);
    return req;
  };
  for (uint32_t var : {16u, 20u}) {
    expect("absent macOS preboot env var", acm_call(conn, env_req(var), 128, reply, logged),
           static_cast<int32_t>(0xe00002f0));  // kIOReturnNotFound
  }
  expect("other env var returns zero", acm_call(conn, env_req(69), 128, reply, logged), 0);

  constexpr int32_t kBadArg = static_cast<int32_t>(0xe00002c2);
  constexpr int32_t kNoSpace = static_cast<int32_t>(0xe00002db);

  // PreBoard creates a context, queries and reads its seed, exports the
  // identifier and stores an empty secure buffer on a no-passcode device.
  expect("create ACM context", acm_call(conn, command(0x24), 21, reply, logged), 0);
  const std::string context = inbandFrom(reply).substr(0, 16);
  expect("ACM context id size", context.size(), 16);
  std::string get = command(0x29) + context;
  put32(get, 13);
  get.push_back(1);
  put32(get, 0);
  expect("ACM seed size query", acm_call(conn, get, 4, reply, logged), 0);
  expect("ACM seed size", reply.size() >= 8 && u32At(reply, 0) == 4 && u32At(reply, 4) == 32, 1);
  get[get.size() - 5] = 0;
  expect("ACM seed read", acm_call(conn, get, 32, reply, logged), 0);
  expect("ACM seed reply size", inbandFrom(reply).size(), 32);
  expect("ACM export", acm_call(conn, command(0x13) + context, 0, reply, logged), 0);
  std::string set = command(0x28) + context;
  put32(set, 7);
  put32(set, 0);
  put32(set, 0);
  expect("ACM empty buffer", acm_call(conn, set, 0, reply, logged), 0);
  expect("ACM truncated write", acm_call(conn, set.substr(0, 35), 0, reply, logged), kBadArg);
  expect("ACM delete", acm_call(conn, command(0x02) + context, 0, reply, logged), 0);
  expect("ACM deleted id", acm_call(conn, set, 0, reply, logged), static_cast<int32_t>(0xe00002f0));

  // External-form lookup (0x12: 5 bytes; 0x25: 9 bytes with tracking word).
  for (uint8_t op : {uint8_t{0x12}, uint8_t{0x25}}) {
    const uint32_t want_len = op == 0x25 ? 9u : 5u;
    expect("ACM external form rejects short request",
           acm_call(conn, command(op), 32, reply, logged), kBadArg);
    std::string zero_req = command(op) + std::string(16, 0);
    expect("ACM external form rejects undersized output",
           acm_call(conn, zero_req, want_len - 1, reply, logged), kNoSpace);
    expect("ACM external form all-zero id succeeds",
           acm_call(conn, zero_req, 32, reply, logged), 0);
    std::string body = inbandFrom(reply);
    expect("ACM external form all-zero id returns valid=0",
           body.size() == want_len && u32At(body, 0) == 0 && (want_len == 5 || u32At(body, 5) == 0), 1);

    std::string nz_req = zero_req;
    nz_req[12] = 0x5a;
    expect("ACM external form non-zero id succeeds",
           acm_call(conn, nz_req, 32, reply, logged), 0);
    body = inbandFrom(reply);
    expect("ACM external form non-zero id returns valid=1",
           body.size() == want_len && u32At(body, 0) == 1 && (want_len == 5 || u32At(body, 5) == 1), 1);
  }

  // ACL constraint verification (0x0b and 0x20).
  auto acl_req = [&](uint8_t op, const std::string& constraint, bool with_op) {
    std::string req = command(op) + std::string(16, '\x11');
    put32(req, static_cast<uint32_t>(constraint.size()));
    req += constraint;
    if (with_op) {
      put32(req, 2);
      req += "oe";
    }
    req.push_back(1);  // preflight
    put32(req, 0);     // max_global_cred_age
    put32(req, 0);     // param_count
    return req;
  };
  const std::string der_true_ff("\x01\x01\xff", 3);
  const std::string der_true_01("\x01\x01\x01", 3);
  const std::string der_false("\x01\x01\x00", 3);
  const std::string der_cup("\x31\x0a\x30\x08\x0c\x03" "cup\x01\x01\xff", 12);

  expect("ACM 0x0b DER true undersized output returns kIOReturnNoSpace",
         acm_call(conn, acl_req(0x0b, der_true_ff, false), 19, reply, logged), kNoSpace);
  expect("ACM 0x0b DER true succeeds",
         acm_call(conn, acl_req(0x0b, der_true_ff, false), 64, reply, logged), 0);
  {
    std::string body = inbandFrom(reply);
    expect("ACM 0x0b DER true returns 20-byte satisfied leaf reply",
           body.size() == 20 && u32At(body, 0) == 1 && u32At(body, 4) == 6 &&
               u32At(body, 8) == 2 && u32At(body, 16) == 0,
           1);
  }

  expect("ACM 0x20 DER true (0x01) succeeds",
         acm_call(conn, acl_req(0x20, der_true_01, true), 64, reply, logged), 0);
  {
    std::string body = inbandFrom(reply);
    expect("ACM 0x20 DER true returns 20-byte satisfied leaf reply",
           body.size() == 20 && u32At(body, 0) == 1 && u32At(body, 4) == 6, 1);
  }

  expect("ACM 0x20 DER false succeeds",
         acm_call(conn, acl_req(0x20, der_false, true), 64, reply, logged), 0);
  {
    std::string body = inbandFrom(reply);
    expect("ACM 0x20 DER false returns 20-byte unsatisfied leaf reply",
           body.size() == 20 && u32At(body, 0) == 0 && u32At(body, 4) == 6 && u32At(body, 8) == 1, 1);
  }

  expect("ACM 0x20 passcode constraint undersized output returns kIOReturnNoSpace",
         acm_call(conn, acl_req(0x20, der_cup, true), 23, reply, logged), kNoSpace);
  expect("ACM 0x20 passcode constraint succeeds",
         acm_call(conn, acl_req(0x20, der_cup, true), 64, reply, logged), 0);
  {
    std::string body = inbandFrom(reply);
    expect("ACM 0x20 passcode constraint returns 24-byte unsatisfied passcode reply",
           body.size() == 24 && u32At(body, 0) == 0 && u32At(body, 4) == 1 && u32At(body, 16) == 4, 1);
  }

  expect("ACM 0x0b malformed constraint returns kIOReturnBadArgument",
         acm_call(conn, acl_req(0x0b, std::string("\x01\x01\x02", 3), false), 64, reply, logged), kBadArg);
}

// Threads that look services up and open them all at once, from the process's first call on, which
// loads the registry: each gets its own iterator and its own connection, to the service it asked for.
static constexpr int kThreads = 8, kRounds = 4000;
static std::atomic<int> g_ready{0}, g_wrong_match{0}, g_wrong_connection{0};
static void* use_services(void* arg) {
  const uint64_t node = reinterpret_cast<uintptr_t>(arg) & 1;  // the root or the service
  std::string match, type;
  putCStr(match, "<dict><key>IOProviderClass</key><string>TestService</string></dict>");
  put32(type, 0);
  g_ready.fetch_add(1);
  while (g_ready.load() < kThreads) {}
  for (int i = 0; i < kRounds; ++i) {
    const uint64_t iter = ask_port(2804, mig::Kobj::kIoObject, 0, match);  // io_service_get_matching_services
    if (ask_port(2802, mig::Kobj::kIoIterator, iter) != 1) ++g_wrong_match;  // io_iterator_next
    const uint64_t conn = ask_port(2862, mig::Kobj::kIoObject, node, type);  // io_service_open_extended
    if (ask_port(2817, mig::Kobj::kIoConnect, conn) != node) ++g_wrong_connection;  // io_connect_get_service
  }
  return nullptr;
}

// Two mice that keep replacing each other in slot 1 while another thread looks one of them up by
// its name: each lookup must answer with that mouse's own attachment, never with the one that
// replaced it after its properties matched. One replacement moves the generation by one, so
// "Mouse A" only ever has generations of one parity. The replacements start once the lookups
// have. After each arrival of mouse A they wait for a lookup to find it and for the next one to
// begin, then replace it a little later each round, so the replacements land all along that
// lookup's scan. Each wait is bounded, and the rounds go on until the lookups have found mouse A
// often enough (or a bound is reached), whatever the threads' scheduling.
static constexpr int kMaxReplacements = 40000, kWantFound = 1000;
static const hostlink::DeviceInfo kMouseA{123, 458, 1, "6f0d4c2e-9a51-4b7e-8c3d-1e2f3a4b5c6d", "Mouse A"};
static const hostlink::DeviceInfo kMouseB{123, 459, 1, "0a9b8c7d-6e5f-4a3b-9c2d-1e0f9a8b7c6d", "Mouse B"};
static std::atomic<bool> g_looking{false}, g_replacing{false};
static std::atomic<int> g_found_a{0}, g_lookups{0};
static void* replace_mice(void*) {
  using Clock = std::chrono::steady_clock;
  auto wait = [](std::atomic<int>& counter, int seen, std::chrono::microseconds bound) {
    const auto until = Clock::now() + bound;
    while (counter == seen && Clock::now() < until) {}
  };
  while (!g_looking) {}
  for (int i = 0; i < kMaxReplacements && g_found_a < kWantFound; ++i) {
    const bool a = i & 1;
    hostlink::deliver_input({.kind = hostlink::Input::kMouseDevice, .slot = 1,
                             .device = a ? &kMouseA : &kMouseB, .source = 3});
    if (!a) continue;
    wait(g_found_a, g_found_a.load(), std::chrono::milliseconds(2));
    wait(g_lookups, g_lookups.load(), std::chrono::milliseconds(2));
    const auto until = Clock::now() + std::chrono::microseconds((i / 2) % 64 * 4);
    while (Clock::now() < until) {}
  }
  g_replacing = false;
  return nullptr;
}

static void test_match_during_replacement() {
  hostlink::deliver_input({.kind = hostlink::Input::kMouseDevice, .slot = 1, .device = &kMouseA, .source = 3});
  std::string filter;
  putCStr(filter, "<dict><key>Product</key><string>Mouse A</string></dict>");
  expect("find mouse A", ask_port(2873, mig::Kobj::kIoMain, 0, filter) != ~0ull, 1);
  const uint64_t first = ipc::g_last_io_object >> 32;
  // Mouse B is in before the lookups start: each lookup that finds mouse A found one the
  // replacing thread brought back, so none can count without a replacement.
  hostlink::deliver_input({.kind = hostlink::Input::kMouseDevice, .slot = 1, .device = &kMouseB, .source = 3});
  expect("mouse A gone before the replacements", ask_port(2873, mig::Kobj::kIoMain, 0, filter) == ~0ull, 1);
  g_replacing = true;
  pthread_t t;
  if (pthread_create(&t, nullptr, replace_mice, nullptr)) {
    expect("start the replacing thread", 0, 1);
    return;
  }
  int wrong = 0;
  g_looking = true;
  while (g_replacing) {
    ++g_lookups;
    if (ask_port(2873, mig::Kobj::kIoMain, 0, filter) == ~0ull) continue;  // mouse B is in
    ++g_found_a;
    if (((ipc::g_last_io_object >> 32) - first) & 1) ++wrong;
  }
  pthread_join(t, nullptr);
  expect("lookups during replacement found mouse A", g_found_a >= kWantFound, 1);
  expect("lookups during replacement name mouse A's own attachment", wrong, 0);
}

static void test_swap() {
  using Result = gpulink::SwapResult;
  auto check = [](bool ready, bool shown, bool copy, bool signaled, Result want, int calls) {
    int order = 0;
    auto got = gpulink::run_swap(
        [&] { order = order * 10 + 1; return ready; },
        [&](uint64_t* copied) {
          order = order * 10 + 2;
          *copied = copy;
          return shown;
        },
        [&] { order = order * 10 + 3; return signaled; });
    expect("swap result", static_cast<int32_t>(got), static_cast<int32_t>(want));
    expect("swap call order", order, calls);
  };
  check(false, true, true, true, Result::WaitFailed, 1);
  check(true, false, true, true, Result::Panel, 12);
  check(true, true, false, true, Result::Held, 12);
  check(true, true, true, false, Result::Copied, 123);
  check(true, true, true, true, Result::Released, 123);
  const auto released = static_cast<uint64_t>(Result::Released);
  expect("lost swap reply cannot authorize panel read",
         gpulink::swap_reply(false, released) == Result::Unconfirmed, 1);
  expect("missing swap result", gpulink::swap_reply(true, 0) == Result::Unconfirmed, 1);
  expect("invalid swap result", gpulink::swap_reply(true, released + 2) == Result::Unconfirmed, 1);
  for (uint64_t value = 1; value <= released; ++value)
    expect("acknowledged swap result", gpulink::swap_reply(true, value) == static_cast<Result>(value), 1);

  // The swap asked of a host that may be from before its id and time (ask_swap): `answers` are
  // the host's, in order, to the forms asked, w the whole request and p the one without them.
  constexpr int32_t kRefused = static_cast<int32_t>(0xe00002c2), kLost = static_cast<int32_t>(0xe00002d8);
  auto asked = [&](std::initializer_list<int32_t> answers, bool* plain, int32_t want, const char* forms) {
    std::string got;
    auto next = answers.begin();
    const int32_t result = gpulink::ask_swap(
        [&](bool whole) {
          got += whole ? 'w' : 'p';
          return next != answers.end() ? *next++ : -1;
        },
        kRefused, plain);
    expect("swap asked: the result", result, want);
    expect("swap asked: the forms it was asked in", got == forms ? 1 : 0, 1);
  };
  bool plain = false;
  asked({0}, &plain, 0, "w");
  expect("swap asked: a host that takes the whole request is asked nothing else", plain ? 1 : 0, 0);
  asked({kLost}, &plain, kLost, "w");
  expect("swap asked: a lost reply is not asked again in any form", plain ? 1 : 0, 0);
  asked({kRefused, kRefused}, &plain, kRefused, "wp");
  expect("swap asked: a request refused in both forms says nothing of the host", plain ? 1 : 0, 0);
  asked({kRefused, 0}, &plain, 0, "wp");
  expect("swap asked: a host that refuses the whole request takes it without the id and time", plain ? 1 : 0, 1);
  asked({0}, &plain, 0, "p");
  asked({kLost}, &plain, kLost, "p");
  expect("swap asked: and is asked that way from then on", plain ? 1 : 0, 1);
}

// APFSExtendedSpaceInfo: AppleAPFSContainer selector 8 through io_connect_method_var_output, an
// XML dictionary out of line keyed by the container's disk and each volume's BSD name.
static void test_apfs_space_info() {
  std::string match, type;
  putCStr(match, "<dict><key>IOProviderClass</key><string>AppleAPFSContainer</string></dict>");
  put32(type, 0);
  const uint64_t iter = ask_port(2804, mig::Kobj::kIoObject, 0, match);
  const uint64_t node = ask_port(2802, mig::Kobj::kIoIterator, iter);
  expect("find AppleAPFSContainer", node != ~0ull, 1);
  if (node == ~0ull) return;
  const uint64_t conn = ask_port(2862, mig::Kobj::kIoObject, node, type);
  expect("open AppleAPFSContainer", conn != ~0ull, 1);
  if (conn == ~0ull) return;
  auto call = [&](uint32_t selector, std::string* ool) {
    std::string req;
    put32(req, selector);
    put32(req, 0);  // scalar inputs
    put32(req, 0);  // inband input
    put64(req, 0);  // ool_input
    put64(req, 0);  // ool_input_size
    put32(req, 0);  // inband output capacity
    put32(req, 0);  // scalar outputs
    return ask(2872, static_cast<uint32_t>(conn), req, nullptr, mig::Kobj::kIoConnect, nullptr, ool);
  };
  std::string ool;
  expect("APFS space info", call(8, &ool), 0);
  expect("APFS space info is XML", ool.rfind("<dict>", 0) == 0 && !ool.empty() && ool.back() == 0, 1);
  expect("APFS space info keys the container's disk",
         ool.find("<key>disk1</key>") != std::string::npos && ool.find("<key>Volume count</key>") != std::string::npos, 1);
  expect("APFS space info has the Data volume",
         ool.find("<key>disk1s2</key>") != std::string::npos && ool.find("<key>fs_used</key>") != std::string::npos, 1);
  expect("APFS other selectors unsupported", call(9, &ool) != 0, 1);

  // The iSC container has its disk's 512 MB, all free, not the host's storage.
  std::string isc;
  for (uint64_t c = node; c != ~0ull && isc.empty(); c = ask_port(2802, mig::Kobj::kIoIterator, iter)) {
    const uint64_t other = ask_port(2862, mig::Kobj::kIoObject, c, type);
    std::string req, reply;
    put32(req, 8);
    req.append(32, '\0');
    if (other != ~0ull &&
        ask(2872, static_cast<uint32_t>(other), req, nullptr, mig::Kobj::kIoConnect, nullptr, &reply) == 0 &&
        reply.find("<key>disk2</key>") != std::string::npos)
      isc = reply;
  }
  auto number = [&](const char* key) -> uint64_t {
    size_t at = isc.find(std::string("<key>") + key + "</key>");
    if (at == std::string::npos || (at = isc.find("<integer", at)) == std::string::npos ||
        (at = isc.find('>', at)) == std::string::npos)
      return ~0ull;
    return strtoull(isc.c_str() + at + 1, nullptr, 0);
  };
  expect("iSC container's size", number("size") == uint64_t{512} << 20, 1);
  expect("iSC container's free space", number("free") == uint64_t{512} << 20, 1);
  expect("iSC container's used space", number("used") == 0, 1);
  expect("iSC volume's size", number("fs_size") == uint64_t{512} << 20, 1);
}

// AppleKeyStore selector 17 (aks_get_device_state) and 35 (aks_get_extended_device_state, read by
// SpringBoard) answer the same DER set, sls = 3: a device without a passcode.
static void test_keystore() {
  std::string match, type;
  putCStr(match, "<dict><key>IOProviderClass</key><string>AppleKeyStore</string></dict>");
  put32(type, 0);
  const uint64_t iter = ask_port(2804, mig::Kobj::kIoObject, 0, match);
  const uint64_t node = ask_port(2802, mig::Kobj::kIoIterator, iter);
  expect("find AppleKeyStore", node == ~0ull ? -1 : 0, 0);
  if (node == ~0ull) return;
  const uint64_t conn = ask_port(2862, mig::Kobj::kIoObject, node, type);
  expect("open AppleKeyStore", conn == ~0ull ? -1 : 0, 0);
  if (conn == ~0ull) return;
  auto call = [&](uint32_t selector, uint32_t inband_out, std::string* payload) {
    std::string req;
    put32(req, selector);
    put32(req, 1);
    put64(req, 1);  // the keybag handle
    put32(req, 0);
    put64(req, 0);  // ool_input
    put64(req, 0);  // ool_input_size
    put32(req, inband_out);
    put32(req, 0);  // scalar_out
    put64(req, 0);  // ool_addr
    put64(req, 0);  // ool_out
    return ask(2865, static_cast<uint32_t>(conn), req, payload, mig::Kobj::kIoConnect);
  };
  const std::string sls("\x31\x0a\x30\x08\x0c\x03sls\x02\x01\x03", 12);
  std::string p17, p35;
  expect("AppleKeyStore device state", call(17, 64, &p17), 0);
  expect("AppleKeyStore device state is sls=3", inbandFrom(p17) == sls, 1);
  expect("AppleKeyStore extended device state", call(35, 4096, &p35), 0);
  expect("AppleKeyStore extended device state is sls=3", inbandFrom(p35) == sls, 1);
  expect("AppleKeyStore selectors 17 and 35 reply alike", inbandFrom(p17) == inbandFrom(p35), 1);
}

static void test_surface_copyout() {
  std::string match;
  putCStr(match, "<dict><key>IOProviderClass</key><string>IOSurfaceRoot</string></dict>");
  const uint64_t iter = ask_port(2804, mig::Kobj::kIoObject, 0, match);
  const uint64_t node = ask_port(2802, mig::Kobj::kIoIterator, iter);
  const uint64_t conn = ask_port(2862, mig::Kobj::kIoObject, node, std::string(4, '\0'));
  expect("open IOSurfaceRoot", conn != ~0ull, 1);
  if (conn == ~0ull) return;
  auto read_value = [&](uint64_t dst, size_t cap, std::string* payload = nullptr) {
    std::string req;
    put32(req, 10);  // IOSurfaceGetValue
    put32(req, 0);   // input scalars
    put32(req, 0);   // inband input
    put64(req, 0);   // out-of-line input
    put64(req, 0);
    put32(req, 0);   // inband output capacity
    put32(req, 0);   // output scalars
    put64(req, dst);
    put64(req, cap);
    return ask(2865, static_cast<uint32_t>(conn), req, payload, mig::Kobj::kIoConnect);
  };
  const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  void* mem = mmap(reinterpret_cast<void*>(vm::kAllocHint), page * 2,
                   PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  const uint64_t dst = reinterpret_cast<uint64_t>(mem);
  const bool mapped = mem != MAP_FAILED && vm::range_in_guest(dst, page * 2);
  expect("map guest copyout pages", mapped, 1);
  if (!mapped) {
    if (mem != MAP_FAILED) munmap(mem, page * 2);
    return;
  }
  std::string payload;
  expect("surface OOL reply to writable page", read_value(dst, page, &payload), 0);
  expect("surface OOL reply bytes", memcmp(mem, iosurface::g_reply.data(), 4) == 0, 1);
  uint64_t written = 0;
  if (payload.size() == 16) memcpy(&written, payload.data() + 8, sizeof written);
  expect("surface OOL reply reports written size", written == 4, 1);
  memset(mem, 0x5a, 4);
  expect("surface OOL reply rejects short capacity", read_value(dst, 3),
         static_cast<int32_t>(0xe00002db));  // kIOReturnNoSpace
  expect("short capacity leaves destination unchanged", *static_cast<uint32_t*>(mem) == 0x5a5a5a5a, 1);
  expect("surface OOL reply rejects address outside guest range", read_value(1, page),
         static_cast<int32_t>(0xe00002c2));  // kIOReturnBadArgument
  for (int mode = 0; mode < 3; ++mode) {
    const pid_t child = fork();
    if (child == 0) {
      if (mode == 2) {
        if (munmap(mem, page * 2)) _exit(2);
      } else if (mprotect(mem, page * 2, mode == 0 ? PROT_NONE : PROT_READ)) {
        _exit(2);
      }
      _exit(read_value(dst, page) == static_cast<int32_t>(0xe00002c2) ? 0 : 1);
    }
    int status = 0;
    expect(mode == 0 ? "surface PROT_NONE copyout returns an error without a signal" :
           mode == 1 ? "surface read-only copyout returns an error without a signal" :
                       "surface unmapped copyout returns an error without a signal",
           child > 0 && waitpid(child, &status, 0) == child && status == 0, 1);
  }
  iosurface::g_reply.clear();
  expect("empty surface OOL reply does not touch destination", read_value(1, page), 0);
  munmap(mem, page * 2);
}
static void test_user_volume() {
  std::string match, type;
  putCStr(match, "<dict><key>IOProviderClass</key><string>AppleAPFSContainer</string></dict>");
  put32(type, 0);
  const auto iter = ask_port(2804, mig::Kobj::kIoObject, 0, match);
  const auto node = ask_port(2802, mig::Kobj::kIoIterator, iter);
  const auto conn = ask_port(2862, mig::Kobj::kIoObject, node, type);
  expect("open APFS container", conn != ~0ull, 1);
  if (conn == ~0ull) return;
  char request[504] = "apfsuuid";
  strcpy(request + 56, "00000000-0000-4000-8000-000000000001");
  auto create = [&] { return call_method(conn, 0, {}, request, sizeof request, 4); };
  uint32_t index = 7;
  auto role = [&] { return call_method(conn, 9, {}, &index, sizeof index, 2); };
  expect("no extra User volume on phone", role().ret != 0, 1);
  expect("phone cannot create guest volume", create().ret != 0, 1);
  g_test_homeview = true;
  request[56] = '/';
  expect("reject malformed guest volume label", create().ret != 0, 1);
  request[56] = '0';
  auto reply = create();
  expect("create guest volume", reply.ret, 0);
  expect("guest volume index", inbandFrom(std::string(reply.payload.begin(), reply.payload.end())) ==
                                    std::string(reinterpret_cast<char*>(&index), 4), 1);
  reply = role();
  expect("guest User role", inbandFrom(std::string(reply.payload.begin(), reply.payload.end())) ==
                                 std::string("\x02\0", 2), 1);
  expect("repeat guest volume request", create().ret, 0);
  auto lookup = [](const std::string& name) {
    std::string filter;
    putCStr(filter, ("<dict><key>IONameMatch</key><string>" + name + "</string></dict>").c_str());
    return ask_port(2873, mig::Kobj::kIoMain, 0, filter);
  };
  const auto volume = lookup(request + 56);
  expect("find volume by persona name", volume != ~0ull, 1);
  if (volume != ~0ull) {
    std::string result, plane, path;
    expect("read volume name", ask(2810, volume, {}, &result), 0);
    expect("name round trip", cstrFrom(result) == request + 56 && lookup(cstrFrom(result)) == volume, 1);
    putCStr(plane, "IOService");
    expect("read guest path", ask(2826, volume, plane, &result), 0);
    expect("path uses persona", cstrFrom(result) == std::string("IOService:/AppleAPFSContainer/") + (request + 56), 1);
    putCStr(path, cstrFrom(result).c_str());
    expect("path round trip", ask_port(2809, mig::Kobj::kIoMain, 0, path) == volume, 1);
  }
  request[56] = '1';
  expect("preserve existing guest volume", create().ret != 0, 1);
  g_test_homeview = false;
}

static int run_apple_tv_subtest(const char* tv_root_dir, bool is_homeview) {
  auto b64_decode = [](const std::string& in) -> std::vector<uint8_t> {
    static const int8_t kDec[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-1,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    };
    std::vector<uint8_t> out;
    uint32_t acc = 0;
    int bits = 0;
    for (unsigned char c : in) {
      if (c == '=') break;
      int8_t v = kDec[c];
      if (v < 0) continue;
      acc = (acc << 6) | static_cast<uint32_t>(v);
      bits += 6;
      if (bits >= 8) {
        bits -= 8;
        out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
      }
    }
    return out;
  };
  auto find_open = [](const char* cls) -> uint64_t {
    std::string match, type;
    std::string xml = std::string("<dict><key>IOProviderClass</key><string>") + cls + "</string></dict>";
    putCStr(match, xml.c_str());
    put32(type, 0);
    uint64_t iter = ask_port(2804, mig::Kobj::kIoObject, 0, match);
    uint64_t node = ask_port(2802, mig::Kobj::kIoIterator, iter);
    if (node == ~0ull) return ~0ull;
    return ask_port(2862, mig::Kobj::kIoObject, node, type);
  };
  auto call_var_out = [](uint64_t conn, uint32_t selector, std::string* ool) {
    std::string req;
    put32(req, selector);
    put32(req, 0);
    put32(req, 0);
    put64(req, 0);
    put64(req, 0);
    put32(req, 0);
    put32(req, 0);
    return ask(2872, static_cast<uint32_t>(conn), req, nullptr, mig::Kobj::kIoConnect, nullptr, ool);
  };
  auto read_scalar0 = [](const mig::ReplySpec& r) -> uint64_t {
    if (r.payload.size() < 4) return ~0ull;
    uint32_t inband_len = 0;
    memcpy(&inband_len, r.payload.data(), 4);
    size_t off = 4 + ((size_t{inband_len} + 3) & ~size_t{3});
    if (off + 4 + 8 > r.payload.size()) return ~0ull;
    uint32_t sc_cnt = 0;
    memcpy(&sc_cnt, r.payload.data() + off, 4);
    if (sc_cnt < 1) return ~0ull;
    uint64_t val = 0;
    memcpy(&val, r.payload.data() + off + 4, 8);
    return val;
  };
  auto read_inband = [](const mig::ReplySpec& r) -> std::vector<uint8_t> {
    if (r.payload.size() < 4) return {};
    uint32_t len = 0;
    memcpy(&len, r.payload.data(), 4);
    if (4 + len > r.payload.size()) return {};
    return std::vector<uint8_t>(r.payload.begin() + 4, r.payload.begin() + 4 + len);
  };

  int cf = 0;
  auto chk = [&](const char* what, bool ok) {
    if (!ok) { printf("FAIL %s\n", what); fflush(stdout); ++cf; }
  };

  g_test_tv = !is_homeview;
  g_test_homeview = is_homeview;
  g_test_identity.panel_width = is_homeview ? 1088 : 3840;
  g_test_identity.panel_height = is_homeview ? 1088 : 2160;
  g_test_identity.panel_ppi = is_homeview ? 144 : 160;
  hostlink::g_refresh_hz = 60;
  shm::init();
  iokit::init();
  iokit::init_panel_power();
  path::set_root(tv_root_dir);

  uint64_t fb_conn = find_open("IOMobileFramebufferShim");
  uint64_t ctrl_conn = find_open("IOAVController");
  uint64_t svc_conn = find_open("IOAVService");
  uint64_t vid_conn = find_open("IOAVVideoInterface");
  chk(is_homeview ? "homeview open services" : "tv open services",
      fb_conn != ~0ull && ctrl_conn != ~0ull && svc_conn != ~0ull && vid_conn != ~0ull);

  if (!is_homeview) {
    std::string attrs_xml;
    chk("tv IOAVVideoInterface selector 13", call_var_out(vid_conn, 13, &attrs_xml) == 0);
    chk("tv DisplayAttributes XML contains SupportsPQEOTF",
        attrs_xml.find("<key>SupportsPQEOTF</key>") != std::string::npos);

    auto fetch_edid = [&](int hz) -> std::vector<uint8_t> {
      hostlink::g_refresh_hz = hz;
      std::string edid_xml;
      chk("tv IOAVService selector 26", call_var_out(svc_conn, 26, &edid_xml) == 0);
      auto bpos = edid_xml.find("<data>");
      auto epos = edid_xml.find("</data>");
      chk("tv EDID wrapped in <data>", bpos != std::string::npos && epos != std::string::npos);
      if (bpos == std::string::npos || epos == std::string::npos) return {};
      return b64_decode(edid_xml.substr(bpos + 6, epos - (bpos + 6)));
    };
    auto edid_block_sum = [](const std::vector<uint8_t>& edid, size_t off) -> uint8_t {
      uint8_t s = 0;
      for (size_t i = 0; i < 128; ++i) s = static_cast<uint8_t>(s + edid[off + i]);
      return s;
    };

    auto edid = fetch_edid(60);
    chk("tv EDID is 256 bytes", edid.size() == 256);
    if (edid.size() == 256) {
      chk("tv EDID block 0 checksum", edid_block_sum(edid, 0) == 0);
      chk("tv EDID block 1 checksum", edid_block_sum(edid, 128) == 0);
      chk("tv EDID header", edid[0] == 0x00 && edid[1] == 0xFF && edid[7] == 0x00);
      chk("tv EDID 4K60 marks DTD 1 preferred", (edid[24] & 0x02) != 0 && edid[126] == 1);
      uint32_t pclk = uint32_t(edid[54]) | (uint32_t(edid[55]) << 8);
      uint32_t hact = uint32_t(edid[56]) | (uint32_t(edid[58] >> 4) << 8);
      uint32_t hblk = uint32_t(edid[57]) | (uint32_t(edid[58] & 0x0F) << 8);
      uint32_t vact = uint32_t(edid[59]) | (uint32_t(edid[61] >> 4) << 8);
      uint32_t vblk = uint32_t(edid[60]) | (uint32_t(edid[61] & 0x0F) << 8);
      double hz = (double(pclk) * 10000.0) / (double(hact + hblk) * double(vact + vblk));
      chk("tv EDID 4K60 DTD decodes to 3840x2160@60",
          hact == 3840 && vact == 2160 && std::fabs(hz - 60.0) < 0.05);
      chk("tv EDID CTA single 4K60 SVD VIC 97 (0x61)", edid[132] == 0x41 && edid[133] == 97);
      bool found_hdr = false;
      for (size_t i = 132; i + 3 < 128 + edid[130]; ++i) {
        if (edid[i] == 0xE6 && edid[i + 1] == 0x06) found_hdr = true;
      }
      chk("tv EDID contains HDR Static Metadata block", found_hdr);
    }

    auto check_did_edid = [&](int target_hz, uint8_t want_svd) {
      auto e = fetch_edid(target_hz);
      chk("tv high-refresh EDID is 384 bytes", e.size() == 384);
      if (e.size() != 384) return;
      chk("tv high-refresh EDID extension count is 2", e[126] == 2);
      chk("tv high-refresh EDID block 0 checksum", edid_block_sum(e, 0) == 0);
      chk("tv high-refresh EDID block 1 checksum", edid_block_sum(e, 128) == 0);
      chk("tv high-refresh EDID block 2 checksum", edid_block_sum(e, 256) == 0);
      chk("tv high-refresh EDID clears legacy preferred DTD bit", (e[24] & 0x02) == 0);
      chk("tv high-refresh EDID emits no clamped Block 0 DTD",
          e[54] == 0 && e[55] == 0 && e[72] == 0 && e[73] == 0 &&
          e[90] == 0 && e[91] == 0 && e[108] == 0 && e[109] == 0);
      if (want_svd != 0) {
        chk("tv high-refresh EDID CTA SVD matches", e[132] == 0x41 && e[133] == want_svd);
      } else {
        chk("tv high-refresh EDID omits non-standard CTA SVD", e[132] != 0x41);
      }
      bool found_frl = false;
      for (size_t i = 132; i + 7 < 128 + e[130]; ++i) {
        if (e[i] == 0x67 && e[i + 1] == 0xD8 && e[i + 2] == 0x5D && e[i + 3] == 0xC4) {
          found_frl = (e[i + 7] & 0xF0) == 0x60;
        }
      }
      chk("tv high-refresh EDID sets HF-VSDB Max_FRL_Rate", found_frl);
      const uint8_t* did = e.data() + 256;
      uint8_t dsum = 0;
      for (int i = 1; i <= 28; ++i) dsum = static_cast<uint8_t>(dsum + did[i]);
      chk("tv DisplayID extension header & checksum", did[0] == 0x70 && did[5] == 0x03 && dsum == 0);
      const uint8_t* t = did + 8;
      auto rd16 = [](const uint8_t* p) -> uint32_t { return uint32_t(p[0]) | (uint32_t(p[1]) << 8); };
      uint32_t pclk_raw = uint32_t(t[0]) | (uint32_t(t[1]) << 8) | (uint32_t(t[2]) << 16);
      uint32_t hact = rd16(t + 4) + 1u;
      uint32_t hblk = rd16(t + 6) + 1u;
      uint32_t vact = rd16(t + 12) + 1u;
      uint32_t vblk = rd16(t + 14) + 1u;
      double hz = (double(pclk_raw) + 1.0) * 10000.0 / (double(hact + hblk) * double(vact + vblk));
      chk("tv DisplayID Type I preferred bit set", (t[3] & 0x80) != 0);
      chk("tv DisplayID decodes to 3840x2160 at requested refresh",
          hact == 3840 && vact == 2160 && std::fabs(hz - double(target_hz)) < 0.05);
    };
    check_did_edid(120, 118);
    check_did_edid(90, 0);
    hostlink::g_refresh_hz = 60;

    hostlink::g_hostlink_power_calls = 0;
    hostlink::g_hostlink_last_power = true;
    chk("tv IOMFB RequestPowerChange(0)", call_method(fb_conn, 12, {0}, nullptr, 0, 0).ret == 0);
    chk("tv IOMFB RequestPowerChange(0) blanked host panel",
        hostlink::g_hostlink_power_calls == 1 && !hostlink::g_hostlink_last_power);
    auto s25 = call_method(fb_conn, 25, {}, nullptr, 0, 0, 1);
    chk("tv IOMFB selector 25 stays 1 when blanked", s25.ret == 0 && read_scalar0(s25) == 1);
    chk("tv IOMFB RequestPowerChange(1)", call_method(fb_conn, 12, {1}, nullptr, 0, 0).ret == 0);
    chk("tv IOMFB RequestPowerChange(1) unblanked host panel",
        hostlink::g_hostlink_power_calls == 2 && hostlink::g_hostlink_last_power);
    chk("tv IOAVController SleepDisplay (10)", call_method(ctrl_conn, 10, {}, nullptr, 0, 0).ret == 0);
    chk("tv IOAVController WakeDisplay (9)", call_method(ctrl_conn, 9, {}, nullptr, 0, 0).ret == 0);
    chk("tv IOAVController SetPower (6)", call_method(ctrl_conn, 6, {0}, nullptr, 0, 0).ret == 0);
    chk("tv IOAVController unknown selector rejected", call_method(ctrl_conn, 99, {}, nullptr, 0, 0).ret != 0);

    auto s57 = call_method(fb_conn, 57, {}, nullptr, 0, 0, 1);
    chk("tv IOMFB selector 57 -> 4", s57.ret == 0 && read_scalar0(s57) == 4);

    chk("tv SetDigitalOutMode accepts (4, 1)", call_method(fb_conn, 23, {4, 1}, nullptr, 0, 0).ret == 0);
    chk("tv SetDigitalOutMode rejects timing 2", call_method(fb_conn, 23, {4, 2}, nullptr, 0, 0).ret != 0);
    chk("tv SetDigitalOutMode rejects color 99", call_method(fb_conn, 23, {99, 1}, nullptr, 0, 0).ret != 0);
    auto s79 = call_method(fb_conn, 79, {0x41, 0}, nullptr, 0, 12, 0);
    auto s79_bytes = read_inband(s79);
    uint32_t cm = 0, tm = 0;
    if (s79_bytes.size() >= 12) {
      memcpy(&cm, s79_bytes.data() + 4, 4);
      memcpy(&tm, s79_bytes.data() + 8, 4);
    }
    chk("tv GetDigitalOutMode returns (4, 1)", s79.ret == 0 && cm == 4 && tm == 1);
  } else {
    chk("homeview RequestPowerChange(0)", call_method(fb_conn, 12, {0}, nullptr, 0, 0).ret == 0);
    auto s25 = call_method(fb_conn, 25, {}, nullptr, 0, 0, 1);
    chk("homeview selector 25 follows panel power (0)", s25.ret == 0 && read_scalar0(s25) == 0);
    auto s57 = call_method(fb_conn, 57, {}, nullptr, 0, 0, 1);
    chk("homeview selector 57 does not return Apple TV mode 4", read_scalar0(s57) != 4);
    auto s79 = call_method(fb_conn, 79, {0x41, 0}, nullptr, 0, 12, 0);
    auto s79_bytes = read_inband(s79);
    uint32_t cm = 0, tm = 0;
    if (s79_bytes.size() >= 12) {
      memcpy(&cm, s79_bytes.data() + 4, 4);
      memcpy(&tm, s79_bytes.data() + 8, 4);
    }
    chk("homeview selector 79 does not return Apple TV mode", cm == 0 && tm == 0);
    std::string ool;
    chk("homeview IOAVVideoInterface selector 13 unsupported", call_var_out(vid_conn, 13, &ool) != 0);
    chk("homeview IOAVService selector 26 unsupported", call_var_out(svc_conn, 26, &ool) != 0);
    chk("homeview IOAVController WakeDisplay unsupported",
        call_method(ctrl_conn, 9, {}, nullptr, 0, 0).ret == static_cast<int32_t>(0xe00002c7));
    auto s25_after = call_method(fb_conn, 25, {}, nullptr, 0, 0, 1);
    chk("homeview IOAVController WakeDisplay did not power on panel", read_scalar0(s25_after) == 0);
  }
  fflush(stdout);
  return cf ? 1 : 0;
}

int main() {
  if (const char* tv_root = getenv("IOKIT_TV_TEST_ROOT")) {
    const char* mode = getenv("IOKIT_TV_TEST_MODE");
    return run_apple_tv_subtest(tv_root, mode && strcmp(mode, "homeview") == 0);
  }
  test_swap();
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root[path::kMax];
  snprintf(root, sizeof root, "%s/iokittest.XXXXXX", tmp);
  if (!mkdtemp(root)) {
    perror("mkdtemp");
    return 2;
  }
  char dir[path::kMax], file[path::kMax];
  snprintf(dir, sizeof dir, "%s/System/Library/Caches/idroid", root);
  std::string mk = std::string("mkdir -p ") + dir;
  if (system(mk.c_str()) != 0) {
    fprintf(stderr, "mkdir -p failed\n");
    return 2;
  }
  snprintf(file, sizeof file, "%s/registry.bin", dir);

  // A property fixture, desktop HID services, framebuffer, Camera2 bridge, battery,
  // AppleARMPE, and DeviceTree root, in registry iterator order.
  Val service = Val::dictOf({
      {"name", Val("chosen")},
      {"class", Val("TestService")},
      {"chain", Val::arrOf({Val("TestService"), Val("IOService"), Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(2)},
      {"planes", Val(1)},
      {"props", Val::dictOf({
          {"display-scale", Val::data(std::string("\x03\0\0\0", 4))},
          {"Numeric", Val(100)},
          {"Flag", Val(true)},
          {"Text", Val("hello")},
          {"Blob", Val::data(std::string("\x01\x02", 2))},
      })},
      {"children", Val::arrOf({})},
  });
  Val fb = Val::dictOf({
      {"name", Val("disp0")},
      {"class", Val("IOMobileFramebufferShim")},
      {"chain", Val::arrOf({Val("IOMobileFramebufferShim"), Val("IOService"), Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(7)},
      {"planes", Val(1)},
      {"props", Val::dictOf({})},
      {"children", Val::arrOf({})},
  });
  Val camera = Val::dictOf({
      {"name", Val("iDroidCamera")}, {"class", Val("AppleCamera")}, {"id", Val(5)},
      {"planes", Val(1)},
      {"chain", Val::arrOf({Val("AppleCamera"), Val("IOService")})},
  });
  Val powerSource = Val::dictOf({
      {"name", Val("AppleSmartBattery")}, {"class", Val("AppleSmartBattery")}, {"id", Val(6)},
      {"planes", Val(1)},
      {"chain", Val::arrOf({Val("AppleSmartBattery"), Val("IOPMPowerSource"), Val("IOService")})},
      {"props", Val::dictOf({})},
      {"children", Val::arrOf({})},
  });
  Val mouse = Val::dictOf({
      {"name", Val("mouse")}, {"class", Val("IOHIDEventDriver")},
      {"chain", Val::arrOf({Val("IOHIDEventService"), Val("IOService")})},
      {"id", Val(8)}, {"planes", Val(1)},
      {"props", Val::dictOf({{"PrimaryUsagePage", Val(1)}, {"PrimaryUsage", Val(2)}, {"Product", Val("Mouse")}})},
      {"children", Val::arrOf({})},
  });
  Val pad = Val::dictOf({
      {"name", Val("gamepad")}, {"class", Val("IOHIDEventDriver")},
      {"chain", Val::arrOf({Val("IOHIDEventService"), Val("IOService")})},
      {"id", Val(9)}, {"planes", Val(1)},
      {"props", Val::dictOf({{"PrimaryUsagePage", Val(1)}, {"PrimaryUsage", Val(5)}, {"Product", Val("Game Controller")},
                            {"GameControllerCategory", Val("mfi")}})},
      {"children", Val::arrOf({})},
  });
  Val platform = Val::dictOf({
      {"name", Val("D27AP")},
      {"class", Val("AppleARMPE")},
      {"chain", Val::arrOf({Val("AppleARMPE"), Val("IOPlatformExpert"), Val("IOService"),
                            Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(10)},
      {"planes", Val(1)},
      {"props", Val::dictOf({
          {"IOPlatformSerialNumber", Val("F2LXJ0NN0D27")},
          {"IOPlatformUUID", Val("6B0E3C9A-1D27-4F2A-9C11-D27A00000001")},
          {"model", Val::data(std::string("iPhone14,7\0", 11))},
          {"compatible", Val::data(std::string("D27AP\0iPhone14,7\0AppleARM\0", 26))},
      })},
      {"children", Val::arrOf({})},
  });
  // The device tree's /product, as the iPhone 14's has it: a notch, no island.
  Val product = Val::dictOf({
      {"name", Val("product")},
      {"class", Val("IOService")},
      {"chain", Val::arrOf({Val("IOService"), Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(14)},
      {"planes", Val(2)},
      {"props", Val::dictOf({
          {"artwork-device-subtype", Val::data(std::string("\xe4\x09\0\0", 4))},  // 2532
      })},
      {"children", Val::arrOf({})},
  });
  Val dtRoot = Val::dictOf({
      {"name", Val("device-tree")},
      {"class", Val("IOService")},
      {"chain", Val::arrOf({Val("IOService"), Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(11)},
      {"planes", Val(2)},
      {"props", Val::dictOf({
          {"name", Val::data(std::string("device-tree\0", 12))},
      })},
      {"children", Val::arrOf({product})},
  });
  Val surfaceRoot = Val::dictOf({
      {"name", Val("IOSurfaceRoot")},
      {"class", Val("IOSurfaceRoot")},
      {"chain", Val::arrOf({Val("IOSurfaceRoot"), Val("IOService"), Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(10)},
      {"planes", Val(1)},
      {"props", Val::dictOf({})},
      {"children", Val::arrOf({})},
  });
  Val guest = Val::dictOf({
      {"name", Val("Guest")}, {"class", Val("AppleAPFSVolume")},
      {"chain", Val::arrOf({Val("AppleAPFSVolume"), Val("IOService")})},
      {"id", Val(24)}, {"planes", Val(1)},
  });
  Val apfs = Val::dictOf({
      {"name", Val("AppleAPFSContainer")}, {"class", Val("AppleAPFSContainer")},
      {"chain", Val::arrOf({Val("AppleAPFSContainer"), Val("IOService")})},
      {"id", Val(23)}, {"planes", Val(1)}, {"children", Val::arrOf({guest})},
  });
  Val keystore = Val::dictOf({
      {"name", Val("AppleKeyStore")},
      {"class", Val("AppleKeyStore")},
      {"chain", Val::arrOf({Val("AppleKeyStore"), Val("IOService"), Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(11)},
      {"planes", Val(1)},
      {"props", Val::dictOf({})},
      {"children", Val::arrOf({})},
  });
  Val hidSystem = Val::dictOf({
      {"name", Val("IOHIDSystem")},
      {"class", Val("IOHIDSystem")},
      {"chain", Val::arrOf({Val("IOHIDSystem"), Val("IOService"), Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(23)},
      {"planes", Val(1)},
      {"props", Val::dictOf({
          {"IOClass", Val("IOHIDSystem")},
          {"IOUserClientClass", Val("IOHIDParamUserClient")},
          {"HIDClickTime", Val(uint64_t{500000000})},
          {"HIDParameters", Val::dictOf({
              {"HIDClickTime", Val(uint64_t{500000000})},
              {"HIDPointerAcceleration", Val(uint64_t{0x10000})},
              {"HIDScrollAcceleration", Val(uint64_t{0x10000})},
              {"HIDTrackpadAcceleration", Val(uint64_t{0x10000})},
          })},
      })},
      {"children", Val::arrOf({})},
  });
  // Where the credential manager's service is published.
  Val resources = Val::dictOf({
      {"name", Val("IOResources")}, {"class", Val("IOResources")}, {"id", Val(12)}, {"planes", Val(1)},
      {"chain", Val::arrOf({Val("IOResources"), Val("IOService")})},
      {"children", Val::arrOf({hidSystem})},
  });
  Val scaler = Val::dictOf({
      {"name", Val("AppleM2ScalerCSCDriver")}, {"class", Val("AppleM2ScalerCSCDriver")},
      {"chain", Val::arrOf({Val("AppleM2ScalerCSCDriver"), Val("IOService")})},
      {"id", Val(13)}, {"planes", Val(1)}, {"props", Val::dictOf({})},
      {"children", Val::arrOf({})},
  });
  // The APFS layers on the partition, as fwprep builds a Mac's: scheme, synthesized disk1,
  // container, System volume (with legacy unmounted snapshot stub) and Data volume.
  auto apfs_node = [](const char* cls, uint64_t id, Val props, Val kids) {
    return Val::dictOf({{"name", Val(cls)}, {"class", Val(cls)}, {"chain", Val::arrOf({Val(cls), Val("IOService")})},
                        {"id", Val(id)}, {"planes", Val(1)}, {"props", props}, {"children", kids}});
  };
  Val apfsScheme = apfs_node("AppleAPFSContainerScheme", 40, Val::dictOf({}), Val::arrOf({
      apfs_node("AppleAPFSMedia", 41, Val::dictOf({{"BSD Name", Val("disk1")}, {"Whole", Val(true)}}), Val::arrOf({
          apfs_node("AppleAPFSContainer", 42, Val::dictOf({}), Val::arrOf({
              apfs_node("AppleAPFSVolume", 44, Val::dictOf({{"BSD Name", Val("disk1s1")},
                                                            {"RoleValue", Val(uint64_t{0x1})},
                                                            {"UUID", Val("DAC03225-0000-4000-8000-00000000DA74")}}),
                        Val::arrOf({apfs_node("AppleAPFSSnapshot", 45, Val::dictOf({{"BSD Name", Val("disk1s1s1")}}),
                                              Val::arrOf({}))})),
              apfs_node("AppleAPFSVolume", 43, Val::dictOf({{"BSD Name", Val("disk1s2")}, {"RoleValue", Val(uint64_t{0x40})}}),
                        Val::arrOf({}))}))}))}));
  // Legacy physical disk fixture without an IOBlockStorageDevice wrapper: size_disk()
  // inserts one so parent iteration from disk0s1 finds it and its child IOMedia size.
  Val containerMedia = Val::dictOf({
      {"name", Val("Container")}, {"class", Val("IOMedia")},
      {"chain", Val::arrOf({Val("IOMedia"), Val("IOStorage"), Val("IOService"), Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(16)}, {"planes", Val(1)},
      {"props", Val::dictOf({{"BSD Name", Val("disk0s1")}, {"Whole", Val(false)}, {"Size", Val(uint64_t{128} << 30)},
                             {"Base", Val(uint64_t{24576} + (512 << 20))}})},
      {"children", Val::arrOf({apfsScheme})},
  });
  Val iscMedia = Val::dictOf({
      {"name", Val("iSCContainer")}, {"class", Val("IOMedia")},
      {"chain", Val::arrOf({Val("IOMedia"), Val("IOStorage"), Val("IOService"), Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(46)}, {"planes", Val(1)},
      {"props", Val::dictOf({{"BSD Name", Val("disk0s2")}, {"Whole", Val(false)}, {"Size", Val(uint64_t{512} << 20)},
                             {"Base", Val(uint64_t{24576})}})},
      {"children", Val::arrOf({apfs_node("AppleAPFSContainerScheme", 47, Val::dictOf({}), Val::arrOf({
          apfs_node("AppleAPFSMedia", 48, Val::dictOf({{"BSD Name", Val("disk2")}, {"Whole", Val(true)},
                                                       {"Size", Val(uint64_t{512} << 20)}}), Val::arrOf({
              apfs_node("AppleAPFSContainer", 49, Val::dictOf({}), Val::arrOf({
                  apfs_node("AppleAPFSVolume", 50, Val::dictOf({{"BSD Name", Val("disk2s1")}}),
                            Val::arrOf({}))}))}))}))})},
  });
  Val physicalDisk = Val::dictOf({
      {"name", Val("APPLE SSD")}, {"class", Val("IOMedia")},
      {"chain", Val::arrOf({Val("IOMedia"), Val("IOStorage"), Val("IOService"), Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(15)}, {"planes", Val(1)},
      {"props", Val::dictOf({{"BSD Name", Val("disk0")}, {"Whole", Val(true)}, {"Size", Val(uint64_t{128} << 30)}})},
      {"children", Val::arrOf({containerMedia, iscMedia})},
  });
  Val rootVal = Val::dictOf({
      {"name", Val("Root")},
      {"class", Val("IORegistryEntry")},
      {"chain", Val::arrOf({Val("IORegistryEntry"), Val("OSObject")})},
      {"id", Val(1)},
      {"planes", Val(3)},
      {"props", Val::dictOf({})},
      {"children", Val::arrOf({service, mouse, pad, hid_node("pointer", 3, 1, 2), hid_node("touchscreen", 4, 0xD, 4), fb, camera, powerSource, platform, dtRoot, surfaceRoot, keystore, resources, scaler, hid_node("compassmotion", 20, 0xFF0C, 0x04), hid_node("compassmotionaccessory", 21, 0xFF0C, 0x08), physicalDisk, hid_node("buttons", 22, 0x0C, 1), apfs, hid_node("als", 23, 0xFF00, 0x04)})},
  });
  std::string registry = std::string("\xd3\x00\x00\x00", 4);
  encode(rootVal, true, registry);
  if (FILE* f = fopen(file, "wb")) {
    fwrite(registry.data(), 1, registry.size(), f);
    fclose(f);
  } else {
    fprintf(stderr, "cannot write %s\n", file);
    return 2;
  }

  // The packages' services (tools/fwprep/iokitsvc.go): one of a package's own, and two a
  // package may not publish, a class a node has and one every node stands for.
  auto package_service = [](const char* cls) {
    return Val::dictOf({{"class", Val(cls)}, {"socket", Val("/pkg.sock")},
                        {"props", Val::dictOf({{"IOClass", Val(cls)}, {"IOProviderClass", Val("IOResources")},
                                               {"IOMatchCategory", Val(cls)},
                                               {"IOUserClientClass", Val("org_example_UserClient")}})}});
  };
  std::string services = std::string("\xd3\x00\x00\x00", 4);
  encode(Val::dictOf({{"services", Val::arrOf({package_service("org_example_Driver"), package_service("TestService"),
                                               package_service("IOService")})}}),
         true, services);
  snprintf(file, sizeof file, "%s/package-services.bin", dir);
  if (FILE* f = fopen(file, "wb")) {
    fwrite(services.data(), 1, services.size(), f);
    fclose(f);
  } else {
    fprintf(stderr, "cannot write %s\n", file);
    return 2;
  }

  shm::init();
  iokit::init();
  hostlink::boot_mice[1] = {123, 456, 1, "20aa1f43-243d-49c3-8861-2a8b370aed3a", "Composite Keyboard"};
  hostlink::boot_gamepads[2] = {0x045e, 0x0b13, 1, "805160ff-b9e7-41c3-8c07-a756ad12a678", "Xbox Wireless Controller"};
  iokit::init_input();
  iokit::init_panel_power();
  path::set_root(root);

  {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
      gpu::available = true;
      test_gpu_methods();
      fflush(stdout);
      _exit(failures ? 1 : 0);
    }
    int status = 0;
    expect("GPU method replies", child > 0 && waitpid(child, &status, 0) == child && status == 0, 1);
  }
  {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
      gpu::available = true;
      gpu::test_vendor_id = 0x5143u;
      gpu::test_device_id = 0x44050a31u;
      test_gpu_pci_ids();
      fflush(stdout);
      _exit(failures ? 1 : 0);
    }
    int status = 0;
    expect("GPU parent PCI IDs", child > 0 && waitpid(child, &status, 0) == child && status == 0, 1);
  }
  // The registry loads once per process. Check the camera's class chain on
  // separate boots, including a GPU available only to wallpaper providers.
  std::string cameraClass;
  putCStr(cameraClass, "AppleCamera");
  constexpr int32_t notFound = static_cast<int32_t>(0xe00002f0);
  for (bool excluded : {false, true}) {
    pid_t child = fork();
    if (child == 0) {
      gpu::available = true;
      gpu::excluded = excluded;
      gpu::hosted = true;
      if (ask(2860, 0, cameraClass) != (excluded ? notFound : 0)) _exit(1);
      std::string match;
      putCStr(match, "<dict><key>IOProviderClass</key><string>AppleCamera</string></dict>");
      auto cameraFound = [&] { return ask_port(2873, mig::Kobj::kIoMain, 0, match) != ~0ull; };
      if (cameraFound() == excluded) _exit(2);
      // A relaunched cameracaptured uses the same registry after gpu-host exits.
      gpu::hosted = false;
      _exit(cameraFound() ? 3 : 0);
    }
    int status = 0;
    expect(excluded ? "camera excluded" : "camera accelerated",
           child > 0 && waitpid(child, &status, 0) == child && status == 0, 1);
  }
  // --dynamic-island: /product says it has an island, with the shape of the island iPhone
  // nearest the panel (an iPhone 15's 393 x 852 pt at 2x: subtype 2556, 55 pt corners).
  // Without it, /product stays the notch's (the parent's registry, below).
  {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
      iokit::g_dynamic_island = true;
      expect("requested island", iokit::has_dynamic_island(), 1);
      iokit::g_panel_width = 786;
      iokit::g_panel_height = 1704;
      std::string match;
      putCStr(match, "<dict><key>IONameMatch</key><string>product</string></dict>");
      const uint64_t node = ask_port(2873, mig::Kobj::kIoMain, 0, match);
      expect("find product", node != ~0ull, 1);
      std::string reply;
      for (auto [key, want] : {std::pair<const char*, std::string>{"island-notch-location", std::string("\1\0\0\0", 4)},
                               {"artwork-device-subtype", std::string("\xfc\x09\0\0", 4)},
                               {"display-corner-radius", std::string("\x6e\0\0\0\2\0\0\0", 8)}}) {
        std::string ask_key;
        putCStr(ask_key, key);
        put32(ask_key, 16);
        expect(key, ask(2812, static_cast<uint32_t>(node), ask_key, &reply), 0);
        if (reply.size() < 4 + want.size() || u32At(reply, 0) != want.size() || reply.substr(4, want.size()) != want) {
          printf("FAIL island %s\n", key);
          ++failures;
        }
      }
      fflush(stdout);
      _exit(failures ? 1 : 0);
    }
    int status = 0;
    expect("island product", child > 0 && waitpid(child, &status, 0) == child && status == 0, 1);
  }
  // macOS boot APFS volume group: size_disk() backfills matching VolGroupUUID on legacy
  // registries' System (0x1) and Data (0x40) volumes and drops any unmounted snapshot stub.
  {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
      g_test_mac = true;
      g_scratch = root;
      test_mac_credential_manager();
      auto find_bsd = [](const char* bsd) {
        std::string m;
        putCStr(m, (std::string("<dict><key>BSD Name</key><string>") + bsd + "</string></dict>").c_str());
        return ask_port(2873, mig::Kobj::kIoMain, 0, m);
      };
      const uint64_t sys_vol = find_bsd("disk1s1");
      const uint64_t data_vol = find_bsd("disk1s2");
      const uint64_t snap = find_bsd("disk1s1s1");
      std::string snap_cls_match;
      putCStr(snap_cls_match, "<dict><key>IOProviderClass</key><string>AppleAPFSSnapshot</string></dict>");
      const uint64_t snap_by_cls = ask_port(2873, mig::Kobj::kIoMain, 0, snap_cls_match);
      expect("mac APFS System volume matched", sys_vol != ~0ull, 1);
      expect("mac APFS Data volume matched", data_vol != ~0ull, 1);
      expect("mac APFS unmounted snapshot stub removed", snap == ~0ull && snap_by_cls == ~0ull, 1);
      const std::string want_vg("DAC03225-0000-4000-8000-00000000DA74\0", 37);
      for (auto [label, vol] : {std::pair<const char*, uint64_t>{"System", sys_vol}, {"Data", data_vol}}) {
        if (vol == ~0ull) continue;
        std::string ask_key, reply;
        putCStr(ask_key, "VolGroupUUID");
        put32(ask_key, 64);
        expect(label, ask(2812, static_cast<uint32_t>(vol), ask_key, &reply), 0);
        if (reply.size() < 4 + want_vg.size() || u32At(reply, 0) != want_vg.size() ||
            reply.substr(4, want_vg.size()) != want_vg) {
          printf("FAIL mac VolGroupUUID on %s\n", label);
          ++failures;
        }
      }
      // AppleAPFSContainer selector 44 returns 0-based volume indices for a VolGroupUUID.
      std::string cont_match;
      putCStr(cont_match, "<dict><key>IOProviderClass</key><string>AppleAPFSContainer</string></dict>");
      const uint64_t cont = ask_port(2873, mig::Kobj::kIoMain, 0, cont_match);
      const uint64_t cont_conn = cont == ~0ull ? ~0ull : ask_port(2862, mig::Kobj::kIoObject, cont, std::string(4, 0));
      expect("open AppleAPFSContainer", cont_conn != ~0ull, 1);
      if (cont_conn != ~0ull) {
        constexpr int32_t bad_arg = static_cast<int32_t>(0xe00002c2);
        constexpr int32_t not_found = static_cast<int32_t>(0xe00002f0);
        const uint8_t req[17] = {
          0xda, 0xc0, 0x32, 0x25, 0x00, 0x00, 0x40, 0x00,
          0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0xda, 0x74, 100
        };
        const auto r = call_method(cont_conn, 44, {}, req, sizeof req, 108);
        expect("selector 44 VolGroupUUID lookup succeeds", r.ret, 0);
        const bool ok_body = r.payload.size() >= 4 + 108 &&
                             u32At(std::string(r.payload.begin(), r.payload.end()), 0) == 108 &&
                             r.payload[4 + 0] == 2 && r.payload[4 + 8] == 0 && r.payload[4 + 9] == 1;
        expect("selector 44 returns System(0) and Data(1)", ok_body, 1);
        uint8_t capped_req[17];
        memcpy(capped_req, req, sizeof req);
        capped_req[16] = 1;
        const auto rc = call_method(cont_conn, 44, {}, capped_req, sizeof capped_req, 108);
        expect("selector 44 respects max_count=1",
               rc.ret == 0 && rc.payload.size() >= 4 + 108 && rc.payload[4 + 0] == 1 && rc.payload[4 + 8] == 0, 1);
        const uint8_t unknown[17] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 100};
        expect("selector 44 unknown VolGroupUUID -> NotFound",
               call_method(cont_conn, 44, {}, unknown, sizeof unknown, 108).ret, not_found);
        expect("selector 44 short input -> BadArgument",
               call_method(cont_conn, 44, {}, req, 16, 108).ret, bad_arg);
        expect("selector 44 short output -> BadArgument",
               call_method(cont_conn, 44, {}, req, sizeof req, 107).ret, bad_arg);
      }
      fflush(stdout);
      _exit(failures ? 1 : 0);
    }
    int status = 0;
    expect("mac APFS volume group", child > 0 && waitpid(child, &status, 0) == child && status == 0, 1);
  }

  // SpringBoard can query the firmware shape before any IOKit request.
  {
    snprintf(file, sizeof file, "%s/registry.bin", dir);
    auto write_registry = [&](const std::string& bytes) {
      FILE* f = fopen(file, "wb");
      if (!f) return false;
      bool ok = fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
      return fclose(f) == 0 && ok;
    };
    for (auto& [key, value] : product.dict)
      if (key == "props") value.dict.emplace_back("island-notch-location", Val::data(std::string("\1\0\0\0", 4)));
    std::string native("\xd3\x00\x00\x00", 4);
    encode(product, true, native);
    if (!write_registry(native)) return 2;
    pid_t child = fork();
    if (child == 0) _exit(iokit::has_dynamic_island() ? 0 : 1);
    int status = 0;
    expect("native island without override", child > 0 && waitpid(child, &status, 0) == child && status == 0, 1);
    if (!write_registry(registry)) return 2;
  }

  // Run before the parent's first IOKit call so these threads race on load().
  pthread_t threads[kThreads];
  for (int i = 0; i < kThreads; ++i)
    pthread_create(&threads[i], nullptr, use_services, reinterpret_cast<void*>(static_cast<uintptr_t>(i)));
  for (pthread_t t : threads) pthread_join(t, nullptr);
  expect("threads at once: matches of another's iterator", g_wrong_match.load(), 0);
  expect("threads at once: connections to another's service", g_wrong_connection.load(), 0);

  g_scratch = root;
  test_credential_manager();

  expect("camera without GPU", ask(2860, 0, cameraClass), notFound);
  test_surface_copyout();

  std::string payload;
  // Before a panel connects, only the boot mouse must match, with its own identity.
  std::string filter;
  putCStr(filter, "<dict><key>PrimaryUsage</key><integer>2</integer></dict>");
  expect("empty mouse slot", ask(2844, 2, filter, &payload), 0);
  expect("absent mouse must not match", u32At(payload, 0), 0);
  filter.clear();
  putCStr(filter, "<dict><key>IONameMatch</key><string>mouse1</string></dict>");
  const uint64_t bootMouse = ask_port(2873, mig::Kobj::kIoMain, 0, filter);
  expect("find boot mouse", bootMouse != ~0ull, 1);
  filter.clear();
  putCStr(filter, "<dict><key>Product</key><string>Composite Keyboard</string></dict>");
  expect("boot mouse identity", ask(2844, bootMouse, filter, &payload), 0);
  expect("advertise boot mouse before panel", u32At(payload, 0), 1);
  filter.clear();
  putCStr(filter, "<dict><key>PrimaryUsage</key><integer>5</integer></dict>");
  expect("empty controller slot", ask(2844, 3, filter, &payload), 0);
  expect("absent controller must not match", u32At(payload, 0), 0);
  filter.clear();
  putCStr(filter, "<dict><key>IONameMatch</key><string>gamepad2</string>"
                  "<key>GameControllerCategory</key><string>xbox</string>"
                  "<key>Product</key><string>Xbox Wireless Controller</string></dict>");
  mig::Request match{};
  match.id = 2873;
  match.data = reinterpret_cast<const uint8_t*>(filter.data());
  match.data_size = filter.size();
  mig::ReplySpec result;
  expect("advertise correct controller profile before panel",
         iokit::serve(mig::Kobj::kIoObject, match, result) && !result.ret && result.ports.size() == 1 && result.ports[0], 1);

  // io_registry_entry_get_property_bytes (2812): a bool is "Yes"/"No", as XNU's
  // is_io_registry_entry_get_property_bytes makes it; a missing property is
  // kIOReturnNoResources; a buffer too small is kIOReturnIPCError, with nothing copied.
  std::string flag;
  putCStr(flag, "Flag");
  put32(flag, 16);
  expect("get_property_bytes bool", ask(2812, 1, flag, &payload), 0);
  if (payload.size() < 4 || u32At(payload, 0) != 4 || payload.substr(4, 4) != std::string("Yes\0", 4)) {
    printf("FAIL get_property_bytes bool: the payload is not Yes\\0\n");
    ++failures;
  }
  std::string scale;
  putCStr(scale, "display-scale");
  put32(scale, 4);
  expect("chosen display-scale", ask(2812, 1, scale, &payload), 0);
  if (payload.size() < 8 || u32At(payload, 0) != 4 || u32At(payload, 4) != 2) {
    printf("FAIL chosen display-scale: expected 2x\n");
    ++failures;
  }
  std::string miss;
  putCStr(miss, "Missing");
  put32(miss, 16);
  expect("get_property_bytes missing", ask(2812, 1, miss), kIOReturnNoResources);
  {
    std::string match;
    putCStr(match, "<dict><key>IONameMatch</key><string>product</string></dict>");
    const uint64_t node = ask_port(2873, mig::Kobj::kIoMain, 0, match);
    std::string island;
    putCStr(island, "island-notch-location");
    put32(island, 16);
    expect("no island without --dynamic-island",
           ask(2812, static_cast<uint32_t>(node), island), kIOReturnNoResources);
    expect("notched firmware without override", iokit::has_dynamic_island(), 0);
  }
  std::string text;
  putCStr(text, "Text");
  put32(text, 2);
  expect("get_property_bytes short buffer", ask(2812, 1, text), kIOReturnIPCError);

  test_touch_startup();
  test_carplay_touch();
  test_interrupted_carplay_detach();
  test_interrupted_carplay_controls_detach();
  test_carplay_controls();
  test_keystore();
  test_user_volume();
  test_apfs_space_info();
  test_aks_ref_key_dispatch();

  // Battery interest registration must succeed when the battery link is enabled even
  // before the first reading arrives (late host connection after wait_for_report timeout).
  {
    std::string interest;
    const char kType[] = "IOGeneralInterest";
    const uint32_t size = sizeof(kType);  // includes NUL
    const uint32_t padded = (size + 3) & ~3u;
    put32(interest, 0);
    put32(interest, size);
    interest.append(kType, size);
    interest.append(padded - size, '\0');
    put32(interest, 1);  // ref count
    put32(interest, 0x12345678);
    put32(interest, 0);

    std::string matchBattery;
    putCStr(matchBattery, "<dict><key>IOProviderClass</key><string>IOPMPowerSource</string></dict>");
    const uint64_t biter = ask_port(2804, mig::Kobj::kIoObject, 0, matchBattery);
    const uint64_t bnode = ask_port(2802, mig::Kobj::kIoIterator, biter);
    expect("battery node found", bnode != ~0ull, 1);

    mig::Request rq{};
    rq.id = 2869;  // io_service_add_interest_notification_64
    rq.kobj_data = bnode;
    rq.nports = 1;
    rq.ports[0] = 0x100;
    rq.data = reinterpret_cast<const uint8_t*>(interest.data());
    rq.data_size = static_cast<uint32_t>(interest.size());

    battery::g_enabled = false;
    battery::g_interest_calls = 0;
    mig::ReplySpec outDisabled;
    expect("battery interest disabled without report",
           iokit::serve(mig::Kobj::kIoObject, rq, outDisabled) && outDisabled.ret == 0 &&
               outDisabled.reply_notifier == 0 && battery::g_interest_calls == 0, 1);

    battery::g_enabled = true;
    battery::g_interest_calls = 0;
    mig::ReplySpec outEnabled;
    expect("battery interest enabled before first report",
           iokit::serve(mig::Kobj::kIoObject, rq, outEnabled) && outEnabled.ret == 0 &&
               outEnabled.reply_notifier == 0xBEEF && battery::g_interest_calls == 1, 1);
  }

  // macOS SwapEnd hardware cursor extraction with default panel geometry (g_panel_width/height == 0).
  memset(g_fake_cursor_bgra, 0, sizeof g_fake_cursor_bgra);
  g_fake_cursor_bgra[0] = 0x11;  // B
  g_fake_cursor_bgra[1] = 0x22;  // G
  g_fake_cursor_bgra[2] = 0x33;  // R
  g_fake_cursor_bgra[3] = 0x44;  // A
  g_test_mac = true;
  iokit::g_panel_width = 0;
  iokit::g_panel_height = 0;

  auto fb_opened = hid_request(2862, mig::Kobj::kIoObject, 6, 0);
  uint64_t fb_conn = 0;
  expect("open IOMobileFramebufferShim",
         (!fb_opened.ret && fb_opened.ports.size() == 1 &&
          ipc::kobject_of(fb_opened.ports[0], &fb_conn) != mig::Kobj::kNone) ? 0 : 1,
         0);

  // An unaligned in-band result puts padding before the scalar count, not after it.
  {
    std::string req, want;
    put32(req, 8);  // GetDisplaySize
    put32(req, 0);  // input scalars
    put32(req, 0);  // in-band input
    put64(req, 0); put64(req, 0);  // OOL input
    put32(req, 3); put32(req, 2);  // in-band and scalar output counts
    put64(req, 0); put64(req, 0);  // OOL output
    put32(want, 3);
    put32(want, 0);  // three zero bytes and one byte of padding
    put32(want, 2);
    put64(want, identity::get().panel_width);
    put64(want, identity::get().panel_height);
    put64(want, 0);  // OOL output size
    expect("GetDisplaySize", ask(2865, static_cast<uint32_t>(fb_conn), req, &payload, mig::Kobj::kIoConnect), 0);
    expect("padded method reply with scalars", payload == want, 1);
  }

  // Selector 55 (IOMobileFramebufferSetMatrix) converts S31.32 fixed-point values and forwards
  // the 3x3 matrix to both the panel link and the GPU host.
  {
    gpu::color_matrix_calls = 0;
    gpu::last_color_gen = 0;
    gpu::color_gen_history.clear();
    hostlink::g_hostlink_color_calls = 0;
    hostlink::g_hostlink_color_b_history.clear();
    memset(gpu::last_color_matrix, 0, sizeof gpu::last_color_matrix);
    memset(hostlink::g_hostlink_last_color, 0, sizeof hostlink::g_hostlink_last_color);
    const double expected[9] = {1.0, 0.0, 0.0, 0.0, 0.875, 0.0, 0.0, 0.0, 0.625};
    auto make_set_matrix_req = [&](const double mat[9]) {
      std::string inband(72, '\0');
      for (int i = 0; i < 9; ++i) {
        const int64_t fp = static_cast<int64_t>(mat[i] * 4294967296.0);
        memcpy(&inband[8 * i], &fp, 8);
      }
      std::string req;
      put32(req, 55);  // SetMatrix
      put32(req, 1);   // 1 input scalar
      put64(req, 9);   // 9 elements
      put32(req, 72);  // 72-byte in-band matrix
      req.append(inband);
      put64(req, 0); put64(req, 0);  // OOL input
      put32(req, 0); put32(req, 0);  // in-band and scalar output counts
      put64(req, 0);                 // OOL output
      return req;
    };
    expect("IOMobileFramebufferSetMatrix",
           ask(2865, static_cast<uint32_t>(fb_conn), make_set_matrix_req(expected), &payload, mig::Kobj::kIoConnect), 0);
    bool match = gpu::color_matrix_calls == 1 && hostlink::g_hostlink_color_calls == 1 && gpu::last_color_gen > 0;
    for (int i = 0; i < 9 && match; ++i) {
      const float want_f = static_cast<float>(expected[i]);
      if (gpu::last_color_matrix[i] != want_f || hostlink::g_hostlink_last_color[i] != want_f)
        match = false;
    }
    expect("SetMatrix forwards converted 3x3 matrix with nonzero generation to both hostlink and gpu", match, 1);
    const uint64_t first_gen = gpu::last_color_gen;
    const double expected2[9] = {1.0, 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0};
    expect("IOMobileFramebufferSetMatrix second call",
           ask(2865, static_cast<uint32_t>(fb_conn), make_set_matrix_req(expected2), &payload, mig::Kobj::kIoConnect), 0);
    expect("SetMatrix assigns strictly increasing generations across calls",
           gpu::last_color_gen > first_gen && hostlink::g_hostlink_color_b_history.size() == 2, 1);
  }

  auto sendSwap = [&](const uint32_t ids[5], const int32_t dst[4], uint32_t mask, uint64_t requested = 0) {
    std::string inband(0x2d0, '\0');
    memcpy(&inband[0], &requested, 8);  // timestamp 1: the presentation time asked for
    memcpy(&inband[g_test_tv ? 0xd8 : 0x98], ids, 20);
    if (dst) {
      memcpy(&inband[0x11c], dst, 16);
      memcpy(&inband[0x14c], &mask, 4);
    } else {
      inband.resize(g_test_tv ? 0xec : 0xac);  // short state: surface IDs only, no rectangles or mask
    }
    std::string req;
    put32(req, 5);  // SwapEnd
    put32(req, 0);  // 0 input scalars
    put32(req, static_cast<uint32_t>(inband.size()));
    req.append(inband);
    while (req.size() & 3) req.push_back(0);
    put64(req, 0);  // ool_in
    put64(req, 0);  // ool_in_size
    put32(req, 0);  // inband_out
    put32(req, 0);  // scalar_out
    put64(req, 0);  // ool_addr
    put64(req, 0);  // ool_out
    return ask(2865, static_cast<uint32_t>(fb_conn), req, nullptr, mig::Kobj::kIoConnect);
  };

  const uint32_t c_ids[5] = {1, 0, 9, 0, 0};
  const int32_t c_dst1[4] = {100, 200, 128, 128};
  expect("SwapEnd cursor-only (no --panel)", sendSwap(c_ids, c_dst1, 2), 0);
  expect("cursor-only swap skipped present", g_changed_calls, 0);
  expect("cursor_image called once", g_cursor_rec.img_calls, 1);
  expect("cursor width", static_cast<int32_t>(g_cursor_rec.img_w), 128);
  expect("cursor pixel BGRA->RGBA",
         (g_cursor_rec.img_px0[0] == 0x33 && g_cursor_rec.img_px0[1] == 0x22 &&
          g_cursor_rec.img_px0[2] == 0x11 && g_cursor_rec.img_px0[3] == 0x44) ? 1 : 0,
         1);
  expect("cursor_pos x", g_cursor_rec.x, 100);
  expect("cursor_pos y", g_cursor_rec.y, 200);
  expect("cursor_pos fallback panel width", static_cast<int32_t>(g_cursor_rec.pw), 1170);
  expect("cursor_pos visible", g_cursor_rec.visible ? 1 : 0, 1);

  const uint32_t d_ids[5] = {2, 7, 0, 0, 0};
  const int32_t zero_dst[4] = {0, 0, 0, 0};
  expect("SwapEnd desktop-only preserves cursor", sendSwap(d_ids, zero_dst, 1), 0);
  expect("desktop swap ran present", g_changed_calls, 1);
  expect("the first one hides the GPU host's layer, so it is sent again if it is the last", g_host_changed_calls, 1);
  expect("cursor still visible after desktop swap", g_cursor_rec.visible ? 1 : 0, 1);

  const uint32_t move_ids[5] = {3, 7, 9, 0, 0};
  const int32_t c_dst2[4] = {120, 210, 128, 128};
  expect("SwapEnd cursor move with retained desktop ID", sendSwap(move_ids, c_dst2, 2), 0);
  expect("cursor move did not re-present desktop", g_changed_calls, 1);
  expect("cursor move skipped unchanged image", g_cursor_rec.img_calls, 1);
  expect("cursor_pos updated x", g_cursor_rec.x, 120);

  g_fake_cursor_bgra[sizeof g_fake_cursor_bgra - 1] ^= 1;
  expect("cursor redrawn in place", sendSwap(move_ids, c_dst2, 2), 0);
  expect("last pixel changed", g_cursor_rec.img_calls, 2);
  g_fake_cursor_format = 0x52474241u;
  expect("same bytes as RGBA", sendSwap(move_ids, c_dst2, 2), 0);
  expect("cursor format changed", g_cursor_rec.img_calls, 3);
  expect("RGBA first channel", g_cursor_rec.img_px0[0], 0x11);
  g_fake_cursor_width = 126;
  expect("cursor with padded rows", sendSwap(move_ids, c_dst2, 2), 0);
  expect("cursor size changed", g_cursor_rec.img_calls, 4);
  g_fake_cursor_bgra[127 * 4] ^= 1;
  expect("cursor padding changed", sendSwap(move_ids, c_dst2, 2), 0);
  expect("padding ignored", g_cursor_rec.img_calls, 4);
  g_fake_cursor_width = 128;
  g_fake_cursor_format = 0x42475241u;

  const uint32_t both_ids[5] = {4, 7, 9, 0, 0};
  expect("SwapEnd desktop and cursor", sendSwap(both_ids, c_dst1, 3), 0);
  expect("combined swap presented desktop", g_changed_calls, 2);
  expect("with the layer hidden no picture is sent again", g_host_changed_calls, 1);
  expect("combined swap moved cursor", g_cursor_rec.x, 100);

  const uint32_t h_ids[5] = {5, 7, 0, 0, 0};
  expect("SwapEnd cursor hide", sendSwap(h_ids, zero_dst, 2), 0);
  expect("cursor hide did not re-present desktop", g_changed_calls, 2);
  expect("cursor hidden", g_cursor_rec.visible ? 1 : 0, 0);
  // Isolate the undrained queue. Each eventless desktop swap keeps one reference
  // while it waits (coalescing releases the superseded swap's reference), even if
  // its state is short or only another layer was pinned.
  pid_t child = fork();
  if (child == 0) {
    gpu::available = true;
    const int start = iosurface::desktop_refs;
    if (sendSwap(d_ids, zero_dst, 1) || iosurface::desktop_refs != start + 1) _exit(1);
    if (sendSwap(d_ids, nullptr, 0) || iosurface::desktop_refs != start + 1) _exit(2);
    const uint32_t other_layer[5] = {6, 7, 0, 9, 0};
    iosurface::fail_next_desktop_hold = true;
    if (sendSwap(other_layer, zero_dst, 1) || iosurface::desktop_refs != start + 1) _exit(3);
    _exit(0);
  }
  int status = 0;
  expect("eventless SwapEnd pins the queued surface once",
         child > 0 && waitpid(child, &status, 0) == child && status == 0, 1);
  g_test_mac = false;

  // The short tvOS 24K312 state ends at 0xec. Its IDs start at 0xd8 even
  // though it is smaller than the macOS state with the same ID offset.
  child = fork();
  if (child == 0) {
    gpu::available = true;
    g_test_tv = true;
    const int start = iosurface::desktop_refs;
    if (sendSwap(d_ids, nullptr, 0) || iosurface::desktop_refs != start + 1) _exit(1);
    _exit(0);
  }
  expect("tvOS SwapEnd pins the shifted surface",
         child > 0 && waitpid(child, &status, 0) == child && status == 0, 1);

  // Eventless swaps queued on show_swaps (e.g. macOS WindowServer with active GPU host)
  // drop superseded older eventless swaps and release their IOSurface holds immediately,
  // while preserving evented swaps and letting swaps_blank() drop queued eventless frames.
  {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
      int child_fail = 0;
      auto check_child = [&](const char* what, bool ok) {
        if (!ok) {
          printf("FAIL %s\n", what);
          fflush(stdout);
          ++child_fail;
        }
      };
      g_swap_main_tid = pthread_self();
      g_swap_track_presents = true;
      gpu::available = true;
      g_run_host_threads = true;
      g_test_mac = true;
      hostlink::g_changed_hook = [] {
        std::unique_lock<std::mutex> lock(g_swap_test_lock);
        if (g_swap_block_on_surface && !g_swap_presented.empty() &&
            g_swap_presented.back() == g_swap_block_on_surface) {
          g_swap_block_on_surface = 0;
          g_swap_blocked = true;
          g_swap_test_cv.notify_all();
          g_swap_test_cv.wait(lock, [] { return g_swap_release; });
        }
      };
      auto sendFrame = [&](uint32_t swap_id, uint32_t surf_id, uint32_t signal_port = 0, uint64_t signal_val = 1,
                           uint32_t wait_port = 0, uint64_t wait_val = 0) {
        std::string inband(0x2d0, '\0');
        const uint32_t ids[5] = {swap_id, surf_id, 0, 0, 0};
        const uint32_t mask = 1;
        memcpy(&inband[0x98], ids, sizeof ids);
        memcpy(&inband[0x14c], &mask, sizeof mask);
        if (wait_port) {
          memcpy(&inband[0x2a8], &wait_port, sizeof wait_port);
          memcpy(&inband[0x50], &wait_val, sizeof wait_val);
        }
        if (signal_port) {
          memcpy(&inband[0x2bc], &signal_port, sizeof signal_port);
          memcpy(&inband[0x78], &signal_val, sizeof signal_val);
        }
        std::string req;
        put32(req, 5);  // SwapEnd
        put32(req, 0);
        put32(req, static_cast<uint32_t>(inband.size()));
        req.append(inband);
        while (req.size() & 3) req.push_back(0);
        put64(req, 0);
        put64(req, 0);
        put32(req, 0);
        put32(req, 0);
        put64(req, 0);
        put64(req, 0);
        return ask(2865, static_cast<uint32_t>(fb_conn), req, nullptr, mig::Kobj::kIoConnect);
      };
      auto sendPower = [&](uint64_t on) {
        std::string req;
        put32(req, 12);  // RequestPowerChange
        put32(req, 1);   // 1 input scalar
        put64(req, on);
        put32(req, 0);   // 0 inband bytes
        put64(req, 0);
        put64(req, 0);
        put32(req, 0);
        put32(req, 0);
        put64(req, 0);
        put64(req, 0);
        return ask(2865, static_cast<uint32_t>(fb_conn), req, nullptr, mig::Kobj::kIoConnect);
      };
      auto arm_block = [&](uint32_t surf_id) {
        std::lock_guard<std::mutex> lock(g_swap_test_lock);
        g_swap_block_on_surface = surf_id;
        g_swap_blocked = false;
        g_swap_release = false;
      };
      auto wait_blocked = [&]() {
        std::unique_lock<std::mutex> lock(g_swap_test_lock);
        return g_swap_test_cv.wait_for(lock, std::chrono::seconds(2), [] { return g_swap_blocked; });
      };
      auto unblock = [&]() {
        {
          std::lock_guard<std::mutex> lock(g_swap_test_lock);
          g_swap_release = true;
        }
        g_swap_test_cv.notify_all();
      };
      auto wait_front = [&](uint32_t surf_id) {
        std::unique_lock<std::mutex> lock(g_swap_test_lock);
        return g_swap_test_cv.wait_for(lock, std::chrono::seconds(2), [&] {
          return !g_swap_presented.empty() && g_swap_presented.back() == surf_id &&
                 g_swap_surf_holds[surf_id - kSwapSurfBase].load(std::memory_order_acquire) == 1;
        });
      };
      auto holds_of = [](uint32_t surf_id) {
        return g_swap_surf_holds[surf_id - kSwapSurfBase].load(std::memory_order_acquire);
      };

      // A: Burst of eventless swaps while show_swaps is blocked coalesces to the latest frame.
      arm_block(100);
      check_child("enqueue first eventless swap", sendFrame(10, 100) == 0);
      check_child("show_swaps blocked on surface 100", wait_blocked());
      for (uint32_t s = 101; s <= 110; ++s) check_child("enqueue burst swap", sendFrame(s, s) == 0);
      bool all_dropped = true;
      for (uint32_t s = 101; s <= 109; ++s) {
        if (holds_of(s) != 0) all_dropped = false;
      }
      check_child("superseded eventless swaps released holds immediately", all_dropped);
      check_child("latest queued eventless swap keeps its hold", holds_of(110) == 1);
      unblock();
      check_child("latest eventless swap 110 presented after resume", wait_front(110));
      check_child("previous front surface 100 released", holds_of(100) == 0);

      // B: Evented swap is preserved while subsequent eventless swaps still coalesce.
      arm_block(111);
      check_child("enqueue blocker swap 111", sendFrame(111, 111) == 0);
      check_child("show_swaps blocked on surface 111", wait_blocked());
      check_child("enqueue evented swap 112", sendFrame(112, 112, 0x3001) == 0);
      check_child("enqueue eventless swap 113", sendFrame(113, 113) == 0);
      check_child("enqueue eventless swap 114", sendFrame(114, 114) == 0);
      check_child("evented swap 112 preserved in queue", holds_of(112) == 1);
      check_child("superseded eventless swap 113 released immediately", holds_of(113) == 0);
      check_child("latest eventless swap 114 queued", holds_of(114) == 1);
      unblock();
      check_child("eventless swap 114 presented after evented swap 112", wait_front(114));

      // C: swaps_blank() drops a queued eventless swap immediately.
      arm_block(115);
      check_child("enqueue blocker swap 115", sendFrame(115, 115) == 0);
      check_child("show_swaps blocked on surface 115", wait_blocked());
      check_child("enqueue eventless swap 116", sendFrame(116, 116) == 0);
      check_child("queued swap 116 held before blank", holds_of(116) == 1);
      check_child("RequestPowerChange(0) blanks queue", sendPower(0) == 0);
      check_child("swaps_blank dropped queued eventless swap 116 immediately", holds_of(116) == 0);
      unblock();
      check_child("enqueue post-blank swap 117", sendFrame(117, 117) == 0);
      check_child("post-blank swap 117 presented", wait_front(117));

      // D: An incoming evented swap preserves a preceding queued eventless swap.
      arm_block(118);
      check_child("enqueue blocker swap 118", sendFrame(118, 118) == 0);
      check_child("show_swaps blocked on surface 118", wait_blocked());
      check_child("enqueue eventless swap 119", sendFrame(119, 119) == 0);
      check_child("enqueue evented swap 120", sendFrame(120, 120, 0x3001) == 0);
      check_child("queued eventless swap 119 preserved before evented swap 120", holds_of(119) == 1);
      check_child("evented swap 120 queued", holds_of(120) == 1);
      unblock();
      check_child("evented swap 120 presented after eventless swap 119", wait_front(120));

      // E: Blanking after evented -> queued eventless still delivers the evented swap's release signal.
      arm_block(121);
      check_child("enqueue evented swap 121", sendFrame(121, 121, 0x3002, 42) == 0);
      check_child("show_swaps blocked on evented swap 121", wait_blocked());
      check_child("enqueue eventless swap 122", sendFrame(122, 122) == 0);
      check_child("queued eventless swap 122 held before blank", holds_of(122) == 1);
      check_child("RequestPowerChange(0) blanks queue after evented swap", sendPower(0) == 0);
      check_child("swaps_blank dropped eventless swap 122", holds_of(122) == 0);
      unblock();
      {
        std::unique_lock<std::mutex> lock(g_swap_test_lock);
        const bool got_sig = g_swap_test_cv.wait_for(lock, std::chrono::seconds(2), [] {
          for (const auto& s : g_swap_signaled)
            if (s.first == 2 && s.second == 42) return true;
          return false;
        });
        check_child("blank signaled earlier evented swap 121 release event", got_sig);
      }

      // F: Unusable surfaces (missing or invalid layout) must not displace a valid queued frame.
      arm_block(123);
      check_child("enqueue blocker swap 123", sendFrame(123, 123) == 0);
      check_child("show_swaps blocked on surface 123", wait_blocked());
      check_child("enqueue valid eventless swap 124", sendFrame(124, 124) == 0);
      check_child("enqueue missing surface swap 999", sendFrame(125, 999) == 0);
      check_child("enqueue invalid-layout surface swap", sendFrame(126, kInvalidLayoutSurf) == 0);
      check_child("valid swap 124 preserved behind missing and invalid-layout swaps", holds_of(124) == 1);
      unblock();
      check_child("valid swap 124 presented after resume", wait_front(124));
      {
        std::unique_lock<std::mutex> lock(g_swap_test_lock);
        const bool drained = g_swap_test_cv.wait_for(
            lock, std::chrono::seconds(2), [&] { return holds_of(kInvalidLayoutSurf) == 0; });
        check_child("invalid-layout swap drained and unheld", drained);
      }
      check_child("valid swap 124 stayed front buffer", holds_of(124) == 1);

      const std::vector<uint32_t> want = {100, 110, 111, 112, 114, 115, 117, 118, 119, 120, 121, 123, 124};
      {
        std::lock_guard<std::mutex> lock(g_swap_test_lock);
        check_child("presented exact non-superseded sequence", g_swap_presented == want);
      }

      // G: Burst of evented swaps queued behind a blocked swap fast-retires superseded
      // frames: releases their signals immediately without presenting them, then presents
      // only the latest evented frame.
      {
        arm_block(128);
        check_child("enqueue blocker swap 128", sendFrame(128, 128) == 0);
        check_child("show_swaps blocked on surface 128", wait_blocked());
        size_t presented_before = 0;
        {
          std::lock_guard<std::mutex> lock(g_swap_test_lock);
          presented_before = g_swap_presented.size();
        }
        for (uint32_t i = 0; i < 5; ++i) {
          check_child("enqueue evented burst swap",
                      sendFrame(129 + i, 129 + i, 0x3003, 101 + i) == 0);
        }
        unblock();
        check_child("latest evented swap 133 presented after burst", wait_front(133));
        {
          std::unique_lock<std::mutex> lock(g_swap_test_lock);
          const bool got_all_superseded = g_swap_test_cv.wait_for(
              lock, std::chrono::seconds(2), [] {
                for (uint64_t v = 101; v <= 104; ++v) {
                  bool found = false;
                  for (const auto& s : g_swap_signaled)
                    if (s.first == 3 && s.second == v) { found = true; break; }
                  if (!found) return false;
                }
                return true;
              });
          check_child("superseded evented swaps 129..132 released signals immediately",
                      got_all_superseded);
          const std::vector<uint32_t> after(g_swap_presented.begin() + presented_before,
                                            g_swap_presented.end());
          const std::vector<uint32_t> want_after = {133};
          check_child("superseded evented swaps 129..132 skipped present()",
                      after == want_after);
        }
        bool holds_ok = holds_of(133) == 1;
        for (uint32_t s = 129; s <= 132; ++s)
          if (holds_of(s) != 0) holds_ok = false;
        check_child("superseded evented swaps hold 0 and latest swap 133 holds 1", holds_ok);
      }

      // I: Circular release dependency — when uncopied frame A still holds signal (5, 200)
      // in `shown`, superseded evented frame B MUST release A's signal BEFORE waiting on
      // B's producer wait event (6, 201), avoiding a 1-second deadlock.
      {
        static std::atomic<bool> g_case_i_front_retired{false};
        static std::atomic<bool> g_case_i_hook_saw_release{false};
        g_case_i_front_retired.store(false);
        g_case_i_hook_saw_release.store(false);
        g_swap_wait_hook = [](uint64_t name, uint64_t value, uint32_t timeout_ms) -> bool {
          if (name == 6 && value == 201) {
            std::unique_lock<std::mutex> lock(g_swap_test_lock);
            const bool released = g_swap_test_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), [] {
              for (const auto& s : g_swap_signaled)
                if (s.first == 5 && s.second == 200) return true;
              return false;
            });
            g_case_i_hook_saw_release.store(released);
            lock.unlock();
            if (released && hostlink::g_front_lock) {
              hostlink::Picture pic{};
              const bool acquired = hostlink::g_front_lock(&pic);
              if (acquired && hostlink::g_front_unlock) hostlink::g_front_unlock();
              g_case_i_front_retired.store(!acquired);
            }
            return released;
          }
          return true;
        };
        static std::atomic<int> g_case_i_changed_before_c{0};
        static std::atomic<int> g_case_i_changed_at_c{0};
        static std::atomic<bool> g_case_i_c_readable{false};
        g_case_i_changed_at_c.store(0);
        g_case_i_c_readable.store(false);
        g_present_surface_hook = [](uint32_t surface, bool*) -> bool {
          if (surface == 136) {
            g_case_i_changed_at_c.store(g_changed_calls);
            if (hostlink::g_front_lock) {
              hostlink::Picture pic{};
              const bool ok = hostlink::g_front_lock(&pic);
              if (ok && hostlink::g_front_unlock) hostlink::g_front_unlock();
              g_case_i_c_readable.store(ok);
            }
          }
          return false;
        };
        // Present A (134) so its signal (5, 200) sits in `shown` (present returns copied=false).
        arm_block(134);
        check_child("enqueue evented frame A (134)", sendFrame(134, 134, 0x3005, 200) == 0);
        check_child("show_swaps blocked on frame A (134)", wait_blocked());
        // Enqueue B (135, waits on (6, 201) which depends on A's release (5, 200)) and C (136).
        check_child("enqueue dependent evented swap B (135)",
                    sendFrame(135, 135, 0x3005, 201, 0x3006, 201) == 0);
        check_child("enqueue valid successor evented swap C (136)",
                    sendFrame(136, 136, 0x3005, 202) == 0);
        g_case_i_changed_before_c.store(g_changed_calls);
        const auto t0 = std::chrono::steady_clock::now();
        unblock();
        check_child("successor swap C (136) presented after releasing A", wait_front(136));
        const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - t0).count();
        check_child("circular release broke promptly (< 500 ms)", elapsed_ms < 500);
        check_child("case I hook observed A release before B wait returned",
                    g_case_i_hook_saw_release.load());
        check_child("panel reader cannot acquire released front A while B waits",
                    g_case_i_front_retired.load());
        check_child("missed scan re-notified panel link before C's hidden present wait",
                    g_case_i_changed_at_c.load() > g_case_i_changed_before_c.load());
        check_child("replacement front C is readable when missed-scan notification fires",
                    g_case_i_c_readable.load());
        g_swap_wait_hook = nullptr;
        g_present_surface_hook = nullptr;
      }

      // J1: Missing-surface evented successor directly after a valid evented frame
      // must NOT displace it.
      {
        arm_block(137);
        check_child("enqueue blocker swap 137", sendFrame(137, 137) == 0);
        check_child("show_swaps blocked on surface 137", wait_blocked());
        size_t presented_before = 0;
        {
          std::lock_guard<std::mutex> lock(g_swap_test_lock);
          presented_before = g_swap_presented.size();
        }
        check_child("enqueue valid evented swap V1 (138)", sendFrame(138, 138, 0x3007, 300) == 0);
        check_child("enqueue missing-surface evented swap (139)", sendFrame(139, 999, 0x3007, 301) == 0);
        unblock();
        std::unique_lock<std::mutex> lock(g_swap_test_lock);
        const bool v_presented = g_swap_test_cv.wait_for(lock, std::chrono::seconds(2), [&] {
          for (size_t i = presented_before; i < g_swap_presented.size(); ++i)
            if (g_swap_presented[i] == 138) return true;
          return false;
        });
        check_child("valid evented swap V1 (138) was NOT displaced by missing successor", v_presented);
        const bool v_signaled = g_swap_test_cv.wait_for(lock, std::chrono::seconds(2), [] {
          for (const auto& s : g_swap_signaled)
            if (s.first == 7 && s.second == 300) return true;
          return false;
        });
        check_child("valid evented swap V1 (138) signal released", v_signaled);
      }

      // J2: Invalid-layout evented successor directly after a valid evented frame
      // must NOT displace it.
      {
        arm_block(140);
        check_child("enqueue blocker swap 140", sendFrame(140, 140) == 0);
        check_child("show_swaps blocked on surface 140", wait_blocked());
        size_t presented_before = 0;
        {
          std::lock_guard<std::mutex> lock(g_swap_test_lock);
          presented_before = g_swap_presented.size();
        }
        check_child("enqueue valid evented swap V2 (141)", sendFrame(141, 141, 0x3007, 310) == 0);
        check_child("enqueue invalid-layout evented swap (142)",
                    sendFrame(142, kInvalidLayoutSurf, 0x3007, 311) == 0);
        unblock();
        std::unique_lock<std::mutex> lock(g_swap_test_lock);
        const bool v_presented = g_swap_test_cv.wait_for(lock, std::chrono::seconds(2), [&] {
          for (size_t i = presented_before; i < g_swap_presented.size(); ++i)
            if (g_swap_presented[i] == 141) return true;
          return false;
        });
        check_child("valid evented swap V2 (141) was NOT displaced by invalid-layout successor",
                    v_presented);
        const bool v_signaled = g_swap_test_cv.wait_for(lock, std::chrono::seconds(2), [] {
          for (const auto& s : g_swap_signaled)
            if (s.first == 7 && s.second == 310) return true;
          return false;
        });
        check_child("valid evented swap V2 (141) signal released", v_signaled);
      }

      // K1: Sustained hidden burst throughput — within kHiddenRetryIntervalMs (100 ms),
      // ALL superseded evented swaps drain without calling present() (not capped at 4 skips /
      // 50 FPS), keeping queue depth bounded at 60/120+ FPS.
      {
        arm_block(143);
        check_child("enqueue blocker swap 143", sendFrame(143, 143) == 0);
        check_child("show_swaps blocked on surface 143", wait_blocked());
        size_t presented_before = 0;
        {
          std::lock_guard<std::mutex> lock(g_swap_test_lock);
          presented_before = g_swap_presented.size();
        }
        for (uint32_t i = 0; i < 20; ++i) {
          check_child("enqueue hidden burst swap",
                      sendFrame(144 + i, 144 + i, 0x3008, 400 + i) == 0);
        }
        unblock();
        check_child("latest hidden burst swap 163 presented", wait_front(163));
        {
          std::unique_lock<std::mutex> lock(g_swap_test_lock);
          const bool got_all = g_swap_test_cv.wait_for(lock, std::chrono::seconds(2), [] {
            for (uint64_t v = 400; v <= 418; ++v) {
              bool found = false;
              for (const auto& s : g_swap_signaled)
                if (s.first == 8 && s.second == v) { found = true; break; }
              if (!found) return false;
            }
            return true;
          });
          check_child("all 19 superseded hidden burst swaps released signals", got_all);
          const std::vector<uint32_t> after(g_swap_presented.begin() + presented_before,
                                            g_swap_presented.end());
          const std::vector<uint32_t> want_after = {163};
          check_child("hidden burst skipped all 19 superseded swaps in one pass",
                      after == want_after);
        }
        bool holds_ok = holds_of(163) == 1;
        for (uint32_t s = 144; s <= 162; ++s)
          if (holds_of(s) != 0) holds_ok = false;
        check_child("hidden burst released holds for 144..162 and kept 163", holds_ok);
      }

      // K2: Time-based host retry — under continuous slow evented traffic where producer
      // waits keep the queue non-empty past kHiddenRetryIntervalMs (100 ms), show_swaps
      // MUST call present() again before the queue drains and stay on the host once resumed.
      {
        static std::vector<uint32_t> g_case_k_host_presents;
        g_case_k_host_presents.clear();
        arm_block(164);
        check_child("enqueue blocker swap 164", sendFrame(164, 164) == 0);
        check_child("show_swaps blocked on surface 164", wait_blocked());
        g_swap_wait_hook = [](uint64_t name, uint64_t, uint32_t) -> bool {
          if (name == 9) {
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
          }
          return true;
        };
        g_present_surface_hook = [](uint32_t surface, bool* copied) -> bool {
          if (surface == 0) return false;
          {
            std::lock_guard<std::mutex> lock(g_swap_test_lock);
            g_case_k_host_presents.push_back(surface);
          }
          if (copied) *copied = true;
          g_swap_test_cv.notify_all();
          return true;
        };
        // Each swap waits 30 ms on port 9; after >= 100 ms elapsed, the next swap forces
        // present() while successors remain queued, flips g_front_on_host=true, and the
        // remaining swaps stay on the host.
        for (uint32_t i = 0; i < 8; ++i) {
          check_child("enqueue slow continuous evented swap",
                      sendFrame(165 + i, 165 + i, 0x3008, 500 + i, 0x3009, 1 + i) == 0);
        }
        unblock();
        {
          std::unique_lock<std::mutex> lock(g_swap_test_lock);
          const bool got_172 = g_swap_test_cv.wait_for(lock, std::chrono::seconds(4), [] {
            for (uint32_t s : g_case_k_host_presents)
              if (s == 172) return true;
            return false;
          });
          check_child("slow continuous traffic resumed host presentation through swap 172", got_172);
          bool consecutive_to_172 = g_case_k_host_presents.size() >= 2 &&
                                    g_case_k_host_presents.front() >= 165 &&
                                    g_case_k_host_presents.front() < 172 &&
                                    g_case_k_host_presents.back() == 172;
          for (size_t i = 1; consecutive_to_172 && i < g_case_k_host_presents.size(); ++i) {
            if (g_case_k_host_presents[i] != g_case_k_host_presents[i - 1] + 1)
              consecutive_to_172 = false;
          }
          check_child("host resumed before queue drained and presented every subsequent swap consecutively",
                      consecutive_to_172);
        }
        g_swap_wait_hook = nullptr;
        g_present_surface_hook = nullptr;
      }

      // L: Two-plane XR10 (b3a8) scanout validation — accept valid b3a8 surfaces and mark
      // Picture::xr, while rejecting two-plane non-b3a8 surfaces with matching first-plane
      // geometry and b3a8 surfaces with an invalid alpha plane without displacing a valid frame.
      {
        check_child("enqueue valid two-plane b3a8 XR10 swap", sendFrame(173, kXr10Surf) == 0);
        check_child("valid two-plane b3a8 XR10 swap presented", wait_front(kXr10Surf));
        hostlink::Picture pic{};
        const bool locked = hostlink::g_front_lock && hostlink::g_front_lock(&pic);
        if (locked && hostlink::g_front_unlock) hostlink::g_front_unlock();
        check_child("presented b3a8 XR10 picture has bgr10xr=true and colour plane geometry",
                    locked && pic.bgr10xr && !pic.rgba16f && pic.width == 64 && pic.height == 64 &&
                        pic.bytes_per_row == 64 * 4 && pic.pixels == g_fake_desktop_xr10);

        arm_block(174);
        check_child("enqueue blocker swap 174", sendFrame(174, 174) == 0);
        check_child("show_swaps blocked on surface 174", wait_blocked());
        check_child("enqueue valid swap 175", sendFrame(175, 175) == 0);
        check_child("enqueue non-b3a8 two-plane swap", sendFrame(176, kInvalidTwoPlaneSurf) == 0);
        check_child("enqueue bad-alpha b3a8 swap", sendFrame(177, kInvalidXr10AlphaSurf) == 0);
        check_child("valid swap 175 preserved behind non-b3a8 and bad-alpha swaps",
                    holds_of(175) == 1);
        unblock();
        check_child("valid swap 175 presented after invalid two-plane swaps", wait_front(175));
        {
          std::unique_lock<std::mutex> lock(g_swap_test_lock);
          const bool drained = g_swap_test_cv.wait_for(lock, std::chrono::seconds(2), [&] {
            return holds_of(kInvalidTwoPlaneSurf) == 0 && holds_of(kInvalidXr10AlphaSurf) == 0;
          });
          check_child("invalid two-plane swaps drained and unheld", drained);
        }
        hostlink::Picture bgra{};
        const bool bgra_locked = hostlink::g_front_lock && hostlink::g_front_lock(&bgra);
        if (bgra_locked && hostlink::g_front_unlock) hostlink::g_front_unlock();
        check_child("front buffer stayed valid BGRA swap 175",
                    bgra_locked && !bgra.bgr10xr && bgra.pixels == g_fake_desktop_bgra &&
                        holds_of(175) == 1);
      }

      // M & N: Explicit hidden display (via kPresent or combined kSwap) paces SwapEnd,
      // keeps the latest declined frame in g_front for reconnecting/panel viewers while
      // releasing replaced holds, opts into steady pacing on subsequent hidden presents,
      // returns to async SwapEnd on resume, and wakes paced SwapEnd early on swaps_blank().
      {
        auto wait_unheld = [&](uint32_t surf_id) {
          std::unique_lock<std::mutex> lock(g_swap_test_lock);
          return g_swap_test_cv.wait_for(lock, std::chrono::seconds(2), [&] { return holds_of(surf_id) == 0; });
        };
        auto wait_sig = [&](uint64_t val) {
          std::unique_lock<std::mutex> lock(g_swap_test_lock);
          return g_swap_test_cv.wait_for(lock, std::chrono::seconds(2), [&] {
            for (const auto& s : g_swap_signaled)
              if (s.first == 8 && s.second == val) return true;
            return false;
          });
        };
        auto has_front_picture = [&]() -> bool {
          if (!hostlink::g_front_lock || !hostlink::g_front_unlock) return false;
          hostlink::Picture pic{};
          if (!hostlink::g_front_lock(&pic)) return false;
          const bool ok = pic.pixels != nullptr && pic.width > 0 && pic.height > 0;
          hostlink::g_front_unlock();
          return ok;
        };
        auto send_ms = [&](uint32_t surf, uint64_t sig, int64_t* elapsed_ms) {
          const auto t0 = std::chrono::steady_clock::now();
          const int rc = sendFrame(surf, surf, 0x3008, sig);
          *elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0).count();
          return rc;
        };

        // M: Hidden kPresent pacing, front-picture retention, steady opt-in, and resume.
        static std::atomic<bool> g_case_m_hidden{true};
        static std::atomic<int> g_case_m_last_pace{-1};
        g_case_m_hidden.store(true);
        g_case_m_last_pace.store(-1);
        g_present_hidden_hook = [](uint32_t surface, bool* copied, bool* hidden, bool pace_hidden) -> bool {
          if (surface == 0) return false;
          g_case_m_last_pace.store(pace_hidden ? 1 : 0);
          std::this_thread::sleep_for(std::chrono::milliseconds(80));
          const bool is_hidden = g_case_m_hidden.load();
          if (copied) *copied = !is_hidden;
          if (hidden) *hidden = is_hidden;
          return !is_hidden;
        };
        const int changed_before_m = g_changed_calls;
        check_child("enqueue first hidden swap 178", sendFrame(178, 178, 0x3008, 600) == 0);
        check_child("first hidden swap 178 kept as panel front", wait_front(178));
        check_child("first hidden swap 178 sent pace_hidden=false", g_case_m_last_pace.load() == 0);
        check_child("first hidden swap 178 notified panel link and stays readable",
                    g_changed_calls > changed_before_m && has_front_picture());

        const int changed_before_179 = g_changed_calls;
        int64_t hidden_ms = 0;
        check_child("enqueue paced hidden swap 179", send_ms(179, 601, &hidden_ms) == 0);
        check_child("hidden SwapEnd paced caller to show_swaps wait (>= 60 ms)", hidden_ms >= 60);
        check_child("steady hidden swap 179 sent pace_hidden=true", g_case_m_last_pace.load() == 1);
        check_child("previous hidden swap 178 unheld and signaled when replaced",
                    wait_unheld(178) && wait_sig(600));
        check_child("paced hidden swap 179 notified viewer and remains readable on idle",
                    g_changed_calls > changed_before_179 && holds_of(179) == 1 && has_front_picture());

        // Resume: swap 180 clears hidden pacing; swap 181 returns to async SwapEnd.
        g_case_m_hidden.store(false);
        check_child("enqueue resuming swap 180", sendFrame(180, 180, 0x3008, 602) == 0);
        g_case_m_last_pace.store(-1);
        int64_t resume_ms = 0;
        check_child("enqueue foreground swap 181 after resume", send_ms(181, 603, &resume_ms) == 0);
        check_child("SwapEnd returned to async immediately after resume (< 60 ms)", resume_ms < 60);
        check_child("resumed swap 181 completed on host with pace_hidden=false",
                    wait_sig(603) && g_case_m_last_pace.load() == 0);

        // A display that shows its pictures but takes longer for each than the compositor draws
        // them: here each waits until it is let go. SwapEnd returns with kSwapsPending swaps
        // unshown, no more, and long before the second it waits at most.
        static std::vector<uint32_t> g_slow_shown;
        static size_t g_slow_allowed = 0;
        const auto case_m_hook = g_present_hidden_hook;
        g_present_hidden_hook = [](uint32_t surface, bool* copied, bool* hidden, bool) -> bool {
          if (surface == 0) return false;
          std::unique_lock<std::mutex> lock(g_swap_test_lock);
          g_swap_test_cv.wait_for(lock, std::chrono::seconds(4),
                                  [] { return g_slow_shown.size() < g_slow_allowed; });
          g_slow_shown.push_back(surface);
          if (copied) *copied = true;
          if (hidden) *hidden = false;
          return true;
        };
        auto slow_shown = [] {
          std::lock_guard<std::mutex> lock(g_swap_test_lock);
          return g_slow_shown.size();
        };
        auto slow_allow = [](size_t pictures) {
          {
            std::lock_guard<std::mutex> lock(g_swap_test_lock);
            g_slow_allowed = pictures;
          }
          g_swap_test_cv.notify_all();
        };
        // SwapEnd with two swaps before it, the first of which is let go 100 ms later: whether it
        // returned only then, and not for the second it waits at most.
        auto third_waited = [&](uint32_t surf, uint64_t sig, size_t pictures) {
          std::atomic<bool> let_go{false};
          std::thread host([&] {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            let_go.store(true);
            slow_allow(pictures);
          });
          int64_t elapsed_ms = 0;
          const bool sent = send_ms(surf, sig, &elapsed_ms) == 0;
          const bool waited = let_go.load();
          host.join();
          return sent && waited && elapsed_ms < 900;
        };
        int64_t slow_ms[2] = {};
        check_child("enqueue swap 185 on a slow display", send_ms(185, 610, &slow_ms[0]) == 0);
        check_child("enqueue swap 186 behind it", send_ms(186, 611, &slow_ms[1]) == 0);
        check_child("SwapEnd returned at once with one swap before it, or none",
                    slow_ms[0] < 900 && slow_ms[1] < 900 && slow_shown() == 0);
        check_child("SwapEnd of 187 waited for the first of two swaps before it, and no longer",
                    third_waited(187, 612, 1) && slow_shown() == 1);
        slow_allow(3);
        check_child("every swap of the slow display was released",
                    wait_sig(610) && wait_sig(611) && wait_sig(612));

        // An eventless swap that another replaced is none that waits: behind 188 and 190,
        // SwapEnd of 191 returns once 188 is shown.
        check_child("enqueue swap 188 on the slow display", send_ms(188, 613, &slow_ms[0]) == 0);
        check_child("enqueue eventless swap 189", sendFrame(189, 189) == 0);
        check_child("enqueue eventless swap 190 in its place", sendFrame(190, 190) == 0);
        check_child("SwapEnd of 191 did not count the replaced swap",
                    third_waited(191, 614, 4) && slow_shown() == 4);
        slow_allow(6);
        check_child("the swaps around the replaced one were released", wait_sig(613) && wait_sig(614));
        {
          std::lock_guard<std::mutex> lock(g_swap_test_lock);
          check_child("the slow display showed every swap but the replaced one, in order",
                      g_slow_shown == std::vector<uint32_t>({185, 186, 187, 188, 190, 191}));
        }
        g_present_hidden_hook = case_m_hook;

        // N: Combined kSwap hide transition and swaps_blank() early wakeup.
        static std::atomic<int> g_case_n_swaps{0};
        static std::atomic<bool> g_case_n_entered_sleep{false};
        static std::atomic<bool> g_case_n_release_sleep{false};
        static std::atomic<bool> g_case_n_exited_sleep{false};
        g_case_n_swaps.store(0);
        g_case_m_hidden.store(true);
        g_case_m_last_pace.store(-1);
        const int changed_before_n = g_changed_calls;
        g_swap_surface_hook = [](uint32_t, bool* hidden) -> gpulink::SwapResult {
          g_case_n_swaps.fetch_add(1);
          if (hidden) *hidden = true;
          return gpulink::SwapResult::Panel;
        };
        // After the slow display's copied swap 191, g_front_on_host is true and shown is empty,
        // so 1 wait + 1 signal takes the combined kSwap path. IOSurface token 0x3212
        // and the legacy connection 0x3008 both name host event 8.
        check_child("enqueue first hidden swap 182 via combined kSwap",
                    sendFrame(182, 182, 0x3212, 604, 0x3008, 604) == 0);
        check_child("combined kSwap hidden frame 182 kept as panel front", wait_front(182));
        check_child("combined kSwap hook ran, notified viewer, and stays readable",
                    g_case_n_swaps.load() == 1 && g_changed_calls > changed_before_n &&
                        holds_of(182) == 1 && has_front_picture());

        int64_t kswap_paced_ms = 0;
        check_child("enqueue hidden swap 183 paced after kSwap transition",
                    send_ms(183, 605, &kswap_paced_ms) == 0);
        check_child("SwapEnd paced immediately after kSwap hide (>= 60 ms) with pace_hidden=true",
                    kswap_paced_ms >= 60 && g_case_m_last_pace.load() == 1);
        check_child("combined kSwap hidden frame 182 unheld when replaced by 183", wait_unheld(182));

        // swaps_blank() wakes a paced hidden SwapEnd without waiting out a long hidden sleep.
        g_case_n_entered_sleep.store(false);
        g_case_n_release_sleep.store(false);
        g_case_n_exited_sleep.store(false);
        g_present_hidden_hook = [](uint32_t surface, bool* copied, bool* hidden, bool) -> bool {
          if (surface == 0) return false;
          if (copied) *copied = false;
          if (hidden) *hidden = true;
          g_case_n_entered_sleep.store(true);
          for (int i = 0; i < 120 && !g_case_n_release_sleep.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
          g_case_n_exited_sleep.store(true);
          return false;
        };

        // One eventless swap replaces two that wait on the hidden display, the second of them
        // with a picture that cannot be shown. Both their SwapEnds return with it, and not after
        // the two seconds they wait at most.
        {
          auto held = [&](uint32_t surf_id, int holds) {
            for (int i = 0; i < 400 && holds_of(surf_id) != holds; ++i)
              std::this_thread::sleep_for(std::chrono::milliseconds(5));
            // SwapEnd holds the surface just before it queues the swap.
            if (holds) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            return holds_of(surf_id) == holds;
          };
          std::atomic<int> returned{0};
          std::vector<std::thread> callers;
          auto call = [&](uint32_t swap_id, uint32_t surf_id) {
            callers.emplace_back([&returned, &sendFrame, swap_id, surf_id] {
              sendFrame(swap_id, surf_id);
              returned.fetch_add(1);
            });
          };
          call(192, 192);
          for (int i = 0; i < 400 && !g_case_n_entered_sleep.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
          call(193, 193);
          check_child("hidden swap 193 waits behind 192", held(193, 1));
          call(194, kInvalidLayoutSurf);
          check_child("hidden swap 194 waits behind 193", held(kInvalidLayoutSurf, 1));
          call(195, 195);
          check_child("hidden swap 195 replaced both", held(193, 0) && held(kInvalidLayoutSurf, 0));
          check_child("no SwapEnd returned before a picture was let go", returned.load() == 0);
          const auto t0 = std::chrono::steady_clock::now();
          g_case_n_release_sleep.store(true);
          for (std::thread& caller : callers) caller.join();
          check_child("every SwapEnd returned with the swap that replaced its own",
                      std::chrono::steady_clock::now() - t0 < std::chrono::milliseconds(1000));
        }
        g_case_n_entered_sleep.store(false);
        g_case_n_release_sleep.store(false);
        g_case_n_exited_sleep.store(false);
        std::thread blanker([&] {
          for (int i = 0; i < 100 && !g_case_n_entered_sleep.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
          std::this_thread::sleep_for(std::chrono::milliseconds(15));
          sendPower(0);
        });
        int64_t blank_ms = 0;
        check_child("enqueue hidden swap 184 interrupted by swaps_blank", send_ms(184, 606, &blank_ms) == 0);
        g_case_n_release_sleep.store(true);
        blanker.join();
        for (int i = 0; i < 100 && !g_case_n_exited_sleep.load(); ++i)
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
        check_child("swaps_blank woke paced SwapEnd early (< 350 ms)", blank_ms < 350);
        g_swap_surface_hook = nullptr;
        g_present_hidden_hook = nullptr;
      }
      sendPower(1);  // restore shared g_panel_on state
      _exit(child_fail ? 1 : 0);
    }
    int status = 0;
    expect("eventless swap coalescing and unhold",
           child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) &&
               WEXITSTATUS(status) == 0,
           1);
  }

  // The display's frame info (IOMobileFramebuffer's selectors 72 to 74 and notification 3):
  // the times the swaps were on the glass, which QuartzCore's display timer keeps its beat by.
  {
    auto fbMethod = [&](uint32_t selector, std::initializer_list<uint64_t> in, uint32_t scalar_out,
                        uint32_t inband_out, std::string* name = nullptr, std::vector<uint64_t>* scalars = nullptr) {
      std::string req, pl;
      put32(req, selector);
      put32(req, static_cast<uint32_t>(in.size()));
      for (uint64_t v : in) put64(req, v);
      put32(req, 0);  // no struct input
      put64(req, 0);  // ool_in
      put64(req, 0);  // ool_in_size
      put32(req, inband_out);
      put32(req, scalar_out);
      put64(req, 0);  // ool_addr
      put64(req, 0);  // ool_out
      int32_t ret = ask(2865, static_cast<uint32_t>(fb_conn), req, &pl, mig::Kobj::kIoConnect);
      if (ret) return ret;
      std::string bytes = inbandFrom(pl);
      if (name) *name = std::string(bytes.c_str());
      size_t at = 4 + ((bytes.size() + 3) & ~size_t{3});
      if (scalars && at + 4 <= pl.size()) {
        scalars->assign(u32At(pl, at), 0);
        if (at + 4 + scalars->size() * 8 <= pl.size()) memcpy(scalars->data(), pl.data() + at + 4, scalars->size() * 8);
      }
      return ret;
    };
    const uint64_t interval = commpage::kFrequency / 60;
    std::string name;
    std::vector<uint64_t> told;

    // Nothing tells when a swap was on the glass without the GPU's host: no value is named,
    // and the compositor's timer runs free.
    expect("frame info: asked of a display no host shows", fbMethod(74, {0}, 2, 0x40, &name, &told), 0);
    expect("frame info: no value without a host", told.size() == 2 && told[0] == 0 && name.empty() ? 1 : 0, 1);
    expect("frame info: no queue without a host",
           hid_request(2863, mig::Kobj::kIoConnect, fb_conn, 3).ret, static_cast<int32_t>(0xe00002c7));

    gpu::hosted = true;
    expect("frame info: the first value", fbMethod(74, {0}, 2, 0x40, &name, &told), 0);
    expect("frame info: two values, by a data queue", told.size() == 2 && told[0] == 2 && told[1] == 1 ? 1 : 0, 1);
    expect("frame info: value 0 is the presentation time", name == "Presentation_time" ? 1 : 0, 1);
    expect("frame info: the second value", fbMethod(74, {1}, 2, 0x40, &name), 0);
    expect("frame info: value 1 is the presentation asked for", name == "Requested_presentation" ? 1 : 0, 1);
    expect("frame info: no third value", fbMethod(74, {2}, 2, 0x40), static_cast<int32_t>(0xe00002c2));

    // As the framework sets it up: the queue's port and memory, the values wanted, then on.
    auto port = hid_request(2818, mig::Kobj::kIoConnect, fb_conn, 3);
    auto mapped = hid_request(2863, mig::Kobj::kIoConnect, fb_conn, 3);
    uint64_t addr = 0, size = 0;
    if (mapped.payload.size() >= 16) {
      memcpy(&addr, mapped.payload.data(), 8);
      memcpy(&size, mapped.payload.data() + 8, 8);
    }
    expect("frame info: the queue's port and memory", port.ret == 0 && mapped.ret == 0 && addr && size == 0x4000 ? 1 : 0, 1);
    const uint32_t* queue = reinterpret_cast<const uint32_t*>(addr);
    if (!queue) return 1;
    expect("frame info: an empty queue of its size", queue[0] == 0x4000 - 12 - 28 && queue[1] == queue[2] ? 1 : 0, 1);
    // The next entry of the queue, as the framework reads one: its size, then 64-bit words.
    uint32_t read_to = queue[2];
    std::vector<uint64_t> words;
    auto report = [&]() {
      words.clear();
      if (queue[2] == read_to) return false;
      uint32_t bytes = 0;
      const uint8_t* entry = reinterpret_cast<const uint8_t*>(queue + 3) + read_to;
      memcpy(&bytes, entry, 4);
      words.assign(bytes / 8, 0);
      memcpy(words.data(), entry + 4, bytes);
      read_to += 4 + bytes;
      return true;
    };
    const uint32_t off_ids[5] = {20, 7, 0, 0, 0};
    commpage::now = 100 * interval + 5;
    expect("frame info: a swap before it is on", sendSwap(off_ids, zero_dst, 1, 1), 0);
    expect("frame info: nothing told while off", report() ? 1 : 0, 0);

    const int spawned = g_thread_spawns;
    expect("frame info: the values wanted", fbMethod(73, {3, 3}, 0, 0), 0);
    expect("frame info: on", fbMethod(72, {0x1000, 0x2000, 3, 0}, 0, 0), 0);
    expect("frame info: a thread carries the host's reports", g_thread_spawns, spawned + 1);
    void* (*carry)(void*) = g_thread_body;
    if (!carry) return 1;

    // A swap the host does not show (the panel link carries it) is told of at once, at the
    // last beat of a clock from mach time 0: the timer stays where it runs with no report.
    const uint32_t first_ids[5] = {21, 7, 0, 0, 0};
    expect("frame info: a swap the panel link carries", sendSwap(first_ids, zero_dst, 1, 101 * interval), 0);
    expect("frame info: told of at once", report() ? 1 : 0, 1);
    expect("frame info: the report's values and swap", words.size() == 4 && words[0] == 3 && words[1] == 21 ? 1 : 0, 1);
    expect("frame info: at the last beat from time 0", words.size() == 4 && words[2] == 100 * interval ? 1 : 0, 1);
    expect("frame info: what the swap asked for", words.size() == 4 && words[3] == 101 * interval ? 1 : 0, 1);

    // Swaps the host's screen has shown are told of with the screen's times, each less the lead
    // its compositor took the frame by: the beat falls where the compositor takes a frame.
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const uint64_t start_ns = static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec) -
                              2000000000ull;
    auto ticks = [](uint64_t ns) { return ns * commpage::kTimebaseDenom / commpage::kTimebaseNumer; };
    // `count` swaps from `swap` on, a refresh apart on the glass, each taken `lead_ns` before:
    // how many were told of `off_ns` before their time on the glass (the clock is read twice to
    // make a mach time of one of its own, so by up to the time between the two reads after).
    uint32_t frame = 0;
    auto shows = [&](uint32_t swap, uint32_t count, uint64_t lead_ns, uint64_t off_ns) {
      for (uint32_t i = 0; i < count; ++i)
        gpu::shown_swaps.push_back({swap + i, start_ns + (frame + i) * 16666667ull, lead_ns});
      carry(nullptr);
      int32_t right = 0;
      for (uint32_t i = 0; i < count; ++i) {
        const uint64_t want = ticks(start_ns + (frame + i) * 16666667ull - off_ns);
        right += report() && words.size() == 3 && words[0] == 1 && words[1] == swap + i && words[2] >= want &&
                 words[2] - want < ticks(200000);
      }
      frame += count;
      return right;
    };
    commpage::follows_clock = true;
    expect("frame info: swaps the screen showed, at their times less the lead", shows(22, 15, 10000000, 10000000), 15);
    // The lead wobbles with the compositor's wake: under a sixteenth of a refresh it is not
    // followed, so the beat stays as steady as the panel's own times; past that it is.
    expect("frame info: a lead that wobbles is not followed", shows(37, 15, 10500000, 10000000), 15);
    expect("frame info: a lead that moved is, once most frames have it", shows(52, 7, 12000000, 10000000), 7);
    expect("frame info: the frame it is followed at", shows(59, 1, 12000000, 12000000), 1);
    expect("frame info: and from then on", shows(60, 7, 12000000, 12000000), 7);

    // A time the lead would put after now is told as now (QuartzCore takes none yet to come),
    // and no time goes back.
    commpage::follows_clock = false;
    commpage::now = ticks(start_ns + 10000000000ull);
    gpu::shown_swaps = {{70, start_ns + 5000000000ull, 12000000}, {71, start_ns, 12000000}};
    {
      // The stub's clock stands still while the host's runs: 5 s after the start is yet to come.
      carry(nullptr);
      expect("frame info: no time yet to come", report() && words.size() == 3 && words[2] == commpage::now ? 1 : 0, 1);
      expect("frame info: no time before the last", report() && words.size() == 3 && words[2] == commpage::now ? 1 : 0, 1);
    }

    // A swap whose time nothing tells keeps the beat the times before it set.
    const uint64_t last = commpage::now;
    gpu::shown_swaps = {{72, 0, 0}};
    commpage::now = last + 3 * interval + 7;
    carry(nullptr);
    expect("frame info: a swap with no time, on the beat kept",
           report() && words.size() == 3 && words[1] == 72 && words[2] == last + 3 * interval ? 1 : 0, 1);

    // Off: nothing more is told.
    expect("frame info: off", fbMethod(72, {0, 0, 3, 0}, 0, 0), 0);
    const uint32_t last_ids[5] = {28, 7, 0, 0, 0};
    expect("frame info: a swap after it is off", sendSwap(last_ids, zero_dst, 1, 1), 0);
    expect("frame info: nothing told once off", report() ? 1 : 0, 0);
    gpu::hosted = false;
    commpage::now = 0;
  }

  // IOPlatformExpertDevice matching & serial number exposure (libMobileGestalt / AboutSettings).
  auto checkStr = [&](const char* what, const std::string& got, const std::string& want) {
    if (got != want) {
      printf("FAIL %s: got '%s', want '%s'\n", what, got.c_str(), want.c_str());
      ++failures;
    } else {
      printf("ok   %s\n", what);
    }
  };
  auto propBytes = [&](uint32_t node, const char* key) {
    std::string req, pl;
    putCStr(req, key);
    put32(req, 128);
    if (ask(2812, node, req, &pl) != 0) return std::string();
    return inbandFrom(pl);
  };
  auto propXml = [&](uint32_t node, const char* key) {
    std::string req, ool;
    putCStr(req, key);
    if (ask(2805, node, req, nullptr, mig::Kobj::kIoObject, nullptr, &ool) != 0) return std::string();
    while (!ool.empty() && ool.back() == 0) ool.pop_back();
    return ool;
  };

  std::vector<uint32_t> ports;
  std::string matchPed;
  putCStr(matchPed, "<dict><key>IOProviderClass</key><string>IOPlatformExpertDevice</string></dict>");
  expect("match IOPlatformExpertDevice", ask(2873, 0, matchPed, nullptr, mig::Kobj::kIoMain, &ports), 0);
  uint32_t pedNode = (!ports.empty() && ports[0] >= 0x4000) ? (ports[0] - 0x4000) : 0;
  expect("IOPlatformExpertDevice found", pedNode != 0 ? 1 : 0, 1);

  // Out-of-line replies from several threads: each thread's reply bytes must stay its own from
  // the time serve() returns until the caller has copied them (as the mach message send does).
  {
    std::vector<std::pair<uint32_t, std::string>> distinct;
    for (uint32_t n = 1; n < 64 && distinct.size() < 4; ++n) {
      std::string ool;
      if (ask(2811, n, "", nullptr, mig::Kobj::kIoObject, nullptr, &ool) != 0 || ool.empty()) continue;
      bool seen = false;
      for (const auto& d : distinct) seen = seen || d.second == ool;
      if (!seen) distinct.push_back({n, ool});
    }
    expect("ool threads: found nodes with different property bytes", distinct.size() >= 2 ? 1 : 0, 1);
    const char* env = getenv("IOKITTEST_OOL_ITERS");
    const int iters = env ? atoi(env) : 20000;
    std::atomic<int> bad{0};
    std::atomic<bool> go{false};
    std::vector<std::thread> threads;
    for (const auto& d : distinct) {
      threads.emplace_back([&, node = d.first, want = d.second] {
        while (!go.load()) std::this_thread::yield();
        for (int i = 0; i < iters && bad.load() == 0; ++i) {
          std::string ool;
          if (ask(2811, node, "", nullptr, mig::Kobj::kIoObject, nullptr, &ool) != 0 || ool != want) ++bad;
        }
      });
    }
    go = true;
    for (auto& t : threads) t.join();
    expect("ool threads: every reply keeps its own bytes", bad.load(), 0);
  }

  expect("IOPlatformExpertDevice class", ask(2800, pedNode, "", &payload), 0);
  checkStr("IOPlatformExpertDevice class name", cstrFrom(payload), "IOPlatformExpertDevice");
  std::string supReq;
  putCStr(supReq, "IOPlatformExpertDevice");
  expect("IOPlatformExpertDevice superclass", ask(2860, 0, supReq, &payload, mig::Kobj::kIoMain), 0);
  checkStr("IOPlatformExpertDevice superclass name", cstrFrom(payload), "IOService");

  // IODeviceTree:/ and IOService:/IOPlatformExpertDevice both resolve to IOPlatformExpertDevice.
  std::string dtPathReq, svcPedPathReq, svcArmPathReq;
  putCStr(dtPathReq, "IODeviceTree:/");
  expect("from_path IODeviceTree:/", ask(2809, 0, dtPathReq, nullptr, mig::Kobj::kIoMain, &ports), 0);
  expect("IODeviceTree:/ == IOPlatformExpertDevice", (!ports.empty() && ports[0] == 0x4000 + pedNode) ? 1 : 0, 1);

  putCStr(svcPedPathReq, "IOService:/IOPlatformExpertDevice");
  expect("from_path IOService:/IOPlatformExpertDevice",
         ask(2809, 0, svcPedPathReq, nullptr, mig::Kobj::kIoMain, &ports), 0);
  expect("IOService:/IOPlatformExpertDevice == IOPlatformExpertDevice",
         (!ports.empty() && ports[0] == 0x4000 + pedNode) ? 1 : 0, 1);

  putCStr(svcArmPathReq, "IOService:/D27AP");
  expect("from_path IOService:/D27AP", ask(2809, 0, svcArmPathReq, nullptr, mig::Kobj::kIoMain, &ports), 0);
  uint32_t armNode = (!ports.empty() && ports[0] >= 0x4000) ? (ports[0] - 0x4000) : 0;
  expect("IOService:/D27AP found", armNode != 0 ? 1 : 0, 1);

  checkStr("default IOPlatformSerialNumber XML", propXml(pedNode, "IOPlatformSerialNumber"),
           "<string>F2LXJ0NN0D27</string>");
  checkStr("default serial-number bytes", propBytes(pedNode, "serial-number"),
           std::string("F2LXJ0NN0D27\0", 13));
  checkStr("IOPlatformUUID copied to IOPlatformExpertDevice", propXml(pedNode, "IOPlatformUUID"),
           "<string>6B0E3C9A-1D27-4F2A-9C11-D27A00000001</string>");

  // Recursive downward property search from Root (kIORegistryIterateRecursively = 1).
  auto askRec = [&](uint32_t node, const char* plane, const char* key, std::string* ool) {
    std::string req;
    putCStr(req, plane);
    putCStr(req, key);
    put32(req, 1);
    int32_t ret = ask(2855, node, req, nullptr, mig::Kobj::kIoObject, nullptr, ool);
    if (ool)
      while (!ool->empty() && ool->back() == 0) ool->pop_back();
    return ret;
  };
  std::string recOol;
  // A recursive lookup must still honor the starting service's attachment generation.
  expect("recursive boot mouse identity", askRec(bootMouse, "IOService", "PhysicalDeviceUniqueID", &recOol), 0);
  const hostlink::DeviceInfo replacement{123, 457, 1, "a291b422-6688-4b50-8ee1-86d1c05f498e", "New mouse"};
  hostlink::deliver_input({.kind = hostlink::Input::kMouseDevice, .slot = 1, .device = &replacement, .source = 3});
  expect("old mouse cannot read replacement identity",
         askRec(bootMouse, "IOService", "PhysicalDeviceUniqueID", &recOol), kIOReturnNotFound);
  {
    // The host's pointer names the slot's current attachment, not the one it replaced.
    std::string product;
    putCStr(product, "<dict><key>Product</key><string>New mouse</string></dict>");
    const bool found = ask_port(2873, mig::Kobj::kIoMain, 0, product) != ~0ull;
    const uint64_t node = ipc::g_last_io_object;  // with its attachment's generation
    const uint32_t generation = static_cast<uint32_t>(node >> 32);
    uint64_t conn = 0;
    const uint32_t* q = found ? open_hid_queue(node, conn) : nullptr;
    expect("open the replacement mouse's queue", q && !hid_request(2818, mig::Kobj::kIoConnect, conn).ret, 1);
    if (q) {
      const uint32_t at = q[2];
      hostlink::deliver_input({.kind = hostlink::Input::kPointer, .source = 3, .a = 0, .b = 1, .x = .5f, .y = .5f});
      const uint32_t* entry = q + 3 + at / 4;
      expect("the pointer names the replacement attachment", q[2] != at && generation != 0 && entry[4] == generation, 1);
    }
  }
  test_match_during_replacement();
  expect("recursive downward IOPlatformSerialNumber",
         askRec(0, "IOService", "IOPlatformSerialNumber", &recOol), 0);
  checkStr("recursive IOPlatformSerialNumber value", recOol, "<string>F2LXJ0NN0D27</string>");
  expect("recursive downward IODeviceTree serial-number",
         askRec(0, "IODeviceTree", "serial-number", &recOol), 0);
  expect("recursive downward IODeviceTree skips IOService-only child",
         askRec(0, "IODeviceTree", "Text", &recOol), kIOReturnNotFound);
  // Empty or unknown planes must not descend into children, while still checking the start entry.
  expect("recursive empty plane does not descend",
         askRec(0, "", "IOPlatformSerialNumber", &recOol), kIOReturnNotFound);
  expect("recursive unknown plane does not descend",
         askRec(0, "UnknownPlane", "IOPlatformSerialNumber", &recOol), kIOReturnNotFound);
  expect("recursive empty plane still checks start entry",
         askRec(pedNode, "", "IOPlatformSerialNumber", &recOol), 0);
  checkStr("recursive empty plane start entry value", recOol, "<string>F2LXJ0NN0D27</string>");
  expect("recursive unknown plane still checks start entry",
         askRec(pedNode, "UnknownPlane", "IOPlatformSerialNumber", &recOol), 0);
  checkStr("recursive unknown plane start entry value", recOol, "<string>F2LXJ0NN0D27</string>");

  // Custom serial override (--serial) updates both IOPlatformExpertDevice and AppleARMPE.
  iokit::set_serial("C02CUSTOM987");
  checkStr("override IOPlatformSerialNumber on IOPlatformExpertDevice",
           propXml(pedNode, "IOPlatformSerialNumber"), "<string>C02CUSTOM987</string>");
  checkStr("override serial-number on IOPlatformExpertDevice",
           propBytes(pedNode, "serial-number"), std::string("C02CUSTOM987\0", 13));
  checkStr("override IOPlatformSerialNumber on AppleARMPE",
           propXml(armNode, "IOPlatformSerialNumber"), "<string>C02CUSTOM987</string>");

  // Clearing the override restores the registry's default serial number.
  iokit::set_serial("");
  checkStr("restored default IOPlatformSerialNumber",
           propXml(pedNode, "IOPlatformSerialNumber"), "<string>F2LXJ0NN0D27</string>");

  // With a persisted per-installation device-identity under /private/var, IOKit exposes
  // its serial, MLB, and UUID, while --serial still takes precedence and clearing restores
  // the installation's persisted serial (not the legacy fallback).
  {
    mkdir((std::string(root) + "/private").c_str(), 0755);
    mkdir((std::string(root) + "/private/var").c_str(), 0755);
    bool created = false;
    device_id::init(&created);
    expect("device_id active after init with /private/var", device_id::active() && created ? 1 : 0, 1);
    iokit::set_serial("");
    const std::string wantSerialXml = std::string("<string>") + device_id::serial() + "</string>";
    const std::string wantUuidXml = std::string("<string>") + device_id::uuid_str() + "</string>";
    const std::string wantMlbBytes = std::string(device_id::mlb()) + std::string("\0", 1);
    checkStr("persisted IOPlatformSerialNumber on IOPlatformExpertDevice",
             propXml(pedNode, "IOPlatformSerialNumber"), wantSerialXml);
    checkStr("persisted IOPlatformUUID on IOPlatformExpertDevice",
             propXml(pedNode, "IOPlatformUUID"), wantUuidXml);
    checkStr("persisted IOPlatformUUID on AppleARMPE",
             propXml(armNode, "IOPlatformUUID"), wantUuidXml);
    checkStr("persisted mlb-serial-number on IOPlatformExpertDevice",
             propBytes(pedNode, "mlb-serial-number"), wantMlbBytes);

    iokit::set_serial("C02OVERRIDE797");
    checkStr("override still wins over device-identity",
             propXml(pedNode, "IOPlatformSerialNumber"), "<string>C02OVERRIDE797</string>");
    checkStr("override preserves persisted IOPlatformUUID",
             propXml(pedNode, "IOPlatformUUID"), wantUuidXml);
    iokit::set_serial("");
    checkStr("clearing override restores persisted serial",
             propXml(pedNode, "IOPlatformSerialNumber"), wantSerialXml);

    // If an existing device-identity becomes unreadable after the registry was populated with
    // the generated identity, preserve the file AND apply the same model-specific fallback
    // across IOKit and BSD (gethostuuid) so IOPlatformUUID and serial still agree on both
    // iPhone and macOS roots.
    if (geteuid() != 0) {
      auto fmtUuid = [](const uint8_t b[16]) {
        char buf[37];
        snprintf(buf, sizeof buf,
                 "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                 b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
                 b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
        return std::string("<string>") + buf + "</string>";
      };
      const std::string idPath = std::string(root) + "/private/var/db/idroid/device-identity";
      expect("chmod 0000 device-identity", chmod(idPath.c_str(), 0000), 0);
      device_id::init();
      expect("unreadable device-identity sets read_failed and inactive",
             !device_id::active() && device_id::read_failed() ? 1 : 0, 1);

      // iPhone root fallback: IOKit matches literal iPhone UUID/serial and BSD gethostuuid bytes.
      g_test_mac = false;
      iokit::set_serial("");
      const std::string iphoneUuidXml = "<string>6B0E3C9A-1D27-4F2A-9C11-D27A00000001</string>";
      checkStr("unreadable iPhone IOPlatformExpertDevice UUID matches iPhone fallback",
               propXml(pedNode, "IOPlatformUUID"), iphoneUuidXml);
      checkStr("unreadable iPhone AppleARMPE UUID matches iPhone fallback",
               propXml(armNode, "IOPlatformUUID"), iphoneUuidXml);
      checkStr("unreadable iPhone BSD gethostuuid bytes match IOKit UUID",
               fmtUuid(device_id::uuid_bytes(false)), iphoneUuidXml);
      checkStr("unreadable iPhone serial matches iPhone fallback",
               propXml(pedNode, "IOPlatformSerialNumber"), "<string>F2LXJ0NN0D27</string>");

      // Mac root fallback: IOKit matches literal Mac UUID/serial and BSD gethostuuid bytes.
      g_test_mac = true;
      iokit::set_serial("");
      const std::string macUuidXml = "<string>6B0E3C9A-DAC0-4F2A-9C11-DAC000000001</string>";
      checkStr("unreadable Mac IOPlatformExpertDevice UUID matches Mac fallback",
               propXml(pedNode, "IOPlatformUUID"), macUuidXml);
      checkStr("unreadable Mac AppleARMPE UUID matches Mac fallback",
               propXml(armNode, "IOPlatformUUID"), macUuidXml);
      checkStr("unreadable Mac BSD gethostuuid bytes match IOKit UUID",
               fmtUuid(device_id::uuid_bytes(true)), macUuidXml);
      checkStr("unreadable Mac serial matches Mac fallback",
               propXml(pedNode, "IOPlatformSerialNumber"), "<string>C02MAC00IDRD</string>");
      g_test_mac = false;

      expect("restore 0644 device-identity", chmod(idPath.c_str(), 0644), 0);
      device_id::init();
      expect("readable device-identity restored active",
             device_id::active() && !device_id::read_failed() ? 1 : 0, 1);
      iokit::set_serial("");
      checkStr("restored identity matches original IOPlatformUUID",
               propXml(pedNode, "IOPlatformUUID"), wantUuidXml);
      checkStr("restored identity matches original serial",
               propXml(pedNode, "IOPlatformSerialNumber"), wantSerialXml);
    }
    device_id::reset_for_test();
  }

  // --device-model override updates platform, device-tree root, and product model identifier properties.
  {
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) {
      int cfails = 0;
      g_test_mac = false;
      g_test_model_overridden = true;
      snprintf(g_test_identity.machine, sizeof g_test_identity.machine, "iPhone16,2");
      iokit::set_serial("");

      std::string match;
      putCStr(match, "<dict><key>IONameMatch</key><string>product</string></dict>");
      const uint64_t prodNode = ask_port(2873, mig::Kobj::kIoMain, 0, match);
      const std::string wantModel("iPhone16,2\0", 11);
      const std::string wantCompat("D27AP\0iPhone16,2\0AppleARM\0", 26);
      auto check_b = [&](const char* label, uint32_t node, const char* key, const std::string& want) {
        if (propBytes(node, key) != want) {
          printf("FAIL device-model %s (%s)\n", label, key);
          ++cfails;
        }
      };
      if (prodNode == ~0ull) {
        printf("FAIL device-model find product\n");
        ++cfails;
      } else {
        check_b("product", static_cast<uint32_t>(prodNode), "sub-product-type", wantModel);
        check_b("product", static_cast<uint32_t>(prodNode), "fdr-product-type", wantModel);
      }
      for (auto [label, node] : {std::pair<const char*, uint32_t>{"ped", pedNode}, {"arm", armNode}}) {
        check_b(label, node, "model", wantModel);
        check_b(label, node, "compatible", wantCompat);
      }
      fflush(stdout);
      _exit(cfails ? 1 : 0);
    }
    int status = 0;
    expect("device-model override updates registry",
           child > 0 && waitpid(child, &status, 0) == child && status == 0, 1);
  }

  // IOSurfaceRoot selector 0 surface_props() parsing of IOSurfacePlaneExtendedPixelsOn*.
  {
    std::string matchSurf;
    putCStr(matchSurf, "<dict><key>IOProviderClass</key><string>IOSurfaceRoot</string></dict>");
    const uint64_t siter = ask_port(2804, mig::Kobj::kIoObject, 0, matchSurf);
    const uint64_t snode = ask_port(2802, mig::Kobj::kIoIterator, siter);
    expect("IOSurfaceRoot node found", snode != ~0ull, 1);
    auto surf_opened = hid_request(2862, mig::Kobj::kIoObject, snode, 0);
    uint64_t surf_conn = 0;
    expect("open IOSurfaceRoot",
           (!surf_opened.ret && surf_opened.ports.size() == 1 &&
            ipc::kobject_of(surf_opened.ports[0], &surf_conn) != mig::Kobj::kNone) ? 0 : 1,
           0);

    auto sendSerialized = [&](const std::string& inband) {
      std::string req;
      put32(req, 0);  // selector 0: create
      put32(req, 0);  // 0 input scalars
      put32(req, static_cast<uint32_t>(inband.size()));
      req.append(inband);
      while (req.size() & 3) req.push_back(0);
      put64(req, 0);  // ool_in
      put64(req, 0);  // ool_in_size
      put32(req, 0);  // inband_out
      put32(req, 0);  // scalar_out
      put64(req, 0);  // ool_addr
      put64(req, 0);  // ool_out
      return ask(2865, static_cast<uint32_t>(surf_conn), req, nullptr, mig::Kobj::kIoConnect);
    };
    auto sendCreate = [&](const Val& dict) {
      std::string inband("\xd3\x00\x00\x00", 4);
      encode(dict, true, inband);
      return sendSerialized(inband);
    };

    iosurface::g_surface_create_calls = 0;
    Val valid = Val::dictOf({
        {"IOSurfaceWidth", Val(1216)},
        {"IOSurfaceHeight", Val(2633)},
        {"IOSurfacePixelFormat", Val(0x34323066)},
        {"IOSurfacePlaneInfo", Val::arrOf({
            Val::dictOf({
                {"IOSurfacePlaneWidth", Val(1216)},
                {"IOSurfacePlaneHeight", Val(2633)},
                {"IOSurfacePlaneBytesPerRow", Val(1216)},
                {"IOSurfacePlaneSize", Val(uint64_t{2634} * 1216)},
                {"IOSurfacePlaneBytesPerElement", Val(1)},
                {"IOSurfacePlaneExtendedPixelsOnLeft", Val(2)},
                {"IOSurfacePlaneExtendedPixelsOnRight", Val(3)},
                {"IOSurfacePlaneExtendedPixelsOnTop", Val(4)},
                {"IOSurfacePlaneExtendedPixelsOnBottom", Val(5)},
            }),
            Val::dictOf({
                {"IOSurfacePlaneWidth", Val(608)},
                {"IOSurfacePlaneHeight", Val(1317)},
                {"IOSurfacePlaneBytesPerRow", Val(1216)},
                {"IOSurfacePlaneSize", Val(uint64_t{1317} * 1216)},
                {"IOSurfacePlaneBytesPerElement", Val(2)},
                {"IOSurfacePlaneExtendedPixelsOnBottom", Val(1)},
            }),
        })},
    });
    expect("IOSurface create parses IOSurfacePlaneExtendedPixelsOn*", sendCreate(valid), 0);
    expect("IOSurface create reached iosurface::method", iosurface::g_surface_create_calls, 1);
    const auto& p0 = iosurface::g_last_surface_props.planes[0];
    const auto& p1 = iosurface::g_last_surface_props.planes[1];
    expect("surface_props plane 0 ext left/right/top/bottom",
           (iosurface::g_last_surface_props.plane_count == 2 && p0.ext_left == 2 && p0.ext_right == 3 &&
            p0.ext_top == 4 && p0.ext_bottom == 5 && !p0.has_offset) ? 1 : 0,
           1);
    expect("surface_props plane 1 ext defaults and bottom=1",
           (p1.ext_left == 0 && p1.ext_right == 0 && p1.ext_top == 0 && p1.ext_bottom == 1 && !p1.has_offset) ? 1 : 0,
           1);

    Val flat = Val::dictOf({
        {"IOSurfaceWidth", Val(124)}, {"IOSurfaceHeight", Val(156)},
        {"IOSurfaceBytesPerElement", Val(1)}, {"IOSurfaceBytesPerRow", Val(160)},
        {"IOSurfaceOffset", Val(162)}, {"IOSurfaceAllocSize", Val(25600)},
        {"IOSurfacePlaneExtendedPixelsOnLeft", Val(2)},
        {"IOSurfacePlaneExtendedPixelsOnRight", Val(34)},
        {"IOSurfacePlaneExtendedPixelsOnTop", Val(1)},
        {"IOSurfacePlaneExtendedPixelsOnBottom", Val(3)},
    });
    expect("IOSurface create accepts non-planar extended pixels", sendCreate(flat), 0);
    expect("surface_props keeps top-level edges without adding a plane",
           iosurface::g_last_surface_props.plane_count == 0 && p0.ext_left == 2 && p0.ext_right == 34 &&
               p0.ext_top == 1 && p0.ext_bottom == 3, 1);

    // Explicit IOSurfacePlaneOffset = 0 must set has_offset = true so layout() can distinguish it
    // from an omitted offset (and reject offset = 0 when ext_top > 0).
    Val zero_off = Val::dictOf({
        {"IOSurfaceWidth", Val(64)},
        {"IOSurfaceHeight", Val(32)},
        {"IOSurfacePlaneInfo", Val::arrOf({
            Val::dictOf({
                {"IOSurfacePlaneWidth", Val(64)},
                {"IOSurfacePlaneHeight", Val(32)},
                {"IOSurfacePlaneOffset", Val(0)},
                {"IOSurfacePlaneExtendedPixelsOnTop", Val(4)},
            }),
        })},
    });
    expect("IOSurface create parses explicit IOSurfacePlaneOffset = 0", sendCreate(zero_off), 0);
    const auto& zp = iosurface::g_last_surface_props.planes[0];
    expect("surface_props IOSurfacePlaneOffset = 0 sets has_offset = true",
           (zp.offset == 0 && zp.has_offset && zp.ext_top == 4) ? 1 : 0, 1);

    // Floating-point numbers (f64 and f32, as CoreFoundation/Flutter may serialize) parse cleanly.
    Val flt = Val::dictOf({
        {"IOSurfaceWidth", Val(64)},
        {"IOSurfaceHeight", Val(32)},
        {"IOSurfacePlaneInfo", Val::arrOf({
            Val::dictOf({
                {"IOSurfacePlaneWidth", Val(64)},
                {"IOSurfacePlaneHeight", Val(32)},
                {"IOSurfacePlaneExtendedPixelsOnLeft", Val::f64(6.0)},
                {"IOSurfacePlaneExtendedPixelsOnRight", Val::f64(7.0)},
                {"IOSurfacePlaneExtendedPixelsOnTop", Val::f64(8.0)},
                {"IOSurfacePlaneExtendedPixelsOnBottom", Val::f64(9.0)},
            }),
            Val::dictOf({
                {"IOSurfacePlaneWidth", Val(32)},
                {"IOSurfacePlaneHeight", Val(16)},
                {"IOSurfacePlaneExtendedPixelsOnLeft", Val::f32(10.0f)},
                {"IOSurfacePlaneExtendedPixelsOnRight", Val::f32(11.0f)},
                {"IOSurfacePlaneExtendedPixelsOnTop", Val::f32(12.0f)},
                {"IOSurfacePlaneExtendedPixelsOnBottom", Val::f32(13.0f)},
            }),
        })},
    });
    expect("IOSurface create accepts f64 and f32 extended pixel counts", sendCreate(flt), 0);
    const auto& fp0 = iosurface::g_last_surface_props.planes[0];
    const auto& fp1 = iosurface::g_last_surface_props.planes[1];
    expect("surface_props f64 ext left/right/top/bottom",
           (fp0.ext_left == 6 && fp0.ext_right == 7 && fp0.ext_top == 8 && fp0.ext_bottom == 9) ? 1 : 0, 1);
    expect("surface_props f32 ext left/right/top/bottom",
           (fp1.ext_left == 10 && fp1.ext_right == 11 && fp1.ext_top == 12 && fp1.ext_bottom == 13) ? 1 : 0, 1);

    // Upper-bound INT32_MAX is accepted for both integer and f64 representations.
    Val max_ext = Val::dictOf({
        {"IOSurfaceWidth", Val(64)},
        {"IOSurfaceHeight", Val(32)},
        {"IOSurfacePlaneInfo", Val::arrOf({
            Val::dictOf({
                {"IOSurfacePlaneWidth", Val(64)},
                {"IOSurfacePlaneHeight", Val(32)},
                {"IOSurfacePlaneExtendedPixelsOnLeft", Val(static_cast<uint64_t>(INT32_MAX))},
                {"IOSurfacePlaneExtendedPixelsOnRight", Val::f64(static_cast<double>(INT32_MAX))},
                {"IOSurfacePlaneExtendedPixelsOnTop", Val(static_cast<uint64_t>(INT32_MAX))},
                {"IOSurfacePlaneExtendedPixelsOnBottom", Val::f64(static_cast<double>(INT32_MAX))},
            }),
        })},
    });
    expect("IOSurface create accepts upper-bound INT32_MAX extended pixel counts", sendCreate(max_ext), 0);
    const auto& mp = iosurface::g_last_surface_props.planes[0];
    expect("surface_props INT32_MAX ext left/right/top/bottom",
           (mp.ext_left == static_cast<uint32_t>(INT32_MAX) &&
            mp.ext_right == static_cast<uint32_t>(INT32_MAX) &&
            mp.ext_top == static_cast<uint32_t>(INT32_MAX) &&
            mp.ext_bottom == static_cast<uint32_t>(INT32_MAX)) ? 1 : 0,
           1);

    // Non-number types (kBool, kString) on extended pixel keys and offset default cleanly to 0.
    Val non_num = Val::dictOf({
        {"IOSurfaceWidth", Val(64)},
        {"IOSurfaceHeight", Val(32)},
        {"IOSurfacePlaneInfo", Val::arrOf({
            Val::dictOf({
                {"IOSurfacePlaneWidth", Val(64)},
                {"IOSurfacePlaneHeight", Val(32)},
                {"IOSurfacePlaneOffset", Val("0")},
                {"IOSurfacePlaneExtendedPixelsOnLeft", Val(true)},
                {"IOSurfacePlaneExtendedPixelsOnRight", Val(false)},
                {"IOSurfacePlaneExtendedPixelsOnTop", Val("4")},
                {"IOSurfacePlaneExtendedPixelsOnBottom", Val("bad")},
            }),
        })},
    });
    expect("IOSurface create ignores non-number extended pixel types", sendCreate(non_num), 0);
    const auto& np = iosurface::g_last_surface_props.planes[0];
    expect("surface_props non-number ext and offset default to 0 / has_offset=false",
           (!np.has_offset && np.offset == 0 && np.ext_left == 0 && np.ext_right == 0 &&
            np.ext_top == 0 && np.ext_bottom == 0) ? 1 : 0,
           1);

    // Negative and out-of-range values must be rejected with kIOReturnBadArgument.
    constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xe00002c2);
    const int calls_before = iosurface::g_surface_create_calls;
    const char* ext_keys[4] = {
        "IOSurfacePlaneExtendedPixelsOnLeft",
        "IOSurfacePlaneExtendedPixelsOnRight",
        "IOSurfacePlaneExtendedPixelsOnTop",
        "IOSurfacePlaneExtendedPixelsOnBottom",
    };
    const Val bad_vals[] = {
        Val(static_cast<uint64_t>(-1)),
        Val(uint64_t{0x80000000ull}),
        Val(uint64_t{0x100000000ull}),
        Val(uint64_t{0x100000001ull}),
        Val::f64(-1.0),
        Val::f64(-0.5),
        Val::f64(static_cast<double>(INT32_MAX) + 1.0),
        Val::f64(std::numeric_limits<double>::quiet_NaN()),
        Val::f64(std::numeric_limits<double>::infinity()),
        Val::f64(-std::numeric_limits<double>::infinity()),
        Val::f32(-1.0f),
        Val::f32(-0.5f),
        Val::f32(static_cast<float>(INT32_MAX)),  // rounds up to 2^31 > INT32_MAX
        Val::f32(std::numeric_limits<float>::quiet_NaN()),
        Val::f32(std::numeric_limits<float>::infinity()),
        Val::f32(-std::numeric_limits<float>::infinity()),
    };
    bool all_bad_rejected = true;
    for (const char* k : ext_keys) {
      for (const Val& bv : bad_vals) {
        Val bad = Val::dictOf({
            {"IOSurfaceWidth", Val(64)},
            {"IOSurfaceHeight", Val(32)},
            {"IOSurfacePlaneInfo", Val::arrOf({
                Val::dictOf({
                    {"IOSurfacePlaneWidth", Val(64)},
                    {"IOSurfacePlaneHeight", Val(32)},
                    {k, bv},
                }),
            })},
        });
        if (sendCreate(bad) != kIOReturnBadArgument) all_bad_rejected = false;
        if (sendCreate(Val::dictOf({{k, bv}})) != kIOReturnBadArgument) all_bad_rejected = false;
      }
    }
    expect("surface_props rejects negative/out-of-range extended pixel counts",
           all_bad_rejected && iosurface::g_surface_create_calls == calls_before ? 1 : 0, 1);

    auto xml = [](const char* margin) {
      return std::string("<dict><key>IOSurfaceWidth</key><real>64.0</real>"
                         "<key>IOSurfacePlaneInfo</key><array><dict>"
                         "<key>IOSurfacePlaneExtendedPixelsOnLeft</key>") + margin +
             "</dict></array></dict>";
    };
    expect("XML real dimensions and margins parse like binary doubles",
           !sendSerialized(xml("<real> 4.0 </real>")) && iosurface::g_last_surface_props.width == 64 &&
               iosurface::g_last_surface_props.planes[0].ext_left == 4, 1);
    expect("XML negative margin rejected", sendSerialized(xml("<real>-0.5</real>")), kIOReturnBadArgument);
    expect("XML malformed real rejected", sendSerialized(xml("<real>4px</real>")), kIOReturnBadArgument);
    expect("XML numeric string stays a string",
           !sendSerialized(xml("<string>4.0</string>")) && !iosurface::g_last_surface_props.planes[0].ext_left, 1);
  }

auto test_compass_motion = []() {
  auto find_hid = [](const char* name) -> uint64_t {
    std::string match;
    std::string xml = std::string("<dict><key>IONameMatch</key><string>") + name + "</string></dict>";
    putCStr(match, xml.c_str());
    return ask_port(2873, mig::Kobj::kIoMain, 0, match);
  };
  const uint64_t n04 = find_hid("compassmotion");
  const uint64_t n08 = find_hid("compassmotionaccessory");
  expect("compassmotion 0x04 found", n04 != ~0ull, 1);
  expect("compassmotionaccessory 0x08 found", n08 != ~0ull, 1);
  if (n04 == ~0ull || n08 == ~0ull) return;

  // QueueSize must be exposed on both fast-path compass services (65496).
  for (auto [label, node] : {std::pair<const char*, uint64_t>{"0x04", n04}, {"0x08", n08}}) {
    std::string req, reply;
    putCStr(req, "QueueSize");
    put32(req, 16);
    expect(label, ask(2812, static_cast<uint32_t>(node), req, &reply), 0);
    const uint32_t qsz = (reply.size() >= 8 && u32At(reply, 0) >= 4) ? u32At(reply, 4) : 0;
    expect((std::string("compass QueueSize ") + label).c_str(), qsz, 65496);
    // Nobody asked for a rate yet: off, whatever the registry says.
    std::string rate_req, rate_reply;
    putCStr(rate_req, "ReportInterval");
    put32(rate_req, 16);
    expect(label, ask(2812, static_cast<uint32_t>(node), rate_req, &rate_reply), 0);
    const uint32_t us = (rate_reply.size() >= 8 && u32At(rate_reply, 0) >= 4) ? u32At(rate_reply, 4) : 1;
    expect((std::string("compass ReportInterval before a client's ") + label).c_str(), us, 0);
  }

  // Independent ReportInterval slots with 0-stop and min_nonzero aggregation.
  void* rate_buf = mmap(reinterpret_cast<void*>(0x310000000ull), 4096,
                        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  expect("compass map rate page", rate_buf != MAP_FAILED, 1);
  if (rate_buf == MAP_FAILED) return;
  uint64_t rate_page = reinterpret_cast<uint64_t>(rate_buf);
  auto set_rate = [&](uint64_t node, uint32_t us) {
    std::string xml = std::string("<dict><key>ReportInterval</key><integer>") +
                      std::to_string(us) + "</integer></dict>";
    memcpy(rate_buf, xml.c_str(), xml.size() + 1);
    uint8_t body[20] = {};
    const uint32_t count = 1;
    const uint32_t sz = static_cast<uint32_t>(xml.size() + 1);
    memcpy(body, &count, 4);
    memcpy(body + 4, &rate_page, 8);
    body[4 + 11] = 1;  // MACH_MSG_OOL_DESCRIPTOR
    memcpy(body + 4 + 12, &sz, 4);
    mig::Request rq{};
    rq.id = 2828;
    rq.kobj_data = node;
    rq.bits = 0x80000000u;
    rq.size = 24 + 4 + 16;
    rq.body = body;
    mig::ReplySpec out;
    const bool ok = iokit::serve(mig::Kobj::kIoObject, rq, out);
    return ok ? out.ret : 0x7fffffff;
  };
  uint32_t eff = 99999;
  expect("compass set_rate 0x04=20000", set_rate(n04, 20000), 0);
  expect("compass eff after 0x04=20000", hostlink::sensor_interval_of(hostlink::kCompassMotion, &eff) && eff == 20000, 1);
  expect("compass set_rate 0x08=10000", set_rate(n08, 10000), 0);
  expect("compass eff min_nonzero(20000,10000)", hostlink::sensor_interval_of(hostlink::kCompassMotion, &eff) && eff == 10000, 1);
  expect("compass set_rate 0x08=0 (stop)", set_rate(n08, 0), 0);
  expect("compass eff after 0x08=0 stays 20000", hostlink::sensor_interval_of(hostlink::kCompassMotion, &eff) && eff == 20000, 1);
  expect("compass set_rate 0x04=0 (stop)", set_rate(n04, 0), 0);
  expect("compass eff after both stopped is 0", hostlink::sensor_interval_of(hostlink::kCompassMotion, &eff) && eff == 0, 1);

  // Dual fan-out delivery and gyro validity flag (0x100 -> status bit 0x0200).
  uint64_t c04 = 0, c08 = 0;
  uint32_t* q04 = open_hid_queue(n04, c04);
  uint32_t* q08 = open_hid_queue(n08, c08);
  expect("compass open_hid_queue 0x04", q04 != nullptr, 1);
  expect("compass open_hid_queue 0x08", q08 != nullptr, 1);
  if (!q04 || !q08) return;
  expect("compass notify_port 0x04", hid_request(2818, mig::Kobj::kIoConnect, c04).ret, 0);
  expect("compass notify_port 0x08", hid_request(2818, mig::Kobj::kIoConnect, c08).ret, 0);

  uint32_t off04 = q04[2], off08 = q08[2];
  auto send_sample = [&](uint32_t cal_flags, uint64_t ns) {
    hostlink::Input in{};
    in.kind = hostlink::Input::kCompassMotion;
    in.b = cal_flags;
    in.time_ns = ns;
    in.motion[0] = 1.0f;   // quat w
    in.motion[16] = 42.5f; // heading_deg
    in.motion[17] = 12.0f; // heading_accuracy_deg
    hostlink::deliver_input(in);
  };
  auto check_event = [](uint32_t* q, uint32_t& off, uint64_t want_sender, uint16_t want_usage,
                        int8_t want_level, uint16_t want_status, float want_score) {
    if (q[2] <= off) {
      printf("  compass queue empty: head=%u off=%u\n", q[2], off);
      return false;
    }
    const uint8_t* entry = reinterpret_cast<const uint8_t*>(q + 3) + off;
    uint32_t sz = 0;
    memcpy(&sz, entry, 4);
    off += 4 + sz;
    if (sz != 164) {
      printf("  compass bad sz=%u\n", sz);
      return false;
    }
    const uint8_t* ev = entry + 4;
    uint64_t sender = 0;
    memcpy(&sender, ev + 8, 8);
    uint16_t usage = 0;
    memcpy(&usage, ev + 46, 2);
    const uint8_t version = ev[56];
    const int8_t level = static_cast<int8_t>(ev[57]);
    uint16_t status = 0;
    memcpy(&status, ev + 58, 2);
    float score = 0.0f;
    memcpy(&score, ev + 68, 4);
    const bool ok = sender == want_sender && usage == want_usage && version == 2 &&
                    level == want_level && status == want_status && std::abs(score - want_score) < 1e-4f;
    if (!ok)
      printf("  compass mismatch: sender=%llu usage=%#x ver=%u lvl=%d status=%#x score=%.2f\n",
             static_cast<unsigned long long>(sender), usage, version, level, status, score);
    return ok;
  };

  send_sample(3u, 5'000'000'000ULL);
  expect("compass fan-out 0x04 no-gyro", check_event(q04, off04, 20, 0x04, 3, 0x251Cu, 0.6f), 1);
  expect("compass fan-out 0x08 no-gyro", check_event(q08, off08, 21, 0x08, 3, 0x251Cu, 0.6f), 1);

  send_sample(0x103u, 5'010'000'000ULL);
  expect("compass fan-out 0x04 gyro-valid", check_event(q04, off04, 20, 0x04, 3, 0x271Cu, 0.6f), 1);
  expect("compass fan-out 0x08 gyro-valid", check_event(q08, off08, 21, 0x08, 3, 0x271Cu, 0.6f), 1);

  send_sample(0u, 5'020'000'000ULL);
  expect("compass fan-out 0x04 uncalibrated", check_event(q04, off04, 20, 0x04, 0, 0x011Cu, -1.0f), 1);
  expect("compass fan-out 0x08 uncalibrated", check_event(q08, off08, 21, 0x08, 0, 0x011Cu, -1.0f), 1);

  // Concurrent stop/start regression test (Fix 1): stopping 0x04 while 0x08 starts must
  // leave effective interval at 0x08's rate (never clobbered to 0 by stale snapshot).
  expect("compass race reset 0x04=20000", set_rate(n04, 20000), 0);
  expect("compass race reset 0x08=0", set_rate(n08, 0), 0);
  for (int iter = 0; iter < 50; ++iter) {
    void* p04 = mmap(reinterpret_cast<void*>(0x311000000ull), 4096,
                     PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    void* p08 = mmap(reinterpret_cast<void*>(0x312000000ull), 4096,
                     PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p04 == MAP_FAILED || p08 == MAP_FAILED) break;
    auto set_rate_on = [](uint64_t node, void* buf, uint32_t us) {
      std::string xml = std::string("<dict><key>ReportInterval</key><integer>") +
                        std::to_string(us) + "</integer></dict>";
      memcpy(buf, xml.c_str(), xml.size() + 1);
      uint64_t addr = reinterpret_cast<uint64_t>(buf);
      uint8_t body[20] = {};
      const uint32_t count = 1;
      const uint32_t sz = static_cast<uint32_t>(xml.size() + 1);
      memcpy(body, &count, 4);
      memcpy(body + 4, &addr, 8);
      body[4 + 11] = 1;
      memcpy(body + 4 + 12, &sz, 4);
      mig::Request rq{};
      rq.id = 2828;
      rq.kobj_data = node;
      rq.bits = 0x80000000u;
      rq.size = 24 + 4 + 16;
      rq.body = body;
      mig::ReplySpec out;
      iokit::serve(mig::Kobj::kIoObject, rq, out);
    };
    set_rate_on(n04, p04, 20000);
    set_rate_on(n08, p08, 0);
    struct RaceArg {
      decltype(set_rate_on) fn;
      uint64_t node;
      void* buf;
      uint32_t us;
    };
    RaceArg a04{set_rate_on, n04, p04, 0};
    RaceArg a08{set_rate_on, n08, p08, 10000};
    auto runner = [](void* raw) -> void* {
      auto* a = static_cast<RaceArg*>(raw);
      a->fn(a->node, a->buf, a->us);
      return nullptr;
    };
    pthread_t t04, t08;
    pthread_create(&t04, nullptr, runner, &a04);
    pthread_create(&t08, nullptr, runner, &a08);
    pthread_join(t04, nullptr);
    pthread_join(t08, nullptr);
    munmap(p04, 4096);
    munmap(p08, 4096);
    uint32_t final_eff = 0;
    if (!hostlink::sensor_interval_of(hostlink::kCompassMotion, &final_eff) || final_eff != 10000) {
      printf("  compass race FAIL iter=%d final_eff=%u\n", iter, final_eff);
      ++failures;
      break;
    }
  }
  expect("compass concurrent stop 0x04 / start 0x08 keeps 10000", 1, 1);

  // Delayed-delivery FastPath selector 2 regression test (Fix 2):
  // A fresh monotonic sample copies 164 bytes; a delayed sample (> max_age_ns old) yields 0.
  auto fp_open = hid_request(2862, mig::Kobj::kIoObject, n04, 2 /* kHidFastPathClientType */);
  expect("compass fastpath open", fp_open.ret == 0 && fp_open.ports.size() == 1, 1);
  if (fp_open.ret == 0 && fp_open.ports.size() == 1) {
    uint64_t fp_conn = 0;
    ipc::kobject_of(fp_open.ports[0], &fp_conn);
    auto fp_map = hid_request(2863, mig::Kobj::kIoConnect, fp_conn);
    expect("compass fastpath map", fp_map.ret == 0 && fp_map.payload.size() >= 16, 1);
    if (fp_map.ret == 0 && fp_map.payload.size() >= 16) {
      uint64_t fp_addr = 0;
      memcpy(&fp_addr, fp_map.payload.data(), 8);
      auto* fp = reinterpret_cast<uint32_t*>(fp_addr);
      auto call_fp2 = [&](const char* label) {
        auto r = call_method(fp_conn, 2, {}, nullptr, 0, 0);
        expect(label, r.ret, 0);
        return __atomic_load_n(fp, __ATOMIC_ACQUIRE);
      };
      struct timespec ts{};
      clock_gettime(CLOCK_MONOTONIC, &ts);
      const uint64_t mono_now = static_cast<uint64_t>(ts.tv_sec) * 1'000'000'000ULL +
                                static_cast<uint64_t>(ts.tv_nsec);
      send_sample(0x103u, mono_now);
      expect("compass fastpath fresh sample copies 164B",
             call_fp2("compass fastpath fresh selector 2 ret"), 164);
      send_sample(0x103u, mono_now - 5'000'000'000ULL);
      expect("compass fastpath delayed sample expires to 0",
             call_fp2("compass fastpath delayed selector 2 ret"), 0);
    }
  }
  munmap(rate_buf, 4096);
};
  test_compass_motion();

  test_scaler_host_fallbacks();
  test_package_exchange_eof();
  test_package_exchange_deadline();
  test_package_service(root);

  {
    // Legacy disk0 without IOBlockStorageDevice gets wrapped by size_disk(), and
    // io_registry_entry_create_iterator with kIORegistryIterateParents (2) walks up.
    std::string match;
    putCStr(match, "<dict><key>BSD Name</key><string>disk0s1</string></dict>");
    const uint64_t disk0s1 = ask_port(2873, mig::Kobj::kIoObject, 0, match);
    expect("match disk0s1 container media", disk0s1 != ~0ull, 1);

    auto conforms_to = [](uint64_t obj, const char* cls) -> bool {
      std::string arg;
      putCStr(arg, cls);
      mig::Request rq{};
      rq.id = 2801;  // io_object_conforms_to
      rq.kobj_data = obj;
      rq.data = reinterpret_cast<const uint8_t*>(arg.data());
      rq.data_size = static_cast<uint32_t>(arg.size());
      mig::ReplySpec out{};
      if (!iokit::serve(mig::Kobj::kIoObject, rq, out) || out.ret || out.payload.size() < 4) return false;
      uint32_t ok = 0;
      memcpy(&ok, out.payload.data(), 4);
      return ok != 0;
    };

    if (disk0s1 != ~0ull) {
      std::string req_rec, req_one;
      putCStr(req_rec, "IOService");
      put32(req_rec, 3);  // kIORegistryIterateRecursively | kIORegistryIterateParents
      const uint64_t it_rec = ask_port(2833, mig::Kobj::kIoObject, disk0s1, req_rec);
      uint64_t blk_dev = ~0ull;
      int steps = 0;
      for (uint64_t cur = ask_port(2802, mig::Kobj::kIoIterator, it_rec); cur != ~0ull && steps < 16;
           cur = ask_port(2802, mig::Kobj::kIoIterator, it_rec), ++steps) {
        if (conforms_to(cur, "IOBlockStorageDevice")) { blk_dev = cur; break; }
      }
      expect("recursive parent iterator from disk0s1 reaches synthesized IOBlockStorageDevice",
             blk_dev != ~0ull, 1);

      putCStr(req_one, "IOService");
      put32(req_one, 2);  // kIORegistryIterateParents (non-recursive)
      const uint64_t it_one = ask_port(2833, mig::Kobj::kIoObject, disk0s1, req_one);
      const uint64_t first_par = ask_port(2802, mig::Kobj::kIoIterator, it_one);
      const uint64_t second_par = ask_port(2802, mig::Kobj::kIoIterator, it_one);
      expect("non-recursive parent iterator yields only immediate IOMedia parent",
             first_par != ~0ull && conforms_to(first_par, "IOMedia") && second_par == ~0ull, 1);

      // The disk ends with its last partition; the iSC one keeps its own size.
      auto disk_number = [&](uint64_t node, const char* key) -> uint64_t {
        std::string req, reply;
        putCStr(req, key);
        put32(req, 16);
        uint64_t v = 0;
        if (node == ~0ull || ask(2812, static_cast<uint32_t>(node), req, &reply) != 0 || reply.size() < 12) return 0;
        memcpy(&v, reply.data() + 4, 8);
        return v;
      };
      std::string isc_match;
      putCStr(isc_match, "<dict><key>BSD Name</key><string>disk0s2</string></dict>");
      const uint64_t isc = ask_port(2873, mig::Kobj::kIoObject, 0, isc_match);
      const uint64_t part_base = disk_number(disk0s1, "Base"), part_size = disk_number(disk0s1, "Size");
      struct statfs storage{};
      char storage_path[path::kMax];
      path::resolve("/private/var", true, storage_path);
      expect("statfs of the storage", statfs(storage_path, &storage), 0);
      // Compared whole: expect() takes 32 bits.
      expect("disk0s1 has the storage's size",
             part_size != 0 && part_size == uint64_t{storage.f_blocks} * storage.f_bsize, 1);
      expect("disk0s2 keeps its size", disk_number(isc, "Size") == uint64_t{512} << 20, 1);
      expect("disk0s1 starts where disk0s2 ends",
             part_base != 0 && part_base == disk_number(isc, "Base") + disk_number(isc, "Size"), 1);
      expect("disk0 ends with disk0s1", disk_number(first_par, "Size") == part_base + part_size, 1);

      if (blk_dev != ~0ull) {
        std::string req_down;
        putCStr(req_down, "IOService");
        put32(req_down, 1);  // kIORegistryIterateRecursively (children)
        const uint64_t it_down = ask_port(2833, mig::Kobj::kIoObject, blk_dev, req_down);
        const uint64_t child_media = ask_port(2802, mig::Kobj::kIoIterator, it_down);
        expect("child iterator from IOBlockStorageDevice reaches APPLE SSD IOMedia",
               child_media != ~0ull && conforms_to(child_media, "IOMedia"), 1);
      }
    }
  }

  // GPU utilization cache expiry & throttling regression tests (follow-up to #4055).
  {
    struct FakeKgsl {
      const char* reply = nullptr;  // nullptr simulates failed open/read
      int reads = 0;
    };
    auto fake_read = [](char* buf, size_t size, void* ctx) -> bool {
      auto* k = static_cast<FakeKgsl*>(ctx);
      ++k->reads;
      if (!k->reply) return false;
      snprintf(buf, size, "%s", k->reply);
      return true;
    };
    constexpr uint64_t kMs = 1'000'000ULL;
    constexpr uint64_t kSec = 1'000'000'000ULL;

    iokit::GpuBusyState st{};
    FakeKgsl kgsl{};

    // Startup: no valid sample yet -> 0, and allow_sample=false never reads KGSL.
    expect("gpu util startup non-sampling returns 0",
           iokit::sample_gpu_utilization(st, 10 * kSec, false, fake_read, &kgsl), 0);
    expect("gpu util non-sampling does not read KGSL", kgsl.reads, 0);

    // Failed read at startup keeps 0.
    expect("gpu util startup failed read returns 0",
           iokit::sample_gpu_utilization(st, 10 * kSec, true, fake_read, &kgsl), 0);
    expect("gpu util startup failed read attempted once", kgsl.reads, 1);

    // 200 ms throttle suppresses second read within window.
    kgsl.reply = "14 100\n";
    expect("gpu util throttled read skips KGSL",
           iokit::sample_gpu_utilization(st, 10 * kSec + 100 * kMs, true, fake_read, &kgsl), 0);
    expect("gpu util throttled read did not increment reads", kgsl.reads, 1);

    // Valid 14% sample after 200 ms.
    const uint64_t t_valid = 10 * kSec + 250 * kMs;
    expect("gpu util valid 14% sample",
           iokit::sample_gpu_utilization(st, t_valid, true, fake_read, &kgsl), 14);
    expect("gpu util valid read count", kgsl.reads, 2);

    // Transient "0 0" within grace period preserves 14% without refreshing valid timestamp.
    kgsl.reply = "0 0\n";
    expect("gpu util transient 0 0 preserves 14% at +300ms",
           iokit::sample_gpu_utilization(st, t_valid + 300 * kMs, true, fake_read, &kgsl), 14);
    expect("gpu util transient 0 0 read count", kgsl.reads, 3);

    // Malformed read at +600ms still preserves 14% within 1s grace period.
    kgsl.reply = "garbage\n";
    expect("gpu util malformed read preserves 14% at +600ms",
           iokit::sample_gpu_utilization(st, t_valid + 600 * kMs, true, fake_read, &kgsl), 14);

    // Failed read at +999ms still preserves 14%.
    kgsl.reply = nullptr;
    expect("gpu util failed read preserves 14% at +999ms",
           iokit::sample_gpu_utilization(st, t_valid + 999 * kMs, true, fake_read, &kgsl), 14);

    // Non-sampling read at +1000ms expires to 0 without opening KGSL.
    const int reads_before_expire = kgsl.reads;
    expect("gpu util non-sampling expires at +1000ms",
           iokit::sample_gpu_utilization(st, t_valid + 1000 * kMs, false, fake_read, &kgsl), 0);
    expect("gpu util non-sampling expiry does not read KGSL", kgsl.reads, reads_before_expire);

    // Throttled sampling read at +1050ms (51ms after +999ms attempt) also expires to 0.
    kgsl.reply = "99 100\n";
    expect("gpu util throttled read also expires at +1050ms",
           iokit::sample_gpu_utilization(st, t_valid + 1050 * kMs, true, fake_read, &kgsl), 0);
    expect("gpu util throttled expiry does not read KGSL", kgsl.reads, reads_before_expire);

    // Repeated "0 0" past expiry keeps reporting 0.
    kgsl.reply = "0 0\n";
    expect("gpu util repeated 0 0 past expiry returns 0",
           iokit::sample_gpu_utilization(st, t_valid + 1300 * kMs, true, fake_read, &kgsl), 0);

    // Fresh nonzero recovery immediately registers.
    kgsl.reply = "37 100\n";
    const uint64_t t_recover = t_valid + 1600 * kMs;
    expect("gpu util fresh nonzero recovery",
           iokit::sample_gpu_utilization(st, t_recover, true, fake_read, &kgsl), 37);

    // Valid zero (busy=0, total>0) immediately drops to 0 without waiting for grace period.
    kgsl.reply = "0 1000\n";
    expect("gpu util valid zero drops immediately after load",
           iokit::sample_gpu_utilization(st, t_recover + 250 * kMs, true, fake_read, &kgsl), 0);

    // Clamping > 100% and rounding check.
    kgsl.reply = "150 100\n";
    expect("gpu util clamps to 100",
           iokit::sample_gpu_utilization(st, t_recover + 500 * kMs, true, fake_read, &kgsl), 100);
  }

  // Fault-safe guest memory checks for registry bin_buf (2888/2889) and service_properties (2828).
  {
    const size_t pg = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    uint8_t* buf = static_cast<uint8_t*>(alloc_guest_ool(2 * pg));
    expect("guest fault test pages mapped", buf != nullptr, 1);
    if (buf) {
      uint8_t* noacc = buf;
      uint8_t* ro = buf + pg;
      expect("mprotect noacc PROT_NONE", mprotect(noacc, pg, PROT_NONE), 0);
      expect("mprotect ro PROT_READ", mprotect(ro, pg, PROT_READ), 0);
      const uint64_t kNoAcc = reinterpret_cast<uint64_t>(noacc);
      const uint64_t kRo = reinterpret_cast<uint64_t>(ro);

      std::string match_disk;
      putCStr(match_disk, "<dict><key>BSD Name</key><string>disk0s1</string></dict>");
      const uint64_t disk_node = ask_port(2873, mig::Kobj::kIoObject, 0, match_disk);
      expect("fault test found disk0s1", disk_node != ~0ull, 1);
      if (disk_node != ~0ull) {
        auto make_2889 = [&](uint64_t dst, uint64_t cap) {
          std::string req;
          putCStr(req, "IOService");
          putCStr(req, "BSD Name");
          put32(req, 0);
          put64(req, dst);
          put64(req, cap);
          return req;
        };
        auto make_2888 = [&](uint64_t dst, uint64_t cap) {
          std::string req;
          put64(req, dst);
          put64(req, cap);
          return req;
        };
        constexpr int32_t kBadArg = static_cast<int32_t>(0xe00002c2);
        expect("2889 PROT_NONE returns kIOReturnBadArgument",
               ask(2889, static_cast<uint32_t>(disk_node), make_2889(kNoAcc, pg)), kBadArg);
        expect("2889 PROT_READ returns kIOReturnBadArgument",
               ask(2889, static_cast<uint32_t>(disk_node), make_2889(kRo, pg)), kBadArg);
        expect("2888 PROT_NONE returns kIOReturnBadArgument",
               ask(2888, static_cast<uint32_t>(disk_node), make_2888(kNoAcc, pg)), kBadArg);
        expect("2888 PROT_READ returns kIOReturnBadArgument",
               ask(2888, static_cast<uint32_t>(disk_node), make_2888(kRo, pg)), kBadArg);

        expect("restore noacc to PROT_READ|PROT_WRITE for control", mprotect(noacc, pg, PROT_READ | PROT_WRITE), 0);
        std::string rep2889, rep2888;
        memset(noacc, 0xaa, pg);
        expect("2889 writable succeeds",
               ask(2889, static_cast<uint32_t>(disk_node), make_2889(kNoAcc, pg), &rep2889), 0);
        {
          uint64_t written = 0;
          if (rep2889.size() >= 8) memcpy(&written, rep2889.data(), 8);
          expect("2889 wrote non-empty bytes", written > 0 && written <= pg ? 1 : 0, 1);
          expect("2889 destination no longer sentinel",
                 written > 0 && noacc[0] != 0xaa ? 1 : 0, 1);
        }
        memset(noacc, 0x55, pg);
        expect("2888 writable succeeds",
               ask(2888, static_cast<uint32_t>(disk_node), make_2888(kNoAcc, pg), &rep2888), 0);
        {
          uint64_t written = 0;
          if (rep2888.size() >= 8) memcpy(&written, rep2888.data(), 8);
          expect("2888 wrote non-empty bytes", written > 0 && written <= pg ? 1 : 0, 1);
          expect("2888 destination no longer sentinel",
                 written > 0 && noacc[0] != 0x55 ? 1 : 0, 1);
        }
        expect("re-protect noacc PROT_NONE", mprotect(noacc, pg, PROT_NONE), 0);
      }

      std::string match_hid;
      putCStr(match_hid, "<dict><key>IONameMatch</key><string>compassmotion</string></dict>");
      const uint64_t hid_obj = ask_port(2873, mig::Kobj::kIoMain, 0, match_hid);
      expect("fault test found compassmotion", hid_obj != ~0ull, 1);
      if (hid_obj != ~0ull) {
        auto send_2828 = [&](uint32_t rq_size, uint64_t addr, uint32_t sz) {
          uint8_t body[20] = {};
          const uint32_t count = 1;
          memcpy(body, &count, 4);
          memcpy(body + 4, &addr, 8);
          body[4 + 11] = 1;  // MACH_MSG_OOL_DESCRIPTOR
          memcpy(body + 4 + 12, &sz, 4);
          mig::Request rq{};
          rq.id = 2828;
          rq.kobj_data = hid_obj;
          rq.bits = 0x80000000u;
          rq.size = rq_size;
          rq.body = body;
          mig::ReplySpec out;
          return iokit::serve(mig::Kobj::kIoObject, rq, out) ? out.ret : 0x7fffffff;
        };
        expect("2828 truncated complex message handled safely", send_2828(24, kNoAcc, 32), 0);
        expect("2828 PROT_NONE OOL descriptor handled safely", send_2828(24 + 4 + 16, kNoAcc, 32), 0);
        expect("2828 oversized OOL descriptor handled safely", send_2828(24 + 4 + 16, kRo, 0x100000), 0);
      }

      munmap(buf, 2 * pg);
    }
  }

  // IOHIDSystem / Apple Internal Trackpad acceleration parameter persistence (MIG 2821 & 2828).
  {
    std::string match_hidsys;
    putCStr(match_hidsys, "<dict><key>IOProviderClass</key><string>IOHIDSystem</string></dict>");
    const uint64_t hidsys_obj = ask_port(2873, mig::Kobj::kIoMain, 0, match_hidsys);
    expect("IOHIDSystem found", hidsys_obj != ~0ull, 1);
    std::string match_ptr;
    putCStr(match_ptr, "<dict><key>IONameMatch</key><string>pointer</string></dict>");
    const uint64_t ptr_obj = ask_port(2873, mig::Kobj::kIoMain, 0, match_ptr);
    expect("pointer service found", ptr_obj != ~0ull, 1);

    if (hidsys_obj != ~0ull && ptr_obj != ~0ull) {
      auto opened = hid_request(2862, mig::Kobj::kIoObject, hidsys_obj, 1 /*kIOHIDParamConnectType*/);
      expect("IOHIDSystem IOServiceOpen succeeds", opened.ret == 0 && opened.ports.size() == 1 ? 1 : 0, 1);
      uint64_t hidsys_conn = ~0ull;
      if (!opened.ret && opened.ports.size() == 1)
        (void)ipc::kobject_of(opened.ports[0], &hidsys_conn);

      auto set_props = [&](uint32_t mig_id, mig::Kobj kind, uint64_t obj, const std::string& blob) {
        const uint64_t saved_hi = vm::g_guest_hi;
        vm::g_guest_hi = UINT64_MAX;
        uint8_t body[20] = {};
        const uint32_t count = 1;
        const uint64_t addr = reinterpret_cast<uint64_t>(blob.data());
        const uint32_t sz = static_cast<uint32_t>(blob.size());
        memcpy(body, &count, 4);
        memcpy(body + 4, &addr, 8);
        body[4 + 11] = 1;  // MACH_MSG_OOL_DESCRIPTOR
        memcpy(body + 4 + 12, &sz, 4);
        mig::Request rq{};
        rq.id = mig_id;
        rq.kobj_data = obj;
        rq.bits = 0x80000000u;
        rq.size = 24 + sizeof body;
        rq.body = body;
        mig::ReplySpec out;
        int32_t rc = iokit::serve(kind, rq, out) ? out.ret : 0x7fffffff;
        vm::g_guest_hi = saved_hi;
        return rc;
      };

      auto get_xml_prop = [&](uint64_t obj, const char* name) {
        std::string req, ool;
        putCStr(req, name);
        (void)ask(2805, static_cast<uint32_t>(obj), req, nullptr, mig::Kobj::kIoObject, nullptr, &ool);
        return ool;
      };

      // 1. IOHIDSetParameter / IOHIDSetAccelerationWithKey sends a 4-byte LE int32 OSData
      //    via io_connect_set_properties (2821) on IOHIDSystem (0x30000 = 3.0x).
      const char fixed3[4] = {0x00, 0x00, 0x03, 0x00};  // 0x00030000 LE
      Val data_req = Val::dictOf({
          {"HIDTrackpadAcceleration", Val::data(std::string(fixed3, sizeof fixed3))},
      });
      std::string bin_req("\xd3\x00\x00\x00", 4);
      encode(data_req, true, bin_req);
      expect("IOHIDSystem 2821 OSData HIDTrackpadAcceleration",
             set_props(2821, mig::Kobj::kIoConnect, hidsys_conn, bin_req), 0);

      std::string params_xml = get_xml_prop(hidsys_obj, "HIDParameters");
      expect("IOHIDSystem HIDParameters reflects updated HIDTrackpadAcceleration",
             params_xml.find("<key>HIDTrackpadAcceleration</key><integer size=\"64\">0x30000</integer>") !=
                 std::string::npos,
             1);
      expect("IOHIDSystem HIDParameters preserves existing HIDClickTime",
             params_xml.find("<key>HIDClickTime</key>") != std::string::npos, 1);
      std::string ptr_accel_xml = get_xml_prop(ptr_obj, "HIDTrackpadAcceleration");
      expect("pointer service reflects updated HIDTrackpadAcceleration",
             ptr_accel_xml.find("0x30000") != std::string::npos, 1);

      // 2. Nested HIDParameters dict with float <real> and 32-bit negative OSNumber (-1.0 = -65536).
      const std::string xml_nested =
          "<dict><key>HIDParameters</key><dict>"
          "<key>HIDPointerAcceleration</key><real>2.5</real>"
          "<key>HIDTrackpadScrollAcceleration</key><integer>0x18000</integer>"
          "</dict></dict>";
      expect("IOHIDSystem 2828 nested HIDParameters",
             set_props(2828, mig::Kobj::kIoObject, hidsys_obj, xml_nested), 0);
      Val neg32 = Val(uint64_t{0xffff0000u});  // -65536 in 32-bit 16.16 fixed point
      neg32.bits = 32;
      Val neg_req = Val::dictOf({{"HIDMouseAcceleration", neg32}});
      std::string bin_neg("\xd3\x00\x00\x00", 4);
      encode(neg_req, true, bin_neg);
      expect("IOHIDSystem 2821 signed 32-bit OSNumber HIDMouseAcceleration",
             set_props(2821, mig::Kobj::kIoConnect, hidsys_conn, bin_neg), 0);
      params_xml = get_xml_prop(hidsys_obj, "HIDParameters");
      expect("IOHIDSystem HIDParameters reflects float HIDPointerAcceleration (2.5 -> 0x28000)",
             params_xml.find("<key>HIDPointerAcceleration</key><integer size=\"64\">0x28000</integer>") !=
                 std::string::npos,
             1);
      expect("IOHIDSystem HIDParameters reflects HIDTrackpadScrollAcceleration (0x18000)",
             params_xml.find("<key>HIDTrackpadScrollAcceleration</key><integer size=\"64\">0x18000</integer>") !=
                 std::string::npos,
             1);
      expect("IOHIDSystem HIDParameters sign-extends negative 32-bit HIDMouseAcceleration",
             params_xml.find("<key>HIDMouseAcceleration</key><integer size=\"64\">0xffffffffffff0000</integer>") !=
                 std::string::npos,
             1);

      // 3. Setting HIDTrackpadAcceleration directly on the pointer IOHIDEventService (2828)
      //    also updates shared state visible via IOHIDSystem.
      const std::string xml_ptr =
          "<dict><key>HIDTrackpadAcceleration</key><integer>0x20000</integer></dict>";
      expect("pointer service 2828 HIDTrackpadAcceleration",
             set_props(2828, mig::Kobj::kIoObject, ptr_obj, xml_ptr), 0);
      params_xml = get_xml_prop(hidsys_obj, "HIDParameters");
      expect("IOHIDSystem HIDParameters sees update written via pointer service",
             params_xml.find("<key>HIDTrackpadAcceleration</key><integer size=\"64\">0x20000</integer>") !=
                 std::string::npos,
             1);
    }
  }

  {
    // XmlParser boolean tag handling: self-closing, paired, and mismatched closing tags.
    auto match_xml = [&](const char* xml) {
      std::string body;
      putCStr(body, xml);
      return ask_port(2873, mig::Kobj::kIoMain, 0, body);
    };
    const char* kSelfClose = "<dict><key>IOPropertyMatch</key><dict><key>Whole</key><true/></dict></dict>";
    const char* kPaired = "<dict><key>IOPropertyMatch</key><dict><key>Whole</key><true></true></dict></dict>";
    const char* kMismatch = "<dict><key>IOPropertyMatch</key><dict><key>Whole</key><true></false></dict></dict>";
    const char* kUnclosed = "<dict><key>IOPropertyMatch</key><dict><key>Whole</key><true></dict></dict>";
    expect("xml self-closing boolean matches", match_xml(kSelfClose) != ~0ull, 1);
    expect("xml paired boolean matches", match_xml(kPaired) != ~0ull, 1);
    expect("xml mismatched boolean rejected", match_xml(kMismatch) == ~0ull, 1);
    expect("xml unclosed boolean rejected", match_xml(kUnclosed) == ~0ull, 1);
    // AssistiveTouch shares an integer between two press timeouts. Define it
    // on an ignored key and match a real service through the referenced usage.
    expect("xml shared integer resolves to the original value",
           match_xml("<dict><key>PrimaryUsagePage</key><integer>65280</integer>"
                     "<key>IOProbeScore</key><integer ID=\"0\" size=\"32\">0x4</integer>"
                     "<key>PrimaryUsage</key><integer IDREF=\"0\"/></dict>") != ~0ull, 1);
    expect("xml duplicate integer definition rejected",
           match_xml("<dict><key>IOProbeScore</key><integer ID=\"1\">4</integer>"
                     "<key>IOKitDebug</key><integer ID=\"1\">5</integer></dict>") == ~0ull, 1);
    expect("xml integer reference without a definition rejected",
           match_xml("<dict><key>IOPropertyMatch</key><dict><key>Whole</key><true/></dict>"
                     "<key>IOProbeScore</key><integer IDREF=\"0\"/></dict>") == ~0ull, 1);
  }

  {
    std::string match;
    putCStr(match, "<dict><key>PrimaryUsagePage</key><integer>65280</integer>"
                   "<key>PrimaryUsage</key><integer>4</integer></dict>");
    uint64_t als_obj = ask_port(2873, mig::Kobj::kIoMain, 0, match);
    expect("ambient light service matched", als_obj != ~0ull, 1);
    uint64_t als_conn = 0;
    uint32_t* q = als_obj == ~0ull ? nullptr : open_hid_queue(als_obj, als_conn);
    expect("ambient light queue opened", q != nullptr, 1);
    if (q) {
      expect("ambient light notify port registered", hid_request(2818, mig::Kobj::kIoConnect, als_conn).ret, 0);
      auto send_als = [&](float x, float y, float z, uint64_t t_ns, uint32_t& out_level, double& out_cct) {
        const uint32_t off = q[2];
        hostlink::deliver_input({.kind = hostlink::Input::kSensor, .a = hostlink::kAmbientLight,
                                 .x = x, .y = y, .z = z, .time_ns = t_ns});
        const uint32_t end = q[2];
        if (end <= off || off + 4 + 28 + 80 > end) return false;
        const uint8_t* entry = reinterpret_cast<const uint8_t*>(q) + 12 + off;
        uint32_t entry_size = 0;
        memcpy(&entry_size, entry, 4);
        if (entry_size != 28 + 80) return false;
        const uint8_t* data = entry + 4 + 28;
        memcpy(&out_level, data + 16, 4);
        memcpy(&out_cct, data + 72, 8);
        return true;
      };
      uint32_t level = 999;
      double cct = -1.0;
      const float nan = std::numeric_limits<float>::quiet_NaN();
      expect("ambient light D65 event enqueued", send_als(95.047f, 100.0f, 108.883f, 9'000'000'000ull, level, cct), 1);
      expect("ambient light D65 level", level, 100);
      expect("ambient light D65 CCT near 6503K", cct > 6400.0 && cct < 6600.0, 1);
      expect("ambient light pole event enqueued", send_als(0.5f, 0.1858f, 0.3142f, 9'010'000'000ull, level, cct), 1);
      expect("ambient light pole CCT stays 0", cct == 0.0, 1);
      expect("ambient light NaN event enqueued", send_als(nan, nan, nan, 9'020'000'000ull, level, cct), 1);
      expect("ambient light NaN level clamped to 0", level, 0);
      expect("ambient light NaN CCT stays 0", cct == 0.0, 1);
      expect("ambient light negative Y event enqueued", send_als(1.0f, -1.0f, 0.0f, 9'030'000'000ull, level, cct), 1);
      expect("ambient light negative Y level clamped to 0", level, 0);
      expect("ambient light negative Y CCT stays 0", cct == 0.0, 1);
    }
  }

  {
    // Apple TV HDMI/HDR10 runtime handlers vs HomeView exclusion (fresh exec so iokit loads tvroot).
    auto make_tv_registry = [&]() -> std::string {
      std::vector<Val> color_arr;
      for (uint64_t id = 1; id <= 7; ++id)
        color_arr.push_back(Val::dictOf({{"ID", Val(id)}}));
      Val timing_arr = Val::arrOf({Val::dictOf({{"ID", Val(uint64_t{1})}})});
      Val tv_fb = Val::dictOf({
          {"name", Val("disp0")},
          {"class", Val("IOMobileFramebufferShim")},
          {"chain", Val::arrOf({Val("IOMobileFramebufferShim"), Val("IOMobileFramebuffer"),
                                Val("IOService"), Val("IORegistryEntry"), Val("OSObject")})},
          {"id", Val(201)},
          {"planes", Val(1)},
          {"props", Val::dictOf({
              {"AppleTV", Val(true)},
              {"DisplayAttributes", Val::dictOf({
                  {"SupportsPQEOTF", Val(true)},
                  {"SupportsHDRStaticMetadataType1", Val(true)},
              })},
              {"ColorElements", Val::arrOf(color_arr)},
              {"TimingElements", timing_arr},
          })},
          {"children", Val::arrOf({})},
      });
      auto av_node = [](const char* cls, uint64_t id) {
        return Val::dictOf({
            {"name", Val(cls)},
            {"class", Val(cls)},
            {"chain", Val::arrOf({Val(cls), Val("IOService"), Val("IORegistryEntry"), Val("OSObject")})},
            {"id", Val(id)},
            {"planes", Val(1)},
            {"props", Val::dictOf({{"IOClass", Val(cls)}})},
            {"children", Val::arrOf({})},
        });
      };
      Val tv_root = Val::dictOf({
          {"name", Val("Root")},
          {"class", Val("IORegistryEntry")},
          {"chain", Val::arrOf({Val("IORegistryEntry"), Val("OSObject")})},
          {"id", Val(1)},
          {"planes", Val(3)},
          {"props", Val::dictOf({})},
          {"children", Val::arrOf({
              tv_fb,
              av_node("IOAVController", 202),
              av_node("IOAVService", 203),
              av_node("IOAVVideoInterface", 204),
          })},
      });
      std::string bytes("\xd3\x00\x00\x00", 4);
      encode(tv_root, true, bytes);
      return bytes;
    };
    const std::string tv_bytes = make_tv_registry();
    char tv_root_dir[128], tv_cache_dir[192], tv_reg_path[256], mk_tv[256];
    snprintf(tv_root_dir, sizeof tv_root_dir, "%s/tvroot", root);
    snprintf(tv_cache_dir, sizeof tv_cache_dir, "%s/System/Library/Caches/idroid", tv_root_dir);
    snprintf(mk_tv, sizeof mk_tv, "mkdir -p %s", tv_cache_dir);
    expect("mkdir tvroot cache dir", system(mk_tv), 0);
    snprintf(tv_reg_path, sizeof tv_reg_path, "%s/registry.bin", tv_cache_dir);
    FILE* tf = fopen(tv_reg_path, "wb");
    expect("open tv registry.bin", tf != nullptr, 1);
    if (tf) {
      fwrite(tv_bytes.data(), 1, tv_bytes.size(), tf);
      fclose(tf);
    }
    auto run_mode = [&](const char* mode) {
      fflush(stdout);
      pid_t child = fork();
      if (child == 0) {
        setenv("IOKIT_TV_TEST_ROOT", tv_root_dir, 1);
        setenv("IOKIT_TV_TEST_MODE", mode, 1);
        char* const args[] = {const_cast<char*>("iokittest"), nullptr};
        execv("/proc/self/exe", args);
        _exit(127);
      }
      int status = 0;
      return child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    };
    expect("Apple TV HDMI/HDR10 runtime handlers", run_mode("tv"), 1);
    expect("HomeView excluded from Apple TV HDMI/HDR10 handlers", run_mode("homeview"), 1);
  }

  std::string rm = std::string("rm -rf ") + root;
  system(rm.c_str());

  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
