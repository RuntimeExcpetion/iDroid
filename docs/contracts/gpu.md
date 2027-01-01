# Contract: the GPU pipeline

How Metal in the guest reaches a GPU on the host, and which parts of that path may be
replaced. Overview: [../layers.md](../layers.md). How the Android implementation works,
is built and is tested: [gpu/README.md](../../gpu/README.md).

## Today

```
 guest process            ikernel               GPU host                    host backend
 Metal                    accelerator's         device (libreims_vgpu)      shows frames
 reims-graphics.bundle -> user clients       -> translator (metal2vulkan) -> display link
 (Metal driver)           kernel/gpu.cpp        gpu/host/gpu-host.cpp       (app's layer)
                 IOKit                gpu link                   display link
```

### Stages

| Stage | What it is | Implementation in tree | Interface to the next |
| --- | --- | --- | --- |
| Guest driver | A Metal driver bundle iOS loads for the accelerator service in the registry (`RgfxAccelerator`) | `reims-graphics.bundle`, from reims-vgpu with `gpu/patches/reims-vgpu` | IOKit user client calls |
| Carrier | Passes the driver's calls on unchanged and maps the memory the host grants | `kernel/gpu.cpp` | GPU link, `kernel/gpu_link.h` |
| Device | Holds the graphics device and does what the kernel extension does on a Mac: control ring, memory region, contexts, shared events | `gpu/host/gpu-host.cpp` with `libreims_vgpu.so` | calls into the translator |
| Translator | Carries out Metal's commands on the host's graphics API | metal2vulkan with `gpu/patches/metal2vulkan`, on Vulkan | the host's GPU |
| Presenter | Puts each swap's surface on the screen and reports when it was shown | `gpu-host` draws into an `AHardwareBuffer`; the app gives it to SurfaceFlinger | display link, `kernel/display_link.h` |

### What holds

- **G1. The guest side does not know the translator.** The bundle and `kernel/gpu.cpp`
  are the same whatever carries out the commands. `ikernel` forwards calls by selector and
  does not interpret Metal.
- **G2. The GPU link is the stage boundary.** `SOCK_SEQPACKET` connections carrying
  requests and replies (or one-way `kMethodNoReply` packets on the client's ordered
  connection when `kOpen` advertises `kOpenOneWay`, optionally upgraded via
  `kAttachShmRpc` [v1] or `kAttachShmRpcWatch` [v2] to a shared-memory SPSC RPC ring in
  `kernel/gpu_shm_rpc.h` when `kOpen` advertises `kOpenShmRpc` / `kOpenShmRpcWatch`),
  magic `IGLK`, operations 1 to 25 (`kernel/gpu_link.h`). `gpu_link.h` and `gpu_shm_rpc.h`
  include no `ikernel` header, so a host builds against them alone.

  When `kOpen` returns `kOpenOneWay` in `out[0]`, the client keeps a dedicated ordered
  connection and may send `kMethodNoReply` (op 21) without waiting for a reply packet for
  selectors whose host validation and outputs are completely determined by the request:
  - `Doorbell` (selector `0`, `in.size() == 1`, `in[0] <= UINT32_MAX`,
    `in[0] != RGFX_CONTROL_RING_ID`, no outputs);
  - `SurfaceRetire` (selector `9`, `in.size() == 2`, no outputs);
  - `SubmitBatch` (selector `5`, non-publishing destroy-only batches of
    `RGFX_CMD_OBJECT_DESTROY` messages belonging to the open context and excluding tracked
    queues; deterministic `out[0] = count`).

  All other calls — including `SurfaceBlockRelease` (selector `8`, which validates the
  caller's hold synchronously while offloading device writeback), `PoolGive` (selector `17`,
  which unmaps the Shared pool block in `ikernel` before returning it on the ordered channel
  so preceding destroys arrive first), single-object `Submit` (selector `0x105`, which returns
  a nonzero host sequence number for non-queue destroys), and tracked queue destroys — remain
  synchronous `kMethod` calls. Long-blocking calls (`TakeAnswers`, `SurfaceBlock`,
  `SurfaceBlockRelease`, `PoolTake` [selector `16`, which also receives a `dma-buf` fd via
  `SCM_RIGHTS`], `Alloc`, `Free`, `kEventExport`, `kEventImport`, shader-read
  `TEXTURE_FROM_IOSURFACE`, and shader/pipeline compilation `Submit`s) use separate pooled
  connections and drain pending one-way packets on the ordered connection first via a
  synchronous `Features` (selector `3`) barrier.
- **G3. The device is described before it is opened.** `kHello` returns a device record
  that the bundle is answered from. `--gpu-record FILE` answers from a stored record with
  no host: a device object, nothing drawn (`gpu/record/`).
