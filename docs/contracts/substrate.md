# Contract: substrate (L0)

What `ikernel` requires of the system it runs on. A substrate is anything that meets this:
an Android kernel, a Linux distribution, Linux in a microVM, or Linux compiled to
WebAssembly with an arm64 emulator under it. Overview: [../layers.md](../layers.md).

`ikernel` is a static arm64 Linux program. It needs no Android API: the same sources build
against bionic and musl.

Clauses are numbered so that tests and pull requests can cite them.

## Today

### CPU

- **S1. Instruction set.** The substrate executes AArch64 user code (Armv8.0-A or later),
  natively or by emulation. iOS code is not translated at run time.
- **S2. Optional features are reported truthfully.** `ikernel` reads `AT_HWCAP` and
  `AT_HWCAP2` and builds the guest's commpage and `hw.optional` answers from them. A
  feature reported present must work; one reported absent must raise `SIGILL` if used.
  Features the firmware uses and a processor may lack:

  | Feature | Where absent |
  | --- | --- |
  | PAuth | `fwprep` rewrites authenticated branches and loads to plain forms (`Options.NoPauth`); `pacga` is computed in software ([../pacga.md](../pacga.md)) |
  | RCpc (`LDAPR`) | rewritten to `LDAR` (`Options.Ldar`) |
  | LSE | the cache's atomics become branches to LL/SC loops (`Options.NoLse`, `tools/fwprep/lse.go`); those of other code are trapped and done in software. Experimental: the app still refuses such a processor |
  | LSE2 | `Options.NoLse2` |
  | Others (JSCVT, FP16 and so on) | trapped and done in software by `kernel/isa_compat.cpp`, experimental |

- **S3. PAuth keys can be switched off.** Where the processor has PAuth,
  `prctl(PR_PAC_SET_ENABLED_KEYS)` must work, so that `arm64e` code's signed pointers behave
  as plain pointers. This is Linux 5.13, or an older kernel with it backported (Android's
  5.10 GKI). Without PAuth the floor is Linux 4.19.
- **S4. Top-byte-ignore** for data addresses, as arm64 Linux enables for user space.
- **S5. A counter readable from user space** (`CNTVCT_EL0`) that advances with
  `CLOCK_MONOTONIC`. Guest code reads it directly for its time base (`kernel/commpage.cpp`,
  `kernel/counter.cpp`). An emulator must supply it.

### Address space

- **S6. The guest's range is free.** `ikernel` maps the guest at the addresses the firmware
  expects (`kernel/vm.h`) from 4 GiB (`kGuestLo`) to 96 GiB, or 320 GiB for a Mac guest
  with fallbacks to 256 and 192 GiB (`guest_hi()`), with the shared cache at
  `0x180000000` and the commpages just below
  `0x1000000000`. The substrate must allow `MAP_FIXED` mappings throughout that range,
  so a 39-bit user address space or larger. On Mac guests the kernel also tries
  to reserve [1 GiB, 4 GiB) with `MAP_FIXED_NOREPLACE`. A collision disables
  this optional range. The syscall filter covers the whole reservation across
  fork and exec. Only a macOS executable linked with a smaller `__PAGEZERO`
  and a high image can use the part above its declared guard. Ordinary allocation
  searches still start at 4 GiB.
- **S7. Page size 4 KiB or 16 KiB.** Guest pages are 16 KiB. `ikernel` handles a host with
  4 KiB pages.

### Trapping system calls

- **S8. seccomp filters with `SECCOMP_RET_TRAP`**, installed with
  `SECCOMP_FILTER_FLAG_TSYNC` after `PR_SET_NO_NEW_PRIVS` (`install_seccomp`,
  `kernel/signals.cpp`). The filter traps every system call whose instruction pointer lies
  in the guest's range and allows the rest, so it needs `instruction_pointer` in
  `seccomp_data`.
- **S9. `SIGSYS` delivery with a full `ucontext`**: general registers, `pc`, `sp`, and the
  FP/SIMD state, readable and writable by the handler, on the thread that made the call.
- **S10. No outer filter that kills.** A container or sandbox around `ikernel` must not
  forbid seccomp itself. Docker needs `--security-opt seccomp=unconfined`. Android's app
  filter is accommodated where it delivers `SIGSYS` in place of `ENOSYS`
  (`kernel/pidfd.h`).

### Processes and memory

- **S11. `fork` with copy-on-write**, and threads. Each iOS process is a Linux process;
  each iOS thread a Linux thread. `vfork`-style creation (`CLONE_VM | CLONE_VFORK`) is used
  for spawns.
