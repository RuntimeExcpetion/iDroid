// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of software ARM64 instruction emulation in kernel/isa_compat.cpp
// outside FEAT_LRCPC2 (which rcpc2test covers separately):
// - HWCAP / HWCAP2 gating via -Wl,--wrap=getauxval
// - FJCVTZS (jscvt): exact/inexact, -0.0, NaN, +/-Inf, shift/range boundaries,
//   subnormal + FPCR.FZ, FPCR.AH/FIZ refusal, trapping exceptions, XZR, NZCV flags
// - FRINT{32,64}{Z,X} (frintts): float/double, Z/X, all 4 FPCR rounding modes,
//   limits, NaN/+/-Inf, FPSR Invalid/Inexact, upper-half zeroing, trapping exceptions
// - FEAT_SHA3 (EOR3, BCAX, RAX1, XAR) and FEAT_SHA512 (H, H2, SU0, SU1)
// - FEAT_DIT (MRS/MSR DIT, #imm, XZR) and FEAT_SB (SB)
// - PACGA (generic_pac): XZR, SP, determinism, modifier sensitivity, gating toggles
// - CNTFRQ_EL0 / CNTVCT_EL0 / CNTPCT_EL0 (including XZR and monotonicity)
// - LDAPR{B,H,W,X}: all widths, SP base, XZR, unaligned and out-of-guest refusal
// - LSE atomics (LD<op>, SWP, CAS, CASP): results, faults, and all forms against the
//   processor's own where it has them
//   scripts/test-host.sh
#include <asm/hwcap.h>
#include <asm/sigcontext.h>
#include <signal.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <ucontext.h>
#include <unistd.h>

#include <bit>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#include "../../kernel/isa_compat.h"
#include "../../kernel/loader.h"
#include "../../kernel/pacga.h"
#include "../../kernel/signals.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"

#ifndef HWCAP2_FRINT
#define HWCAP2_FRINT (1UL << 8)
#endif
#ifndef HWCAP_ATOMICS
#define HWCAP_ATOMICS (1UL << 8)
#endif
#ifndef HWCAP_JSCVT
#define HWCAP_JSCVT (1UL << 13)
#endif
#ifndef HWCAP_LRCPC
#define HWCAP_LRCPC (1UL << 15)
#endif
#ifndef HWCAP_SHA3
#define HWCAP_SHA3 (1UL << 17)
#endif
#ifndef HWCAP_SHA512
#define HWCAP_SHA512 (1UL << 21)
#endif
#ifndef HWCAP_DIT
#define HWCAP_DIT (1UL << 24)
#endif
#ifndef HWCAP_SB
#define HWCAP_SB (1UL << 29)
#endif
#ifndef HWCAP_PACG
#define HWCAP_PACG (1UL << 31)
#endif

static bool g_override_hwcap = false;
static unsigned long g_fake_hwcap = 0;
static unsigned long g_fake_hwcap2 = 0;

extern "C" unsigned long __real_getauxval(unsigned long type);
extern "C" unsigned long __wrap_getauxval(unsigned long type) {
  if (g_override_hwcap) {
    if (type == AT_HWCAP) return g_fake_hwcap;
    if (type == AT_HWCAP2) return g_fake_hwcap2;
  }
  return __real_getauxval(type);
}

namespace idroid {

uint32_t g_log_mask = 0;

void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}

[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}

namespace vm {
bool write_code(uint64_t, const void*, size_t, bool) { return false; }
}  // namespace vm

namespace loader {
static uint64_t last_pacga_site = 0;
static uint32_t last_pacga_insn = 0;
void patch_pacga(uint64_t site, uint32_t insn) {
  last_pacga_site = site;
  last_pacga_insn = insn;
}
bool is_pacga_branch(uint64_t, uint32_t) { return false; }
void corecrypto_trap(uint64_t) {}
}  // namespace loader

namespace trap {
bool copy_in(void* dst, uint64_t src, size_t n) {
  return vm::range_in_guest(src, n) &&
         idroid_guest_write(dst, reinterpret_cast<const void*>(src), n) == 0;
}
}  // namespace trap

}  // namespace idroid

using namespace idroid;

static int failures = 0;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

static void fault_handler(int sig, siginfo_t*, void* ctx) {
  auto* uc = static_cast<ucontext_t*>(ctx);
  const uint64_t pc = uc->uc_mcontext.pc;
  if ((sig == SIGSEGV || sig == SIGBUS) &&
      pc >= reinterpret_cast<uint64_t>(idroid_guest_word_fault_lo) &&
      pc < reinterpret_cast<uint64_t>(idroid_guest_word_fault_hi)) {
    uc->uc_mcontext.pc = reinterpret_cast<uint64_t>(idroid_guest_word_recover);
    return;
  }
  signal(sig, SIG_DFL);
}

static uint8_t* map_guest_region(size_t len) {
  for (uint64_t addr = 0x200000000ull; addr + len < vm::guest_hi(); addr += 0x1000000ull) {
    void* p = mmap(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p != MAP_FAILED) return static_cast<uint8_t*>(p);
  }
  fatal("could not map guest-range test pages");
}

static fpsimd_context* attach_fp(ucontext_t& uc) {
  memset(&uc, 0, sizeof uc);
  auto* fp = reinterpret_cast<fpsimd_context*>(uc.uc_mcontext.__reserved);
  fp->head.magic = FPSIMD_MAGIC;
  fp->head.size = sizeof(fpsimd_context);
  return fp;
}