- **G4. Memory is shared, not copied.** Two required files — and one optional RPC ring —
  reach the guest as descriptors over the link and are mapped by both sides:
  - the client's region (`kOpen`), blocks of which the host grants to the guest
    (`map_offset`, `map_size` in a reply);
  - the surface RAM (`kSurfaceRam`), one file from which `ikernel` allocates every
    IOSurface, in whole 16 KiB pages, so the GPU works on a surface's own pages in place;
  - optionally, Shared pool blocks (`kMethod`, selector `16` `PoolTake`), where the host
    passes a `dma-buf` fd via `SCM_RIGHTS` alongside a descriptor-relative `map_offset` and
    `map_size` so `ikernel` maps coherent GPU memory directly into the guest process and
    unmaps it before `PoolGive` (selector `17`) or client close;
  - optionally, a per-client shared-memory SPSC RPC ring (`kAttachShmRpc` when `kOpen`
    advertises `kOpenShmRpc`, or `kAttachShmRpcWatch` when `kOpen` also advertises
    `kOpenShmRpcWatch`) carrying ordered `kMethod` and `kMethodNoReply` calls; the v2
    watch extension (`ShmRpcWatch` in `kernel/gpu_shm_rpc.h`) appends per-4 KiB-page Shared
    pool write-protection watch bitmaps (`pool_prot`/`pool_dirty`) so `gpu-host` can
    announce dirty or unprotected copied-over texture pages to the translator before commit
    instead of re-copying static Shared pool textures on every submission, while mixed-version
    peers continue to negotiate v1 via `kAttachShmRpc`.

  The GPU host and the guest processes must therefore be able to map the same memory.
  A guest may also share a texture name through an IOSurface token when the host
  advertises shared texture names. Selectors 23 and 24 travel through `kMethod`.
  The calling process holds the token locally and the kernel pins it through the
  reply. The last reference sends `kSurfaceGone` to retire the name, including a
  token with no backing block in surface RAM.
- **G5. Presentation has two paths.** With a presenter (`kPresent`, `kSwap`), the swap's
  picture goes to the screen from the GPU with no copy and the host reports when it was on
  the glass (`kShown`). While the picture on the screen is the host's, `SwapEnd` of a swap
  with events returns with at most `kSwapsPending` swaps, its own among them, still without
  the host's reply (or after a second), so a host slower than the guest's refresh is not given
  ever more stale pictures to show.
  The guest's display colour matrix (`IOMobileFramebufferSetMatrix`)
  also reaches the host over `kDisplayColor` (op 24) so the presenter can apply it on linear
  RGB in its own display pass when the host backend defers display colour to the GPU layer
  (`kDisplayDefersColor` / `kDisplayColorApplied` in `kernel/display_link.h`). Without a
  presenter, the host answers `kIOReturnUnsupported` and `ikernel` shows the surface's pages
  itself, as copied frames on the panel link ([links.md](links.md)). A correct host backend
  needs only the second path. Where a compatible app explicitly reports no visible display
  surface (`kDisplayShowingHidden`), the host declines with `kPresentHidden` (`kPresent`
  `out[0]` alongside `kIOReturnUnsupported`, or `kSwap` optional `out[1]` alongside
  `SwapResult::Panel`): `ikernel` keeps the latest picture on the panel link for reconnecting
  and independent panel viewers while pacing `SwapEnd` to the host's hidden wait, and passes
  optional `kPresent` `in[5] = kPresentPaceHidden` once `SwapEnd` is paced so the host may
  use its longer steady hidden wait (waking immediately when the surface returns or the link
  falls back). Older kernels omit `in[5]` and keep the shorter initial hidden wait; older
  hosts never return `kPresentHidden` and leave `SwapEnd` unpaced.
- **G6. A surface is released only once the screen has its own copy** (`run_swap`,
  `swap_reply` in `kernel/gpu_link.h`). A lost or invalid reply never authorises a read of
  the source. A hidden decline follows the same uncopied ownership rule: `ikernel` keeps
  only the latest declined frame held as the panel's front picture until replaced by the
  next swap, releasing each previous frame's compositor signals as its successor takes over
  or when `show_swaps` processes a queued blank (`swaps_blank()` wakes paced `SwapEnd`
  callers immediately).
- **G7. Older hosts keep working.** New operations and wider requests are refused by an
  older host before it changes any state, and are asked again in the older form
  (`ask_swap`, `read_shown`).
- **G8. No GPU is a supported state of the protocol, not of the product.** The guest then
  renders on the CPU. On Android that is something the user has to choose
  ([gpu/README.md](../../gpu/README.md)).