- **S12. Shared memory that survives `fork`** and can be mapped by unrelated processes of
  the same user: `memfd_create`, and `MAP_SHARED` mappings of files in the scratch
  directory. The kernel state shared across processes lives in one such arena.
- **S13. The root's file system supports shared writable `mmap` of regular files.** A 9p
  share does not (`shm_open` then `mmap` fails with `EINVAL` and `launchd` aborts); in a
  virtual machine the root must be a block device or a file system with the same
  guarantee.
- **S14. Futexes on shared mappings** (`FUTEX_WAIT`/`FUTEX_WAKE`, without the private
  flag), for waits across processes.
- **S15. Memory calls**: `MAP_FIXED`, `MAP_FIXED_NOREPLACE`, `MAP_NORESERVE`, `mremap`,
  `mprotect`, and `madvise` with `MADV_DONTNEED`, `MADV_FREE`, `MADV_REMOVE`,
  `MADV_WIPEONFORK`.
- **S16. `/proc/self` and `/proc/PID`** for the process's own maps, and those of its
  children; `process_vm_readv` between processes of the same user.
- **S17. Process control**: `PR_SET_CHILD_SUBREAPER`, `PR_SET_PDEATHSIG`, `tgkill`.

### Files, sockets, events

- **S18. A POSIX file system for the root and the Data volume**, with hard links,
  symbolic links, extended attributes, and `renameat2`. Case sensitivity is the
  substrate's; `--casefold-volume` asks for a case-insensitive Data volume.
- **S19. Unix sockets with `SCM_RIGHTS` and `SO_PEERCRED`**, including `SOCK_SEQPACKET`.
  Mach fileports and the host links depend on them.
- **S20. `epoll` and `eventfd`**, on which `kqueue` is built, and `inotify`.
- **S21. IPv4 and IPv6 sockets** as the guest's network. There is no virtual network
  device: the guest's sockets are the substrate's.

### Optional, with a fallback in `ikernel`

- **S22.** `pidfd_open` and `pidfd_getfd` (a Unix socket relay stands in), `openat2`,
  `copy_file_range`, `MADV_POPULATE_READ`. Their absence must be `ENOSYS` (or `SIGSYS`
  under Android's filter), never a kill.

### What the substrate does not provide

- **S23. No privilege.** `ikernel` runs as an ordinary user: no root, no capabilities, no
  kernel module, no `ptrace` of other users' processes.
- **S24. No device nodes.** Display, sound, input, sensors and the GPU reach the guest over
  host links (L3), never through the substrate's `/dev`.

## Known substrates

| Substrate | Notes |
| --- | --- |
| Android kernel, app process | The product. Android's app seccomp filter and SELinux apply; binaries run only from `lib/arm64/` (or `files/dev/` under `run-as`). |
| Android kernel, adb shell | Development boots (`IDROID_TARGET=shell`). |
| Native arm64 Linux | `IDROID_TARGET=local`. Linux 5.13 or later with PAuth, 4.19 without. |
| Docker on arm64 Linux or an Apple Silicon Mac | S10: `seccomp=unconfined`. |
| Linux in a microVM (libkrun on Apple's Hypervisor framework) | [carryseed](https://github.com/everettjf/carryseed). `ikernel` runs unchanged in the VM. S13 is met with the root on a disk image. Host links cross the boundary over vsock. |
| unkernel + kwemu (WebAssembly) | Experimental, branch `browser-unkernel`. Built against musl. S2 to S5 are the emulator's to meet; S13 needs the root as a block device. |

## Planned

- **A probe.** `spikes/p0probe.c` already checks the core of S8 to S14 on a new host.
  It becomes the conformance check for this contract: one clause, one check, a non-zero exit
  when a required clause fails.
- **Per-substrate runs** of `scripts/test-abi.sh` and `scripts/test-guest.sh`. A substrate
  is supported at a tier ([../layers.md](../layers.md)) only while both pass on it.
- **CPU features from the target profile** rather than from the machine `fwprep` runs on,
  for substrates where the two differ.
- **S25. Guest RAM the host can map**, for hardware rendering across a virtual machine
  boundary ([gpu.md](gpu.md), G12). The virtual machine monitor backs the guest's RAM with a
  shared memory object, the guest kernel provides huge pages, and `ikernel` can read a
  page's physical address (`/proc/self/pagemap`, which needs privilege inside the virtual
  machine, an exception to S23 there). carryseed patches libkrun for the first.
  Optional: without it the substrate is still valid, with copied frames only.