static siginfo_t g_fault;  // what the last run_insn's memory operand did

static bool run_insn(uint32_t* slot, ucontext_t& uc, uint32_t insn) {
  *slot = insn;
  uc.uc_mcontext.pc = reinterpret_cast<uint64_t>(slot);
  g_fault = {};
  return isa_compat::emulate(&uc, &g_fault);
}

static void set_hwcaps(unsigned long hwcap, unsigned long hwcap2) {
  g_override_hwcap = true;
  g_fake_hwcap = hwcap;
  g_fake_hwcap2 = hwcap2;
  isa_compat::init();
}

static uint64_t d_bits(double v) {
  uint64_t b = 0;
  memcpy(&b, &v, sizeof b);
  return b;
}

static double bits_d(uint64_t b) {
  double v = 0;
  memcpy(&v, &b, sizeof v);
  return v;
}

static uint32_t f_bits(float v) {
  uint32_t b = 0;
  memcpy(&b, &v, sizeof b);
  return b;
}

static float bits_f(uint64_t b) {
  uint32_t u = static_cast<uint32_t>(b);
  float v = 0;
  memcpy(&v, &u, sizeof v);
  return v;
}

static constexpr uint32_t enc_fjcvtzs(unsigned rd, unsigned rn) {
  return 0x1e7e0000u | ((rn & 31u) << 5) | (rd & 31u);
}

static constexpr uint32_t enc_frintts(bool dbl, bool wide, bool exact, unsigned rd, unsigned rn) {
  return 0x1e284000u | (dbl ? (1u << 22) : 0u) | (wide ? (1u << 16) : 0u) |
         (exact ? (1u << 15) : 0u) | ((rn & 31u) << 5) | (rd & 31u);
}

static constexpr uint32_t enc_eor3(unsigned rd, unsigned rn, unsigned rm, unsigned ra) {
  return 0xce000000u | ((rm & 31u) << 16) | ((ra & 31u) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}

static constexpr uint32_t enc_bcax(unsigned rd, unsigned rn, unsigned rm, unsigned ra) {
  return 0xce200000u | ((rm & 31u) << 16) | ((ra & 31u) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}

static constexpr uint32_t enc_rax1(unsigned rd, unsigned rn, unsigned rm) {
  return 0xce608c00u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u);
}

static constexpr uint32_t enc_xar(unsigned rd, unsigned rn, unsigned rm, unsigned imm6) {
  return 0xce800000u | ((rm & 31u) << 16) | ((imm6 & 63u) << 10) | ((rn & 31u) << 5) | (rd & 31u);
}

static constexpr uint32_t enc_sha512h(unsigned rd, unsigned rn, unsigned rm) {
  return 0xce608000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u);
}

static constexpr uint32_t enc_sha512h2(unsigned rd, unsigned rn, unsigned rm) {
  return 0xce608400u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u);
}

static constexpr uint32_t enc_sha512su1(unsigned rd, unsigned rn, unsigned rm) {
  return 0xce608800u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u);
}

static constexpr uint32_t enc_sha512su0(unsigned rd, unsigned rn) {
  return 0xcec08000u | ((rn & 31u) << 5) | (rd & 31u);
}

static constexpr uint32_t enc_ldapr(unsigned size_shift, unsigned rn, unsigned rt) {
  return (size_shift << 30) | 0x38bfc000u | ((rn & 31u) << 5) | (rt & 31u);
}

static constexpr uint32_t enc_pacga(unsigned rd, unsigned rn, unsigned rm) {
  return 0x9ac03000u | ((rm & 31u) << 16) | ((rn & 31u) << 5) | (rd & 31u);
}

static void test_hwcap_gating(uint32_t* slot) {
  ucontext_t uc{};
  attach_fp(uc);

  // Enable all hardware features -> software emulation stays off.
  set_hwcaps(HWCAP_JSCVT | HWCAP_PACG | HWCAP_LRCPC | HWCAP_SHA3 | HWCAP_SHA512 | HWCAP_DIT | HWCAP_SB,
             HWCAP2_FRINT);
  check(!isa_compat::emulates_generic_pac(), "hwcap: PACG present disables emulates_generic_pac");
  check(!run_insn(slot, uc, enc_fjcvtzs(0, 0)), "hwcap: JSCVT present refuses emulation");
  check(!run_insn(slot, uc, enc_frintts(true, false, false, 0, 0)), "hwcap: FRINT present refuses emulation");
  check(!run_insn(slot, uc, enc_eor3(0, 1, 2, 3)), "hwcap: SHA3 present refuses emulation");
  check(!run_insn(slot, uc, enc_sha512su0(0, 1)), "hwcap: SHA512 present refuses emulation");
  check(!run_insn(slot, uc, 0xd53b42a0u), "hwcap: DIT present refuses MRS DIT");
  check(!run_insn(slot, uc, 0xd50330ffu), "hwcap: SB present refuses SB");
  check(!run_insn(slot, uc, enc_pacga(0, 1, 2)), "hwcap: PACG present refuses PACGA");

  // Disable all optional features -> software emulation turns on.
  set_hwcaps(0, 0);
  check(isa_compat::emulates_generic_pac(), "hwcap: PACG absent enables emulates_generic_pac");
}

