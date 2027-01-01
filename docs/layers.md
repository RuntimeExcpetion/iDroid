# Layered architecture

iDroid began as "iOS on Android", but the design underneath, an XNU personality in user
space, does not depend on Android. Community forks already run it in other places:

- on an Apple Silicon Mac, with `ikernel` inside a small Linux virtual machine (krun) and
  Metal translated to Metal;
- on arm64 Linux, running iOS or macOS user space;
- in a web browser, on Linux compiled to WebAssembly (unkernel) with WebGPU.

This document names the layers that make this possible, says what may be replaced in each,
and points to the contract between each pair. The contracts are in
[docs/contracts/](contracts/). [architecture.md](architecture.md) remains the description of
how the Android product works today.

**How to read the status marks.** Each contract separates two kinds of statement:

- **Today**: what the code on `main` does, with the file it comes from. This is binding. A
  change that breaks it is an interface change and updates the contract in the same pull
  request.
- **Planned**: the agreed direction, not implemented yet. Nothing may rely on it.

## The layers

```
 L4  Host backend      Android app | macOS app | Linux desktop | web page | tools/panel.py
        ^  host links: panel, audio, battery, Wi-Fi, torch, Bluetooth, GPU, display
 L3  Host links        versioned wire protocols over a replaceable transport
        ^
 L2  Device model      IOKit registry, identity, device services (iPhone, iPad, Watch, Mac)
 L1  ikernel core      XNU semantics: BSD, Mach, IPC/MIG, VM, kqueue, workqueues
        ^  platform interface (inside ikernel)
 L0  Substrate         Linux arm64 ABI: Android kernel | Linux | krun microVM | unkernel
```

| Layer | Responsibility | Replaceable implementations | Contract |
| --- | --- | --- | --- |
| L0 Substrate | Runs arm64 code and provides the Linux ABI `ikernel` is built on | Android kernel, native Linux, Linux in a microVM, Linux in WebAssembly with a CPU emulator | [contracts/substrate.md](contracts/substrate.md) |
| L1 `ikernel` core | Answers the guest's system calls as XNU would | One implementation; its Linux-bound part sits behind a platform interface | [contracts/platform.md](contracts/platform.md), `tests/abi` |
| L2 Device model | What hardware the guest believes it runs on | Per guest device: iPhone, iPad, Watch, Mac | `tools/fwprep` registry, `kernel/identity.cpp` |
| L3 Host links | Carry the device's inputs and outputs to the host | The transport: Unix socket, TCP, vsock, a browser message channel | [contracts/links.md](contracts/links.md) |
| L4 Host backend | Shows the screen, plays sound, supplies input and sensors | Android app, and any program that speaks the links | [contracts/links.md](contracts/links.md) |

Hardware rendering crosses L3 and L4 as its own pipeline with three replaceable stages
(command stream, translator, presenter): [contracts/gpu.md](contracts/gpu.md).

Firmware preparation (`tools/fwprep`) is not a layer. It runs before boot and adapts the
firmware to the layers chosen: the guest device (L2) and the substrate's CPU (L0).

## Rules

These hold across all layers and are what reviews check.

1. **A layer talks only to the layer next to it, through the contract.** A host backend
   never reaches into `ikernel`'s arena; `ikernel` never calls an Android API.
2. **Extension is by protocol, not by in-process plugin.** Host backends are written in
   different languages (Java, Swift, JavaScript, Python). What they share is the wire
   format.
3. **A missing capability is absence, not a platform switch.** A host without a battery
   link gets a guest without a battery service. `ikernel` does not branch on which host it
   is. This follows the existing rule on vendor- and device-specific switches
   ([AGENTS.md](../AGENTS.md)).
4. **One `ikernel`.** Other hosts are reached by providing a substrate (L0), not by forking
   the XNU semantics. Semantics are judged against XNU and the firmware, on every substrate
   alike.
5. **`tools/fwprep` stays the single source of truth** for what is done to the firmware,
   whichever substrate and host it is prepared for.
6. **Contracts change with their code.** A pull request that changes a wire format, a
   required kernel facility, or the platform interface changes the contract file too.

## Combinations

