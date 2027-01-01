// SPDX-License-Identifier: GPL-3.0-or-later

// The GPU: an accelerator service Metal finds (IOAcceleratorES) and the user clients of
// reims-vgpu's guest Metal bundle on it (/System/Library/Extensions/reims-graphics.bundle,
// class RgfxMetalDevice), with ikernel in the place of that project's guest kext.
//
// Apple's IOGPU base's calls are answered here. The bundle's own client is one of two:
//  - with a host (--gpu SOCKET), the process's client at the GPU's host process, which holds
//    reims-vgpu's device and does the kext's part (kernel/gpu_link.h): its calls go there as
//    they are, and the blocks of the device's region it is given are mapped here, in its window;
//  - with none (--gpu-record FILE), the open of a device recorded on a host (the registers a
//    driver's start reads and the device info, as the host library gave them there): the
//    features, device info, context and completion wait, and nothing the device would carry out.
#pragma once
#include <cstdint>
#include <span>
#include <string>
#include <vector>

#include "gpu_link.h"

namespace idroid::gpu {

// The class of the accelerator's registry entry Metal matches.
inline constexpr char kServiceClass[] = "IOAcceleratorES";
// The connect type of the bundle's own client on it ('RGFX'): the one whose calls are many.
inline constexpr uint32_t kBundleClient = 0x52474658;

// --gpu-record FILE (a host path): the device the accelerator answers for. False, with
// the reason logged, where the file is not a record this kernel reads.
bool use_record(const char* host_path);
// --gpu SOCKET: the GPU's host process, at a unix socket's path ("@name": the abstract
// namespace). False, with the reason logged, where no host answers there with a device.
bool use_host(const char* socket_path);
// Whether there is a device: the registry has the accelerator only then.
bool present();
// The Vulkan vendor and device IDs parsed from the device info's architecture name, if present.
bool pci_ids(uint32_t* vendor_id, uint32_t* device_id);
// A recorded accelerator can be enumerated but cannot execute Metal blits.
bool has_host();
// The immutable boot-time liveness descriptor, inherited by guest forks.
bool is_host_pidfd(int fd);
// Any long-lived GPU-internal descriptor (host pidfd or cached surface RAM fd).
bool is_internal_fd(int fd);
// --gpu-only NAME (repeatable): only these programs may see an accelerator.
void allow_only(const char* program);
bool restricted();
// --gpu-not NAME: a program (its file's name) that finds no accelerator, so Metal gives it no
// device, as in a boot without a GPU. For one whose use of it the host's driver cannot take.
void keep_from(const char* program);
// Whether this process's program is one of those.
bool kept_from_here();
// Whether the program of that name is one of them.
bool kept_from(const char* program);

// IOServiceOpen on the accelerator with this connect type. Returns an IOReturn.
int32_t open(uint32_t type);
// IOServiceClose of such a connection.
void close(uint32_t type);
// Forgets this process's context (exec: the address space is gone).
void reset();
// Keep clientless sockets and the surface RAM descriptor stable across
// the host fork. Acquire after the IOSurface local lock.
void before_fork();
void after_fork(bool child);
// In a fork's child: the parent's client and context are not its own.
void reset_after_fork();

// Async-signal-safe SIGSEGV hook for write-protected Shared pool texture pages.
bool handle_pool_write_fault(int sig, int si_code, uint64_t pc, uint64_t addr);
// Restores writability on any write-protected Shared pool pages overlapping [addr, addr + len).
// True where a host call that failed on the range is worth one more try, so also for pages
// another thread has restored already: a caller must bound its retries.
bool prepare_write(uint64_t addr, uint64_t len);
// Whether every byte in [lo, hi) lies in an active, logically writable Shared pool watch block.
bool is_watched_writable(uint64_t lo, uint64_t hi);
// The first byte of [lo, hi) in a page that is write-protected or about to be; hi if none is.
// Changes nothing.
uint64_t first_protected(uint64_t lo, uint64_t hi);
// Invalidates GPU pool watch tracking when the guest changes protections or unmaps a range.
void on_protect(uint64_t addr, uint64_t len, int new_prot);
void on_unmap(uint64_t addr, uint64_t len);

// A user-client method on a connection of `type`. struct_out_max is the size the caller
// gave for its struct output. Returns an IOReturn; out keeps the count asked for,
// struct_out is resized to the bytes produced.
int32_t method(uint32_t type, uint32_t selector, std::span<const uint64_t> in,
               const std::string& struct_in, uint64_t struct_out_max, std::span<uint64_t> out,
               std::vector<uint8_t>& struct_out);
// iokit_user_client_trap on a connection of `type`: index and its arguments. Returns an IOReturn.
int32_t trap(uint32_t type, uint32_t index, const uint64_t* args);

// ---- shared events across processes (with a host) ------------------------------------------------
//
// The Metal bundle uses an IOSurface as the event's token. The surface holds the host's
// name (kernel/gpu_link.h) until its last reference, including any Mach ports, goes away.
// Older bundles use a connection of type 'RGSE' whose datum is kEventPortTag | the name.
// These two selectors are the old connection's export and import calls.
inline constexpr uint32_t kEventExport = 10, kEventImport = 11;
inline constexpr uint32_t kEventClient = 0x52475345;
inline constexpr uint64_t kEventPortTag = 1ull << 63;

// A new port's name, 0 where the device makes none.
uint64_t event_port_open();
// A call on the port `name`. Returns an IOReturn; out keeps the count asked for.
int32_t event_method(uint64_t name, uint32_t selector, std::span<const uint64_t> in,
                     std::span<uint64_t> out);
// The port's last send right is gone. Called with the IPC tables locked: the host hears of
// it at this or another process's next call.
void event_port_gone(uint64_t name);

// The display's part in a swap (kernel/iokit.cpp), on the thread that shows swaps. Waits
// until the event of port `name` is at least `value`: false where it is not after
// `timeout_ms`.
bool event_wait(uint64_t name, uint64_t value, uint32_t timeout_ms);
// Sets the event of port `name` to `value`.
void event_signal(uint64_t name, uint64_t value);
// Shows surface `surface` on the display from the GPU's own picture of it (the host's display
// link, kernel/display_link.h). False where the host shows nothing now. `*copied` (where
// asked for): the picture is in the display's own buffer, and the surface may be drawn into
// again though it is what the screen shows. `since_ns` (CLOCK_MONOTONIC), where nonzero, is when
// the compositor gave the swap, and `period_ns` the panel's refresh period, which the host times
// its part of the frame against (kernel/gpu_link.h's kPresent). `swap`, where nonzero, is the
// swap's id, which shown() names it by once it is on the screen. `not_before_ns`
// (CLOCK_MONOTONIC), where nonzero, is the time the screen is not to show the picture before
// (kernel/frame_pace.h). `*hidden` (where asked for): the host declined the picture because
// the app explicitly has no visible display surface (kPresentHidden). `pace_hidden`: the
// kernel is already pacing SwapEnd while hidden, so the host may use its steady hidden wait.
bool present_surface(uint32_t surface, bool* copied = nullptr, uint64_t since_ns = 0, uint64_t period_ns = 0,
                     uint32_t swap = 0, uint64_t not_before_ns = 0, bool* hidden = nullptr,
                     bool pace_hidden = false);
// A swap the screen has shown (kernel/gpu_link.h's kShown): the id its present gave, when its
// picture was on the glass (CLOCK_MONOTONIC nanoseconds) and how long before that the screen's
// compositor took it (0: not known).
using Shown = gpulink::Shown;
// Waits up to `timeout_ms` for swaps the screen has shown and writes up to `max` of them, oldest
// first, on a connection of the calling thread's own (`*link`, -1 before the first call; the
// caller closes it): how many, 0 after the wait; -1 where no host answers (there is none, or it
// is gone), -2 where the host tells of no swap (it has no display of its own, or is from before
// kShown).
int shown(int* link, Shown* out, int max, uint32_t timeout_ms, unsigned feedback);
// The calling thread carries iOS's frames (the compositor's render thread, `compositor`, or
// an app's main thread; `launch` requests immediate ADPF headroom for a cold-launching app):
// the host gives it the frame's performance hint (kernel/gpu_link.h's kFrameThread). Returns
// true when the host accepted the registration, false where there is no host or the RPC failed.
bool frame_thread(bool compositor = false, bool launch = false);

// Sets the display's 3x3 linear-RGB colour matrix (IOMobileFramebufferSetMatrix, nine floats
// row-major) on the GPU host so its presenter can apply Night Shift and True Tone in the display
// pass. When `generation` is nonzero, submissions older than a generation already accepted are
// skipped so GPU delivery stays ordered with hostlink::color_matrix(). Returns false when there
// is no host or the host does not support kDisplayColor.
bool color_matrix(const float m[9], uint64_t generation = 0);

// The single-layer case with no outstanding release from the previous swap. `swap`,
// `not_before_ns`, and `hidden` as present_surface's.
gpulink::SwapResult swap_surface(uint32_t surface, uint64_t since_ns, uint64_t period_ns,
                                 uint64_t wait_name, uint64_t wait_value, uint32_t timeout_ms,
                                 uint64_t signal_name, uint64_t signal_value, uint32_t swap = 0,
                                 uint64_t not_before_ns = 0, bool* hidden = nullptr);

// ---- surfaces in place (with a host) -------------------------------------------------------------
//
// The GPU works on an IOSurface's own pages where they are bytes of the host's surface RAM, one
// file every surface is then allocated from (kernel/iosurface.cpp, kernel/gpu_link.h): the
// bundle's ask for the surface's block in place carries where the surface lies in it, and the
// host's device keeps a copy of the surface in the GPU's memory, which meets the pages at a
// CPU's lock of the surface.
//
// The surface RAM's file, open in this process, and its size: false where the host has none.
bool surface_ram(int* fd, uint64_t* size, bool* polling = nullptr);
// A CPU's lock of surface `id`, one a block in place was asked for: returns once its pages
// hold what the GPU drew; a lock that writes has the GPU read them again.
void surface_lock(uint32_t id, bool read_only);
// A writer exported the surface before unlocking it. Refresh a cached GPU read.
void surface_publish(uint32_t id);
// Surface `id` is gone from every process. False where the host still uses its pages, which
// then are no other surface's.
bool surface_gone(uint32_t id);
// A submitted surface registration lost its reply. Has this client finished teardown?
bool surface_client_gone(uint64_t client);
// On a host with polling, bit i set means the pixels of ids[i] may be reused.
// A failed exchange releases nothing. No GPU completion wait on the calling thread.
uint32_t released_surfaces(std::span<const uint32_t> ids);
// The bytes IOSurface aligns the bytes per row and the plane offsets it works out to, so that the
// host's GPU can lie a linear image over a surface's pages in place (kernel/iosurface.cpp). It is
// the device info's linear_row_alignment, read as reims-vgpu's guest kext reads it: a power of two
// past 64 and at most a page, else IOSurface's own 64. It is 64 without a device. Set before the
// first fork, and so the same in every process.
uint32_t surface_row_alignment();
// Driver-probed linear render-target plane layout reported by the GPU host (kSurfacePlaneLayout):
// `alignment` is the minimum offset alignment, `size_alignment` is the trailing size rounding,
// and `rt_tile_bytes`/`rt_header_bytes` give a per-128x64-tile metadata tail plus fixed header
// bytes when a driver requires them (e.g. Mali Transaction Elimination CRC metadata).
struct SurfacePlaneLayout {
  uint32_t alignment;
  uint32_t size_alignment;
  uint32_t rt_tile_bytes;
  uint32_t rt_header_bytes;
};
SurfacePlaneLayout surface_plane_layout();
// Has CoreVideo lay out its buffers' rows at surface_row_alignment() too: writes the guest's
// preference com.apple.corevideo corevideo_minimum_alignment (in /Library/Preferences, every
// user's) under the root. CoreVideo aligns the bytes per row of the buffers it makes to the least
// common multiple of that preference (64 where it is not set) and what the creator asks for, and
// never asks IOSurface for its alignment: at 64 bytes, the surfaces of CVPixelBufferPools (the
// camera's frames) are copies for the GPU. Called once at boot, before launchd, so that cfprefsd
// reads it as it starts.
void write_corevideo_alignment();

}  // namespace idroid::gpu