static void test_jscvt(uint32_t* slot) {
  constexpr uint64_t kZ = 1ull << 30;
  constexpr uint32_t kInvalid = 1u, kInexact = 1u << 4, kInputDenormal = 1u << 7;
  auto run = [&](uint64_t input, uint32_t fpcr, uint32_t* out_res, uint32_t* out_fpsr,
                 uint64_t* out_pstate, unsigned rd = 3) -> bool {
    ucontext_t uc{};
    auto* fp = attach_fp(uc);
    fp->vregs[2] = input;
    fp->fpcr = fpcr;
    uc.uc_mcontext.pstate = 0xf0000000ull;  // All NZCV set to verify clearing.
    uc.uc_mcontext.regs[3] = 0xdeadbeefdeadbeefull;
    const uint64_t pc0 = reinterpret_cast<uint64_t>(slot);
    if (!run_insn(slot, uc, enc_fjcvtzs(rd, 2))) return false;
    *out_res = static_cast<uint32_t>(uc.uc_mcontext.regs[rd == 31 ? 3 : rd]);
    *out_fpsr = fp->fpsr;
    *out_pstate = uc.uc_mcontext.pstate;
    return uc.uc_mcontext.pc == pc0 + 4 && (rd == 31 || (uc.uc_mcontext.regs[rd] >> 32) == 0);
  };

  uint32_t r = 0, fpsr = 0;
  uint64_t pstate = 0;
  check(run(d_bits(0.0), 0, &r, &fpsr, &pstate) && r == 0 && fpsr == 0 && pstate == kZ, "jscvt: +0.0 exact");
  check(run(d_bits(-0.0), 0, &r, &fpsr, &pstate) && r == 0 && fpsr == 0 && pstate == 0, "jscvt: -0.0 inexact (Z=0)");
  check(run(d_bits(42.0), 0, &r, &fpsr, &pstate) && r == 42 && fpsr == 0 && pstate == kZ, "jscvt: 42.0 exact");
  check(run(d_bits(-42.0), 0, &r, &fpsr, &pstate) && r == static_cast<uint32_t>(-42) && fpsr == 0 && pstate == kZ,
        "jscvt: -42.0 exact");
  check(run(d_bits(3.75), 0, &r, &fpsr, &pstate) && r == 3 && fpsr == kInexact && pstate == 0, "jscvt: 3.75 trunc");
  check(run(d_bits(-3.75), 0, &r, &fpsr, &pstate) && r == static_cast<uint32_t>(-3) && fpsr == kInexact && pstate == 0,
        "jscvt: -3.75 trunc");
  check(run(d_bits(0.5), 0, &r, &fpsr, &pstate) && r == 0 && fpsr == kInexact && pstate == 0, "jscvt: 0.5 inexact");
  check(run(d_bits(2147483647.0), 0, &r, &fpsr, &pstate) && r == 0x7fffffffu && fpsr == 0 && pstate == kZ,
        "jscvt: INT32_MAX exact");
  check(run(d_bits(-2147483648.0), 0, &r, &fpsr, &pstate) && r == 0x80000000u && fpsr == 0 && pstate == kZ,
        "jscvt: INT32_MIN exact");
  check(run(d_bits(2147483648.0), 0, &r, &fpsr, &pstate) && r == 0x80000000u && fpsr == kInvalid && pstate == 0,
        "jscvt: 2^31 invalid overflow");
  check(run(d_bits(-2147483649.0), 0, &r, &fpsr, &pstate) && r == 0x7fffffffu && fpsr == kInvalid && pstate == 0,
        "jscvt: -2^31-1 wraps modulo 2^32 with invalid");
  check(run(d_bits(4294967296.0), 0, &r, &fpsr, &pstate) && r == 0 && fpsr == kInvalid && pstate == 0,
        "jscvt: 2^32 wraps to 0 with invalid");
  check(run(0x7ff8000000000001ull, 0, &r, &fpsr, &pstate) && r == 0 && fpsr == kInvalid && pstate == 0,
        "jscvt: NaN invalid");
  check(run(0x7ff0000000000000ull, 0, &r, &fpsr, &pstate) && r == 0 && fpsr == kInvalid && pstate == 0,
        "jscvt: +Inf invalid");
  check(run(0xfff0000000000000ull, 0, &r, &fpsr, &pstate) && r == 0 && fpsr == kInvalid && pstate == 0,
        "jscvt: -Inf invalid");
  check(run(1ull, 1u << 24, &r, &fpsr, &pstate) && r == 0 && fpsr == kInputDenormal && pstate == 0,
        "jscvt: subnormal sets IDC when FPCR.FZ=1");
  check(run(1ull, 0, &r, &fpsr, &pstate) && r == 0 && fpsr == kInexact && pstate == 0,
        "jscvt: subnormal sets IXC when FPCR.FZ=0");
  check(run(d_bits(7.0), 0, &r, &fpsr, &pstate, 31) && r == 0xdeadbeefu && pstate == kZ,
        "jscvt: WZR leaves GPR untouched");
  check(!run(d_bits(1.0), 1u, &r, &fpsr, &pstate), "jscvt: rejects alternate FP mode FPCR[1:0]");
  check(!run(d_bits(1.5), 1u << 12, &r, &fpsr, &pstate), "jscvt: rejects trapping inexact exception");
  check(!run(0x7ff0000000000000ull, 1u << 8, &r, &fpsr, &pstate), "jscvt: rejects trapping invalid exception");
}