A running system is one choice per layer. The ones known today:

| Scenario | L0 substrate | L3 transport | GPU translator | L4 backend | Where |
| --- | --- | --- | --- | --- | --- |
| Android phone | Android kernel | Unix sockets in the app's directory | metal2vulkan | `app/` | this repository |
| Development boot | Android kernel (adb shell) | TCP on loopback | metal2vulkan | `tools/panel.py` | this repository |
| arm64 Linux | Linux | TCP on loopback | none yet in tree | `tools/panel.py` | `IDROID_TARGET=local` |
| Apple Silicon Mac | Linux in a libkrun microVM | vsock | reims-vgpu's Metal platform | Swift app | [carryseed](https://github.com/everettjf/carryseed) |
| Web browser | unkernel + kwemu | `vm.connect` | AIR to WGSL on WebGPU | web page | branch `browser-unkernel`, experimental |

## Target profile (planned)

Today the choices above are spread over `ikernel` arguments, `fwprep` options chosen from
the CPU it runs on, and build flags. **Planned:** one target profile, a small file read by
both `fwprep` and `ikernel`, with three parts:

- **guest**: firmware build and device model (`iPhone14,7`, an iPad, a Watch, a Mac);
- **cpu**: the features the substrate's processor has (PAuth, RCpc, LSE, LSE2, FP16, JSCVT),
  which select `fwprep`'s code rewrites (`Options` in `tools/fwprep/cache.go`: `Ldar`,
  `NoPauth`, `NoLse`, `NoLse2`, `SoftPacga`). Needed where `fwprep` does not run on the processor
  that will run the guest, as with an emulated CPU;
- **links**: which host links exist and where each one listens.

## Support tiers

What each tier is held to. The per-substrate test runs that tiers 2 and 3 rest on are step 7
of the order of work below; until they exist, only tier 1 is enforced.

| Tier | Target | Meaning |
| --- | --- | --- |
| 1 | Android | Tested in CI and on devices. A regression blocks a merge. |
| 2 | Native arm64 Linux (`IDROID_TARGET=local`) | Tested in CI. The reference substrate: a microVM and unkernel are both "a Linux", so a contract test that passes here is the baseline for them. |
| 3 | macOS, web | Experimental, with a named community owner. A regression does not block a merge. |

## Order of work

Each step stands alone and is useful without the next.

1. **Contracts written down** (this document and `docs/contracts/`). No code moves.
2. **Number registry**: one file that allocates magics, GPU link operations and sensor
   numbers, with ranges reserved for forks ([links.md](contracts/links.md), L11). First,
   because `main` and a fork have already given the same numbers different meanings. Done:
   [contracts/numbers.toml](contracts/numbers.toml), checked in CI.
3. **Link handshake**: version and capability words on every link, and one `--link`
   argument in place of one argument per socket.
4. **GPU seams** ([gpu.md](contracts/gpu.md)): the presenter interface in
   `gpu/host/display_out.hpp` freed of Android types; the patch series able to carry more
   than one reims-vgpu platform; the GPU link over a stream with memory named by address.
5. **Platform interface inside `ikernel`**, starting with trap entry and guest memory
   access, then wait/wake and the arena ([platform.md](contracts/platform.md)).
6. **Target profile**, above.
7. **Conformance tests**: `tests/abi` and `scripts/test-guest.sh` run per substrate; a
   reference host checks any backend against the link contract.
8. **Directory moves** (`kernel/core`, `kernel/dev`, `kernel/platform`; `app/` to
   `hosts/android/`). Mechanical, and it conflicts with every open pull request, so it is
   done last and in a quiet window.

## What is not planned

- **A second `ikernel` for another operating system.** Whether `ikernel` can run without
  Linux is an open question, treated as an experiment behind the platform interface
  ([platform.md](contracts/platform.md), "Without Linux"). It is not a goal.
- **An in-process plugin ABI for hosts.** The process boundary is the plugin interface.
- **Abstraction ahead of a second implementation.** Each seam named here already has two
  or more: substrates (Android, Linux, krun, unkernel), hosts (the app, `panel.py`, a web
  page), translators (Vulkan, Metal, WebGPU).
