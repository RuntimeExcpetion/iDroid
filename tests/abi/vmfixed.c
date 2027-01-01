// SPDX-License-Identifier: GPL-3.0-or-later

// Fixed Mach mappings below the normal arm64 executable and in a known free slot.
// A POSIX hint, unlike a fixed request, can be satisfied somewhere else.
#include <TargetConditionals.h>
#include <errno.h>
#include <mach/mach.h>
#include <stdint.h>
#include <sys/mman.h>

#include "abi.h"

#if TARGET_OS_OSX
#include <mach/mach_vm.h>
#else
// mach_vm.h does not expose these interfaces in the iOS SDK.
extern kern_return_t mach_vm_map(vm_map_t, mach_vm_address_t*, mach_vm_size_t, mach_vm_offset_t,
                                 int, mem_entry_name_port_t, memory_object_offset_t, boolean_t,
                                 vm_prot_t, vm_prot_t, vm_inherit_t);
extern kern_return_t mach_vm_deallocate(vm_map_t, mach_vm_address_t, mach_vm_size_t);
#endif

static kern_return_t reserve(mach_vm_address_t* addr, int flags) {
  return mach_vm_map(mach_task_self(), addr, getpagesize(), 0, flags, MACH_PORT_NULL, 0, FALSE,
                     VM_PROT_NONE, VM_PROT_ALL, VM_INHERIT_COPY);
}

static void fixed(const char* key, uintptr_t addr, size_t size, int flags, off_t offset) {
  void* p = mmap((void*)addr, size, PROT_NONE, flags | MAP_ANON | MAP_FIXED, -1, offset);
  int error = p == MAP_FAILED ? errno : 0;
  REC(key, "errno=%d", error);
  if (p != MAP_FAILED) munmap(p, size);
}

int main(void) {
  const mach_vm_address_t low = 0x7ffe0000;
  const size_t size = getpagesize();
  mach_vm_address_t addr = low;
  kern_return_t kr = reserve(&addr, VM_FLAGS_FIXED);
  REC("low fixed", "kr=%d unchanged=%d", kr, addr == low);
  if (!kr) mach_vm_deallocate(mach_task_self(), addr, size);

  fixed("low MAP_FIXED", low, size, MAP_PRIVATE, 0);
  fixed("shared MAP_FIXED", low, size, MAP_SHARED, 0);
  fixed("missing sharing mode", low, size, 0, 0);
  fixed("fixed JIT", low, size, MAP_PRIVATE | MAP_JIT, 0);
  fixed("last page below 4 GiB", (1ULL << 32) - size, 1, MAP_PRIVATE, 0);
  fixed("unaligned address", low + 1, size, MAP_PRIVATE, 0);
  fixed("unaligned offset", low, size, MAP_PRIVATE, 1);
  fixed("negative offset", low, size, MAP_PRIVATE, -(off_t)size);
  fixed("empty mapping", low, 0, MAP_PRIVATE, 0);

  void* p = mmap((void*)(uintptr_t)low, size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
  REC("low hint", "mapped=%d at or above 4 GiB=%d", p != MAP_FAILED,
      p != MAP_FAILED && (uintptr_t)p >= (1ULL << 32));
  if (p != MAP_FAILED) munmap(p, size);

  // A hard-coded high address can land in the shared cache on another OS build.
  addr = 0;
  if (reserve(&addr, VM_FLAGS_ANYWHERE)) return 1;
  mach_vm_address_t slot = addr;
  REC("occupied fixed", "kr=%d", reserve(&addr, VM_FLAGS_FIXED));
  if (mach_vm_deallocate(mach_task_self(), slot, size)) return 1;
  addr = slot;
  kr = reserve(&addr, VM_FLAGS_FIXED);
  REC("free fixed", "kr=%d exact=%d", kr, addr == slot);
  if (!kr) mach_vm_deallocate(mach_task_self(), addr, size);
  ABI_END();
  return 0;
}