static void test_frintts(uint32_t* slot) {
  constexpr uint32_t kInvalid = 1u, kInexact = 1u << 4;
  auto run_d = [&](bool wide, bool exact, double in, uint32_t fpcr, double* out, uint32_t* fpsr,
                   uint64_t* raw_out = nullptr) -> bool {
    ucontext_t uc{};
    auto* fp = attach_fp(uc);
    fp->vregs[1] = d_bits(in);
    fp->vregs[0] = ~static_cast<__uint128_t>(0);
    fp->fpcr = fpcr;
    const uint64_t pc0 = reinterpret_cast<uint64_t>(slot);
    if (!run_insn(slot, uc, enc_frintts(true, wide, exact, 0, 1))) return false;
    const uint64_t bits = static_cast<uint64_t>(fp->vregs[0]);
    *out = bits_d(bits);
    *fpsr = fp->fpsr;
    if (raw_out) *raw_out = bits;
    return uc.uc_mcontext.pc == pc0 + 4 && static_cast<uint64_t>(fp->vregs[0] >> 64) == 0;
  };
  auto run_f = [&](bool wide, bool exact, float in, uint32_t fpcr, float* out, uint32_t* fpsr) -> bool {
    ucontext_t uc{};
    auto* fp = attach_fp(uc);
    fp->vregs[1] = f_bits(in);
    fp->vregs[0] = ~static_cast<__uint128_t>(0);
    fp->fpcr = fpcr;
    const uint64_t pc0 = reinterpret_cast<uint64_t>(slot);
    if (!run_insn(slot, uc, enc_frintts(false, wide, exact, 0, 1))) return false;
    *out = bits_f(static_cast<uint64_t>(fp->vregs[0]));
    *fpsr = fp->fpsr;
    return uc.uc_mcontext.pc == pc0 + 4 && (fp->vregs[0] >> 32) == 0;
  };

  double d = 0;
  float f = 0;
  uint32_t fpsr = 0;
  check(run_d(false, false, 3.7, 0, &d, &fpsr) && d == 3.0 && fpsr == kInexact, "frint32z: 3.7 -> 3.0");
  check(run_d(false, false, -3.7, 0, &d, &fpsr) && d == -3.0 && fpsr == kInexact, "frint32z: -3.7 -> -3.0");
  check(run_d(false, false, 5.0, 0, &d, &fpsr) && d == 5.0 && fpsr == 0, "frint32z: 5.0 exact");
  check(run_d(false, true, 2.5, 0u << 22, &d, &fpsr) && d == 2.0 && fpsr == kInexact, "frint32x: RN 2.5 -> 2.0");
  check(run_d(false, true, 2.2, 1u << 22, &d, &fpsr) && d == 3.0 && fpsr == kInexact, "frint32x: RP 2.2 -> 3.0");
  check(run_d(false, true, 2.8, 2u << 22, &d, &fpsr) && d == 2.0 && fpsr == kInexact, "frint32x: RM 2.8 -> 2.0");
  check(run_d(false, true, -2.8, 3u << 22, &d, &fpsr) && d == -2.0 && fpsr == kInexact, "frint32x: RZ -2.8 -> -2.0");
  check(run_d(false, false, 0x1p31, 0, &d, &fpsr) && d == -0x1p31 && fpsr == kInvalid, "frint32z: +2^31 -> -2^31 invalid");
  check(run_d(false, false, -0x1p31, 0, &d, &fpsr) && d == -0x1p31 && fpsr == 0, "frint32z: -2^31 exact");
  check(run_d(true, false, 0x1p63, 0, &d, &fpsr) && d == -0x1p63 && fpsr == kInvalid, "frint64z: +2^63 -> -2^63 invalid");
  check(run_d(true, false, -0x1p63, 0, &d, &fpsr) && d == -0x1p63 && fpsr == 0, "frint64z: -2^63 exact");
  check(run_d(true, true, bits_d(0x7ff8000000000001ull), 0, &d, &fpsr) && d == -0x1p63 && fpsr == kInvalid,
        "frint64x: NaN -> -2^63 invalid");
  check(run_f(false, false, 12.75f, 0, &f, &fpsr) && f == 12.0f && fpsr == kInexact, "frint32z.s: 12.75 -> 12.0");
  check(run_f(true, true, -4.25f, 2u << 22, &f, &fpsr) && f == -5.0f && fpsr == kInexact, "frint64x.s: RM -4.25 -> -5.0");
  check(!run_d(false, false, 1.5, 1u << 12, &d, &fpsr), "frint32z: rejects trapping inexact");
  check(!run_d(false, false, 0x1p31, 1u << 8, &d, &fpsr), "frint32z: rejects trapping invalid");
  check(!run_d(false, false, 1.0, 2u, &d, &fpsr), "frint32z: rejects alternate FP mode FPCR[1:0]");
}