### Ties to Android today

These are what a host on another system replaces.

- The presenter's buffers are `AHardwareBuffer` handles, sent with
  `AHardwareBuffer_sendHandleToUnixSocket`, with sync fences as descriptors
  (`kernel/display_link.h`).
- The display link is a socket in Linux's abstract namespace.
- Frame pacing uses Android's performance hints (`gpu/host/frame_hint.hpp`,
  `kFrameThread`).
- The translator's driver floor and workarounds are for Android's Vulkan drivers
  (`gpu/host/vulkan_adapt.c`, `vulkan_shim.c`, [docs/gpu/](../gpu/README.md)).
- The GPU host is a process of the same kernel as `ikernel`, so G4 is met by passing
  descriptors.

## Planned

The forks show where the seams already are, so little of this is new design. The GPU link's
operations (G2) do not change; its framing and memory do (G12).

```
   GPU link  ->  [ device core ]  ->  Translator  ->  host GPU
                        |
                        +---------->  Presenter   ->  host screen
```

- **G9. Device core.** The link's server, client and region bookkeeping, shared events,
  the surface cache. No graphics API and no window system. Shared by every host.
  `gpu/host/gpu-host.cpp` is close to this already: it is plain POSIX apart from what it
  includes for the display.
- **G10. The translator interface is reims-vgpu's `Platform` trait.** The library's core
  is generic over one trait whose methods mirror Metal's
  (`crates/reims-vgpu-vulkan/src/core/platform.rs`, with `ApiPlatform` in
  `crates/reims-vgpu/src/platform.rs` for guest memory, the display's images and block
  sources). A translator is an implementation of it. iDroid does not define an interface of
  its own here. What is planned is that the patch series can carry more than one platform
  and the build selects one.

  | Translator | Host graphics API | State |
  | --- | --- | --- |
  | metal2vulkan (the library's Vulkan platform) | Vulkan (Android, Linux) | in tree |
  | A Metal platform | Metal (macOS) | [carryseed](https://github.com/everettjf/carryseed): restores the Metal platform upstream once had and ports it to the current core |
  | AIR to WGSL | WebGPU (browser) | experimental, branch `browser-unkernel`. It decodes the command stream in JavaScript and does not go through the trait |

- **G11. The presenter is what `gpu/host/display_out.hpp` does.** Take a surface for a
  swap, show it, say when it reached the glass, give it back; report the screen's refresh
  period; say whether pictures are being taken at all. A presenter declares whether it is
  zero-copy or copies. Planned: that file's interface is written down and kept free of
  Android types, so that another presenter is another file.

  | Presenter | Buffer | State |
  | --- | --- | --- |
  | Android | `AHardwareBuffer` to SurfaceFlinger, over the display link | in tree |
  | macOS | a `CAMetalLayer` in the app's window | carryseed (`display_out_mac.mm`) |
  | Linux desktop | dmabuf to a Wayland compositor | none yet |
  | Browser | a canvas's WebGPU texture | experimental |
  | None | copied frames on the panel link (G5) | in tree |

- **G12. Memory across a boundary.** Where the GPU host is not on `ikernel`'s kernel (a
  microVM, a browser), G4 cannot be met by passing descriptors. The region and the surface
  RAM then lie in memory both sides can already map, and the link names them by address or
  offset in place of a descriptor. carryseed does this: the virtual machine's RAM is one
  shared memory object that the GPU host maps too, `ikernel` takes the region and the
  surface RAM from huge pages and sends their guest-physical addresses in `kHello`, and the
  link runs over a stream (`tcp:` or `vsock:`) with a fixed header before each payload. In a
  browser the same memory is a `SharedArrayBuffer`. This requires a virtual machine monitor
  that hands out the guest's RAM ([substrate.md](substrate.md)), and is a capability of the
  link ([links.md](links.md), L14). A substrate with no shared memory at all gets the
  copying path and no in-place surfaces.
- **G13. No build-time switches for a host in shared code.** A translator or presenter is
  selected by what is linked and by the target profile, not by `#ifdef` in the device core.
- **G14. Driver workarounds stay in their translator.** A fix for a Vulkan driver lives in
  `gpu/patches/metal2vulkan` or the Vulkan adapter, with the evidence
  [docs/gpu/](../gpu/README.md) asks for, and never reaches the device core or the guest.

### Conformance

`gpu/tests` and `scripts/test-gpu.sh` are the checks today and run on an Android device.
**Planned:** the tests that draw and read back (`metalfetch` and the regression set) run
against any translator, so that a new one is judged by the same pictures.
