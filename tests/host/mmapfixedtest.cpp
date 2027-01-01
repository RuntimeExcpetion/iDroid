// SPDX-License-Identifier: GPL-3.0-or-later

// A malformed fixed anonymous mmap must leave an existing guest page intact,
// including in the gap above a Mac executable's small __PAGEZERO.
#include "syscalls.h"

// Ask reserve_all for the optional Mac range in this test's empty root.
extern "C" bool __wrap__ZN6idroid8identity3macEv() { return true; }

int main() {
  start("mmapfixed");
  constexpr uint64_t low = 0x7ffe0000;
  constexpr int flags = darwin::MAP_FIXED_ | darwin::MAP_ANON_ | darwin::MAP_PRIVATE_;
  auto map = [](uint64_t at, int mode, int64_t offset) {
    return result(call(B_mmap, at, vm::kPage, 3 /* read/write */, mode, -1, offset));
  };
  expect("below the default guard", map(low, flags, 0), -darwin::ENOMEM_);
  expect("bad offset below the guard", map(low, flags, 1), -darwin::EINVAL_);

  vm::set_pagezero(0x10000);
  uint64_t at = low;
  if (vm::reserved_lo() == vm::kGuestLo) {
    puts("skip low mmap: host range unavailable, testing a high page");
    at = guest_pages(vm::kPage);
  }
  const auto mapped = map(at, flags, 0);
  expect("fixed anonymous page", mapped, at);
  if (mapped != static_cast<int64_t>(at)) return finish();
  auto* word = reinterpret_cast<volatile uint32_t*>(at);
  *word = 42;
  expect("unaligned offset", map(at, flags, 1), -darwin::EINVAL_);
  expect("negative offset", map(at, flags, -static_cast<int64_t>(vm::kPage)), -darwin::EINVAL_);
  expect("missing sharing mode", map(at, flags & ~darwin::MAP_PRIVATE_, 0), -darwin::EINVAL_);
  expect("fixed JIT", map(at, flags | darwin::MAP_JIT_, 0), -darwin::EINVAL_);
  expect("original page contents", *word, 42);
  return finish();
}