static void test_sha3_and_sha512(uint32_t* slot) {
  auto v128 = [](uint64_t lo, uint64_t hi) -> __uint128_t {
    return static_cast<__uint128_t>(lo) | (static_cast<__uint128_t>(hi) << 64);
  };
  const uint64_t a0 = 0x0123456789abcdefull, a1 = 0xfedcba9876543210ull;
  const uint64_t b0 = 0x1122334455667788ull, b1 = 0x99aabbccddeeff00ull;
  const uint64_t c0 = 0xa5a5a5a55a5a5a5aull, c1 = 0x0f0f0f0ff0f0f0f0ull;

  // EOR3
  {
    ucontext_t uc{};
    auto* fp = attach_fp(uc);
    fp->vregs[1] = v128(a0, a1);
    fp->vregs[2] = v128(b0, b1);
    fp->vregs[3] = v128(c0, c1);
    check(run_insn(slot, uc, enc_eor3(4, 1, 2, 3)) &&
              fp->vregs[4] == v128(a0 ^ b0 ^ c0, a1 ^ b1 ^ c1),
          "sha3: EOR3");
  }
  // BCAX
  {
    ucontext_t uc{};
    auto* fp = attach_fp(uc);
    fp->vregs[1] = v128(a0, a1);
    fp->vregs[2] = v128(b0, b1);
    fp->vregs[3] = v128(c0, c1);
    check(run_insn(slot, uc, enc_bcax(4, 1, 2, 3)) &&
              fp->vregs[4] == v128(a0 ^ (b0 & ~c0), a1 ^ (b1 & ~c1)),
          "sha3: BCAX");
  }
  // RAX1
  {
    ucontext_t uc{};
    auto* fp = attach_fp(uc);
    fp->vregs[1] = v128(a0, a1);
    fp->vregs[2] = v128(b0, b1);
    check(run_insn(slot, uc, enc_rax1(4, 1, 2)) &&
              fp->vregs[4] == v128(a0 ^ std::rotl(b0, 1), a1 ^ std::rotl(b1, 1)),
          "sha3: RAX1");
  }
  // XAR for multiple imm6 values
  for (unsigned imm6 : {0u, 1u, 31u, 63u}) {
    ucontext_t uc{};
    auto* fp = attach_fp(uc);
    fp->vregs[1] = v128(a0, a1);
    fp->vregs[2] = v128(b0, b1);
    char msg[48];
    snprintf(msg, sizeof msg, "sha3: XAR imm6=%u", imm6);
    check(run_insn(slot, uc, enc_xar(4, 1, 2, imm6)) &&
              fp->vregs[4] == v128(std::rotr(a0 ^ b0, static_cast<int>(imm6)),
                                   std::rotr(a1 ^ b1, static_cast<int>(imm6))),
          msg);
  }

  auto s1 = [](uint64_t v) { return std::rotr(v, 14) ^ std::rotr(v, 18) ^ std::rotr(v, 41); };
  auto s0 = [](uint64_t v) { return std::rotr(v, 28) ^ std::rotr(v, 34) ^ std::rotr(v, 39); };
  // SHA512SU0
  {
    ucontext_t uc{};
    auto* fp = attach_fp(uc);
    fp->vregs[4] = v128(c0, c1);
    fp->vregs[1] = v128(a0, a1);
    const uint64_t e0 = c0 + (std::rotr(c1, 1) ^ std::rotr(c1, 8) ^ (c1 >> 7));
    const uint64_t e1 = c1 + (std::rotr(a0, 1) ^ std::rotr(a0, 8) ^ (a0 >> 7));
    check(run_insn(slot, uc, enc_sha512su0(4, 1)) && fp->vregs[4] == v128(e0, e1), "sha512: SHA512SU0");
  }
  // SHA512H
  {
    ucontext_t uc{};
    auto* fp = attach_fp(uc);
    fp->vregs[4] = v128(c0, c1);
    fp->vregs[1] = v128(a0, a1);
    fp->vregs[2] = v128(b0, b1);
    const uint64_t e1 = ((b1 & a0) ^ (~b1 & a1)) + s1(b1) + c1;
    const uint64_t tmp = e1 + b0;
    const uint64_t e0 = ((tmp & b1) ^ (~tmp & a0)) + s1(tmp) + c0;
    check(run_insn(slot, uc, enc_sha512h(4, 1, 2)) && fp->vregs[4] == v128(e0, e1), "sha512: SHA512H");
  }
  // SHA512H2
  {
    ucontext_t uc{};
    auto* fp = attach_fp(uc);
    fp->vregs[4] = v128(c0, c1);
    fp->vregs[1] = v128(a0, a1);
    fp->vregs[2] = v128(b0, b1);
    const uint64_t e1 = ((a0 & b1) ^ (a0 & b0) ^ (b1 & b0)) + s0(b0) + c1;
    const uint64_t e0 = ((e1 & b0) ^ (e1 & b1) ^ (b1 & b0)) + s0(e1) + c0;
    check(run_insn(slot, uc, enc_sha512h2(4, 1, 2)) && fp->vregs[4] == v128(e0, e1), "sha512: SHA512H2");
  }
  // SHA512SU1
  {
    ucontext_t uc{};
    auto* fp = attach_fp(uc);
    fp->vregs[4] = v128(c0, c1);
    fp->vregs[1] = v128(a0, a1);
    fp->vregs[2] = v128(b0, b1);
    const uint64_t e1 = c1 + (std::rotr(a1, 19) ^ std::rotr(a1, 61) ^ (a1 >> 6)) + b1;
    const uint64_t e0 = c0 + (std::rotr(a0, 19) ^ std::rotr(a0, 61) ^ (a0 >> 6)) + b0;
    check(run_insn(slot, uc, enc_sha512su1(4, 1, 2)) && fp->vregs[4] == v128(e0, e1), "sha512: SHA512SU1");
  }
}

static void test_dit_sb_and_counters(uint32_t* slot) {
  ucontext_t uc{};
  attach_fp(uc);
  uc.uc_mcontext.regs[5] = 0x123456789abcdef0ull;
  check(run_insn(slot, uc, 0xd53b42a5u) && uc.uc_mcontext.regs[5] == 0, "dit: MRS x5, DIT reads 0");
  check(run_insn(slot, uc, 0xd53b42bfu), "dit: MRS xzr, DIT succeeds");
  check(run_insn(slot, uc, 0xd51b42a5u), "dit: MSR DIT, x5 succeeds");
  check(run_insn(slot, uc, 0xd503415fu), "dit: MSR DIT, #1 succeeds");
  const uint64_t sb_pc0 = reinterpret_cast<uint64_t>(slot);
  check(run_insn(slot, uc, 0xd50330ffu) && uc.uc_mcontext.pc == sb_pc0 + 4, "sb: SB advances PC");

  uint64_t host_freq = 0;
  asm volatile("mrs %0, cntfrq_el0" : "=r"(host_freq));
  check(run_insn(slot, uc, 0xd53be007u) && uc.uc_mcontext.regs[7] == host_freq, "cnt: CNTFRQ_EL0 matches host");
  check(run_insn(slot, uc, 0xd53be048u), "cnt: CNTVCT_EL0 first read");
  const uint64_t t0 = uc.uc_mcontext.regs[8];
  check(run_insn(slot, uc, 0xd53be029u), "cnt: CNTPCT_EL0 second read");
  const uint64_t t1 = uc.uc_mcontext.regs[9];
  check(t1 >= t0, "cnt: CNTPCT_EL0 monotonic relative to CNTVCT_EL0");
  check(run_insn(slot, uc, 0xd53be05fu), "cnt: CNTVCT_EL0 into XZR succeeds");
}

static void test_pacga(uint32_t* slot) {
  isa_compat::set_pacga_stubs(false);
  ucontext_t uc{};
  attach_fp(uc);
  uc.uc_mcontext.regs[1] = 0x1000200030004000ull;
  uc.uc_mcontext.regs[2] = 0x55aa55aa55aa55aaull;
  uc.uc_mcontext.sp = 0x7fff00001000ull;
  loader::last_pacga_site = 0;
  check(run_insn(slot, uc, enc_pacga(3, 1, 2)), "pacga: emulates register operands");
  const uint64_t code1 = uc.uc_mcontext.regs[3];
  check((code1 & 0xffffffffull) == 0, "pacga: low 32 bits are zero");
  check(code1 == pacga::code(isa_compat::generic_key(), uc.uc_mcontext.regs[1], uc.uc_mcontext.regs[2]),
        "pacga: matches pacga::code with generic_key");
  check(loader::last_pacga_site == 0, "pacga: set_pacga_stubs(false) skips patching");

  uc.uc_mcontext.regs[2] ^= 1ull;
  check(run_insn(slot, uc, enc_pacga(4, 1, 2)) && uc.uc_mcontext.regs[4] != code1, "pacga: modifier changes code");
  check(run_insn(slot, uc, enc_pacga(5, 31, 31)) &&
            uc.uc_mcontext.regs[5] == pacga::code(isa_compat::generic_key(), 0, uc.uc_mcontext.sp),
        "pacga: Xn=XZR uses 0 and Xm=31 uses SP");
  uc.uc_mcontext.regs[6] = 0xabcdefull;
  check(run_insn(slot, uc, enc_pacga(31, 1, 2)), "pacga: Xd=XZR succeeds");

  isa_compat::set_pacga_stubs(true);
  check(isa_compat::pacga_stubs(), "pacga: pacga_stubs true when enabled");
  set_hwcaps(HWCAP_PACG, 0);
  isa_compat::set_soft_pacga(false);
  check(!isa_compat::emulates_generic_pac() && !isa_compat::pacga_stubs(),
        "pacga: pacga_stubs false when PACG present and soft_pacga off");
  isa_compat::set_soft_pacga(true);
  check(isa_compat::pacga_stubs(), "pacga: set_soft_pacga(true) enables pacga_stubs");
  isa_compat::set_pacga_stubs(false);
  check(!isa_compat::pacga_stubs(), "pacga: pacga_stubs false when stubs disabled");
  set_hwcaps(0, 0);
  isa_compat::set_soft_pacga(false);
}

static void test_ldapr(uint32_t* slot, uint8_t* guest) {
  constexpr uint64_t kVal = 0x1122334455667788ull;
  memcpy(guest, &kVal, sizeof kVal);

  ucontext_t uc{};
  attach_fp(uc);
  uc.uc_mcontext.regs[10] = reinterpret_cast<uint64_t>(guest);
  uc.uc_mcontext.regs[11] = ~0ull;
  check(run_insn(slot, uc, enc_ldapr(0, 10, 11)) && uc.uc_mcontext.regs[11] == 0x88ull, "ldapr: LDAPRB");
  check(run_insn(slot, uc, enc_ldapr(1, 10, 11)) && uc.uc_mcontext.regs[11] == 0x7788ull, "ldapr: LDAPRH");
  check(run_insn(slot, uc, enc_ldapr(2, 10, 11)) && uc.uc_mcontext.regs[11] == 0x55667788ull, "ldapr: LDAPRW");
  check(run_insn(slot, uc, enc_ldapr(3, 10, 11)) && uc.uc_mcontext.regs[11] == kVal, "ldapr: LDAPRX");

  // SP base
  uc.uc_mcontext.sp = reinterpret_cast<uint64_t>(guest);
  uc.uc_mcontext.regs[12] = 0;
  check(run_insn(slot, uc, enc_ldapr(3, 31, 12)) && uc.uc_mcontext.regs[12] == kVal, "ldapr: SP base");

  // Unaligned H/W/X rejected
  uc.uc_mcontext.regs[10] = reinterpret_cast<uint64_t>(guest) + 1;
  check(!run_insn(slot, uc, enc_ldapr(1, 10, 11)), "ldapr: unaligned LDAPRH rejected");
  check(!run_insn(slot, uc, enc_ldapr(2, 10, 11)), "ldapr: unaligned LDAPRW rejected");
  check(!run_insn(slot, uc, enc_ldapr(3, 10, 11)), "ldapr: unaligned LDAPRX rejected");

  // Out-of-guest address rejected
  uc.uc_mcontext.regs[10] = 0x1000ull;
  check(!run_insn(slot, uc, enc_ldapr(3, 10, 11)), "ldapr: out-of-guest rejected");
}

// The atomic at slot with x1 the address, x2 and x3 the operand and x4 and x5 the other register,
// by the processor.
static void run_natively(uint32_t* slot, uint32_t insn, uint64_t regs[6]) {
  slot[0] = insn;
  slot[1] = 0xd65f03c0u;  // ret
  __builtin___clear_cache(reinterpret_cast<char*>(slot), reinterpret_cast<char*>(slot + 2));
  register uint64_t x1 asm("x1") = regs[1];
  register uint64_t x2 asm("x2") = regs[2];
  register uint64_t x3 asm("x3") = regs[3];
  register uint64_t x4 asm("x4") = regs[4];
  register uint64_t x5 asm("x5") = regs[5];
  asm volatile("blr %5" : "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5) : "r"(slot) : "x30", "memory", "cc");
  regs[1] = x1, regs[2] = x2, regs[3] = x3, regs[4] = x4, regs[5] = x5;
}

static void test_lse(uint32_t* slot, uint8_t* guest) {
  auto* mem = reinterpret_cast<uint64_t*>(guest);
  const uint64_t at = reinterpret_cast<uint64_t>(guest);
  ucontext_t uc{};
  auto& r = uc.uc_mcontext.regs;
  const auto rmw = [](unsigned size, unsigned op, unsigned rs, unsigned rn, unsigned rt) {
    return size << 30 | 0x38200000u | rs << 16 | op << 12 | rn << 5 | rt;
  };
  const auto cas = [](unsigned size, unsigned rs, unsigned rn, unsigned rt) {
    return size << 30 | 0x08a07c00u | rs << 16 | rn << 5 | rt;
  };
  const auto casp = [](unsigned size, unsigned rs, unsigned rn, unsigned rt) {
    return size << 30 | 0x08207c00u | rs << 16 | rn << 5 | rt;
  };

  set_hwcaps(HWCAP_ATOMICS, 0);
  r[1] = at;
  check(!run_insn(slot, uc, rmw(3, 0, 2, 1, 4)) && !g_fault.si_signo, "lse: a processor that has it refuses emulation");
  set_hwcaps(0, 0);

  // The results, and what is left alone.
  mem[0] = 0xffffffffffffff01ull, mem[1] = 7;
  r[2] = 0x1ff, r[4] = ~0ull;
  check(run_insn(slot, uc, rmw(0, 0, 2, 1, 4)) && r[4] == 1 && mem[0] == 0xffffffffffffff00ull && r[2] == 0x1ff,
        "lse: LDADDB wraps in its byte");
  check(run_insn(slot, uc, rmw(3, 8, 31, 1, 31)) && mem[0] == 0 && uc.uc_mcontext.pc == reinterpret_cast<uint64_t>(slot) + 4,
        "lse: SWP with XZR both ways");
  mem[0] = 0x80;
  r[2] = 1;
  check(run_insn(slot, uc, rmw(0, 4, 2, 1, 4)) && mem[0] == 1 && r[4] == 0x80, "lse: LDSMAXB is signed");
  mem[0] = 0x80;
  check(run_insn(slot, uc, rmw(0, 6, 2, 1, 4)) && mem[0] == 0x80, "lse: LDUMAXB is not");
  mem[0] = 5;
  r[2] = 6, r[4] = 9;
  check(run_insn(slot, uc, cas(2, 2, 1, 4)) && mem[0] == 5 && r[2] == 5 && r[4] == 9, "lse: CAS that differs");
  check(run_insn(slot, uc, cas(2, 2, 1, 4)) && mem[0] == 9 && r[2] == 5, "lse: CAS that agrees");
  r[2] = 9, r[3] = 8, r[4] = 1, r[5] = 2;
  check(run_insn(slot, uc, casp(1, 2, 1, 4)) && mem[0] == 9 && mem[1] == 7 && r[2] == 9 && r[3] == 7, "lse: CASP that differs");
  check(run_insn(slot, uc, casp(1, 2, 1, 4)) && mem[0] == 1 && mem[1] == 2 && r[3] == 7, "lse: CASP that agrees");
  uc.uc_mcontext.sp = at;
  r[1] = at | 0x5a00000000000000ull, r[2] = 1;
  check(run_insn(slot, uc, rmw(3, 0, 2, 31, 4)) && r[4] == 1 && mem[0] == 2, "lse: SP as the address");
  check(run_insn(slot, uc, rmw(3, 0, 2, 1, 4)) && r[4] == 2 && mem[0] == 3, "lse: an address with a tag");

  // Memory that is not there, or not aligned.
  const uint64_t pc = reinterpret_cast<uint64_t>(slot);
  const auto refused = [&](uint32_t insn, int sig, uint64_t addr) {
    r[2] = 0x1234;
    return !run_insn(slot, uc, insn) && g_fault.si_signo == sig && reinterpret_cast<uint64_t>(g_fault.si_addr) == addr &&
           uc.uc_mcontext.pc == pc && r[2] == 0x1234;
  };
  r[1] = at + 4;
  check(refused(rmw(3, 0, 2, 1, 4), SIGBUS, at + 4), "lse: not aligned");
  r[1] = at + 8;
  check(refused(casp(1, 2, 1, 4), SIGBUS, at + 8), "lse: a pair not aligned");
  r[1] = 0x10;
  check(refused(cas(3, 2, 1, 4), SIGSEGV, 0x10), "lse: outside the guest");
  const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  uint8_t* none = map_guest_region(2 * page);
  check(mprotect(none, page, PROT_READ) == 0 && munmap(none + page, page) == 0, "lse: a page to read and none behind it");
  for (uint64_t a : {reinterpret_cast<uint64_t>(none), reinterpret_cast<uint64_t>(none) + page}) {
    r[1] = a;
    check(refused(rmw(2, 8, 2, 1, 4), SIGSEGV, a), "lse: SWP of memory it cannot write");
    check(refused(casp(0, 2, 1, 4), SIGSEGV, a), "lse: CASP of memory it cannot write");
  }
  munmap(none, page);

  if (!(__real_getauxval(AT_HWCAP) & HWCAP_ATOMICS)) {
    printf("this processor has no LSE to hold the software against\n");
    return;
  }
  auto* code = static_cast<uint32_t*>(
      mmap(nullptr, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (code == MAP_FAILED) {
    printf("no memory for code to hold the software against the processor's\n");
    return;
  }
  static const uint64_t kValues[] = {0, 1, 0x7f, 0x80, 0xff, 0x7fff, 0x8000, 0x7fffffff, 0x80000000, 0xffffffff,
                                     0x7fffffffffffffff, 0x8000000000000000, ~0ull, 0x0123456789abcdef};
  int wrong = 0, runs = 0;
  const auto both = [&](uint32_t insn, uint64_t m0, uint64_t m1, uint64_t s0, uint64_t s1) {
    uint64_t hw[6] = {0, at, s0, s1, 0x1111111122222222, 0x3333333344444444};
    memcpy(&r[0], hw, sizeof hw);
    mem[0] = m0, mem[1] = m1;
    run_natively(code, insn, hw);
    const uint64_t left[2] = {mem[0], mem[1]};
    mem[0] = m0, mem[1] = m1;
    const bool ok = run_insn(slot, uc, insn) && !memcmp(&r[1], &hw[1], 5 * sizeof hw[0]) && mem[0] == left[0] && mem[1] == left[1];
    ++runs;
    if (!ok && ++wrong < 10) fprintf(stderr, "%08x of %#llx with %#llx differs\n", insn, (unsigned long long)m0, (unsigned long long)s0);
  };
  for (unsigned order = 0; order < 4; ++order)
    for (uint64_t m0 : kValues)
      for (uint64_t s0 : kValues) {
        for (unsigned size = 0; size < 4; ++size) {
          for (unsigned op = 0; op <= 8; ++op) both(rmw(size, op, 2, 1, 4) | order << 22, m0, 7, s0, 9);
          both(cas(size, 2, 1, 4) | (order & 1) << 22 | (order >> 1) << 15, m0, 7, s0, 9);
        }
        for (unsigned size = 0; size < 2; ++size)
          for (uint64_t s1 : {7ull, 9ull}) both(casp(size, 2, 1, 4) | (order & 1) << 22 | (order >> 1) << 15, m0, 7, s0, s1);
      }
  munmap(code, 4096);
  printf("%d atomics held against the processor's\n", runs);
  check(runs > 0 && wrong == 0, "lse: the same as the processor's");
}

int main() {
  struct sigaction sa{};
  sa.sa_sigaction = fault_handler;
  sa.sa_flags = SA_SIGINFO;
  sigaction(SIGSEGV, &sa, nullptr);
  sigaction(SIGBUS, &sa, nullptr);

  uint8_t* guest = map_guest_region(2 * 4096);
  auto* slot = reinterpret_cast<uint32_t*>(guest + 4096);

  test_hwcap_gating(slot);
  test_jscvt(slot);
  test_frintts(slot);
  test_sha3_and_sha512(slot);
  test_dit_sb_and_counters(slot);
  test_pacga(slot);
  test_ldapr(slot, guest);
  test_lse(slot, guest);

  if (failures) {
    fprintf(stderr, "%d failure(s)\n", failures);
    return 1;
  }
  printf("all isacompattest checks passed\n");
  return 0;
}
