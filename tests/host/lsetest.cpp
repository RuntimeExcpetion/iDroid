// SPDX-License-Identifier: GPL-3.0-or-later

// Holds the LL/SC loops that fwprep gives a cache's atomics (tools/fwprep/lse.go) against the
// processor's own LSE instructions, on a device:
//
//   lsetest record VECTORS ANSWERS   on a processor with LSE: runs each instruction and its loop on
//                                    the same registers and memory, compares, and writes the answers
//   lsetest check VECTORS ANSWERS    on any: runs the loops alone and compares with those answers
//   lsetest race VECTORS SECONDS     threads on all processors share words, by the loops
//   lsetest speed VECTORS            nanoseconds for one atomic, by its loop and by itself
//
// VECTORS is what `go test -run TestLseVectors` writes (tools/fwprep/lse_test.go).
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

struct Ctx {
  uint64_t in[31], nzcv_in, sp_in;    // 0, 248, 256
  uint64_t out[31], nzcv_out, sp_out;  // 264, 512, 520
  uint64_t host_sp;                    // 528
};
static_assert(offsetof(Ctx, out) == 264 && offsetof(Ctx, host_sp) == 528);

// The way in and out, copied around each instruction: every register but x18 (this context) is
// the test's.
extern "C" uint32_t lse_in[], lse_in_end[], lse_out[], lse_out_end[];
asm(R"(
  .text
  .balign 16
lse_in:
  sub sp, sp, #112
  stp x19, x20, [sp]
  stp x21, x22, [sp, #16]
  stp x23, x24, [sp, #32]
  stp x25, x26, [sp, #48]
  stp x27, x28, [sp, #64]
  stp x29, x30, [sp, #80]
  str x18, [sp, #96]
  mov x18, x0
  mov x1, sp
  str x1, [x18, #528]
  ldr x1, [x18, #248]
  msr nzcv, x1
  ldr x1, [x18, #256]
  mov sp, x1
  ldp x0, x1, [x18]
  ldp x2, x3, [x18, #16]
  ldp x4, x5, [x18, #32]
  ldp x6, x7, [x18, #48]
  ldp x8, x9, [x18, #64]
  ldp x10, x11, [x18, #80]
  ldp x12, x13, [x18, #96]
  ldp x14, x15, [x18, #112]
  ldp x16, x17, [x18, #128]
  ldr x19, [x18, #152]
  ldp x20, x21, [x18, #160]
  ldp x22, x23, [x18, #176]
  ldp x24, x25, [x18, #192]
  ldp x26, x27, [x18, #208]
  ldp x28, x29, [x18, #224]
  ldr x30, [x18, #240]
lse_in_end:
lse_out:
  stp x0, x1, [x18, #264]
  stp x2, x3, [x18, #280]
  stp x4, x5, [x18, #296]
  stp x6, x7, [x18, #312]
  stp x8, x9, [x18, #328]
  stp x10, x11, [x18, #344]
  stp x12, x13, [x18, #360]
  stp x14, x15, [x18, #376]
  stp x16, x17, [x18, #392]
  str x19, [x18, #416]
  stp x20, x21, [x18, #424]
  stp x22, x23, [x18, #440]
  stp x24, x25, [x18, #456]
  stp x26, x27, [x18, #472]
  stp x28, x29, [x18, #488]
  str x30, [x18, #504]
  mrs x0, nzcv
  str x0, [x18, #512]
  mov x0, sp
  str x0, [x18, #520]
  ldr x0, [x18, #528]
  mov sp, x0
  ldp x19, x20, [sp]
  ldp x21, x22, [sp, #16]
  ldp x23, x24, [sp, #32]
  ldp x25, x26, [sp, #48]
  ldp x27, x28, [sp, #64]
  ldp x29, x30, [sp, #80]
  ldr x18, [sp, #96]
  add sp, sp, #112
  ret
lse_out_end:
)");

struct Vector {
  uint32_t word, live;
  std::vector<uint32_t> loop;
  void (*own)(Ctx*);
  void (*stub)(Ctx*);
};

static bool has_lse() { return getauxval(AT_HWCAP) & (1 << 8); }

static std::vector<Vector> read_vectors(const char* path) {
  FILE* f = fopen(path, "r");
  if (!f) { perror(path); exit(2); }
  std::vector<Vector> out;
  unsigned word, live, n;
  while (fscanf(f, "%x %x %u", &word, &live, &n) == 3) {
    Vector v{word, live, {}, nullptr, nullptr};
    for (unsigned i = 0; i < n; ++i) {
      unsigned x;
      if (fscanf(f, "%x", &x) != 1) exit(2);
      v.loop.push_back(x);
    }
    out.push_back(std::move(v));
  }
  fclose(f);
  return out;
}

// One region of code, at a fixed address, as x30 holds one behind a BL.
struct Code {
  uint32_t* base;
  uint32_t* at;
  size_t bytes;
  explicit Code(size_t n) : bytes(n) {
    base = at = static_cast<uint32_t*>(mmap(reinterpret_cast<void*>(0x6100000000), n, PROT_READ | PROT_WRITE,
                                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0));
    if (base == MAP_FAILED) { perror("mmap"); exit(2); }
  }
  void put(const uint32_t* from, const uint32_t* to) {
    memcpy(at, from, (to - from) * 4);
    at += to - from;
    if (reinterpret_cast<char*>(at) > reinterpret_cast<char*>(base) + bytes - 4096) { puts("code full"); exit(2); }
  }
  void done() {
    __builtin___clear_cache(reinterpret_cast<char*>(base), reinterpret_cast<char*>(at));
    if (mprotect(base, bytes, PROT_READ | PROT_EXEC)) { perror("mprotect"); exit(2); }
  }
};

using Fn = void (*)(Ctx*);

static Fn emit_own(Code& c, uint32_t word) {
  auto* fn = c.at;
  c.put(lse_in, lse_in_end);
  c.put(&word, &word + 1);
  c.put(lse_out, lse_out_end);
  return reinterpret_cast<Fn>(fn);
}

// The site is a BL to a body with a RET where x30 is free, and else a B to a stub with a B back.
static Fn emit_loop(Code& c, const Vector& v) {
  const bool bl = !(v.live & 4);
  const uint32_t out_words = lse_out_end - lse_out;
  auto* fn = c.at;
  c.put(lse_in, lse_in_end);
  const uint32_t site = (bl ? 0x94000000u : 0x14000000u) | (1 + out_words);
  c.put(&site, &site + 1);
  c.put(lse_out, lse_out_end);
  c.put(v.loop.data(), v.loop.data() + v.loop.size());
  const uint32_t back = bl ? 0xd65f03c0u : 0x14000000u | (static_cast<uint32_t>(-static_cast<int>(out_words + v.loop.size())) & 0x3ffffff);
  c.put(&back, &back + 1);
  return reinterpret_cast<Fn>(fn);
}

static uint64_t g_seed;
static uint64_t rnd() {
  uint64_t z = (g_seed += 0x9e3779b97f4a7c15ull);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ull;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebull;
  return z ^ (z >> 31);
}

struct Form {
  bool pair, cas;
  unsigned size, s, n, t;
  explicit Form(uint32_t w)
      : pair((w & 0xbfa07c00) == 0x08207c00), cas(pair || (w & 0x3fa07c00) == 0x08a07c00),
        size(pair ? 2 + ((w >> 30) & 1) : w >> 30), s((w >> 16) & 31), n((w >> 5) & 31), t(w & 31) {}
};

constexpr size_t kStack = 4096;
static uint8_t* g_stack;  // the test's own: SP points into its middle, at the word where Rn is SP

static uint64_t hash(uint64_t h, const void* p, size_t n) {
  for (size_t i = 0; i < n; ++i) h = (h ^ static_cast<const uint8_t*>(p)[i]) * 0x100000001b3ull;
  return h;
}

// Runs fn on the registers and memory that seed makes, and leaves out what the loop may change.
static uint64_t run(Fn fn, const Vector& v, uint64_t seed, Ctx& c, uint8_t memory[64]) {
  const Form f(v.word);
  g_seed = seed;
  for (auto& r : c.in) {
    r = rnd();
    // Small numbers too, for the comparisons, and equal ones.
    if ((rnd() & 3) == 0) r = static_cast<int64_t>(static_cast<int8_t>(r));
  }
  c.nzcv_in = rnd() & 0xf0000000;
  uint8_t* sp = g_stack + kStack / 2;
  c.sp_in = reinterpret_cast<uint64_t>(sp);
  for (size_t i = 0; i < kStack; i += 8) {
    const uint64_t x = rnd();
    memcpy(g_stack + i, &x, 8);
  }
  const uint64_t width = (f.pair ? 2ull : 1ull) << f.size;
  uint8_t* at = sp + (f.n == 31 ? 0 : rnd() & 48 & ~(width - 1)) + (f.n == 31 ? 0 : rnd() & 15 & ~(width - 1));
  if (f.n != 31) c.in[f.n] = reinterpret_cast<uint64_t>(at);
  if (f.cas && (rnd() & 1)) {  // half of them find what they expect
    const uint64_t zero = 0;
    memcpy(at, f.s == 31 ? &zero : &c.in[f.s], 1 << f.size);
    if (f.pair && (rnd() & 7)) memcpy(at + (1 << f.size), f.s >= 30 ? &zero : &c.in[f.s + 1], 1 << f.size);
  }
  fn(&c);
  if (!(v.live & 1)) c.out[16] = 0;
  if (!(v.live & 2)) c.out[17] = 0;
  if (!(v.live & 4)) c.out[30] = 0;
  // An instruction may write x16 or x17 itself, and then they are never free: live has them.
  c.out[18] = 0;
  memcpy(memory, sp, 64);
  uint64_t h = hash(0xcbf29ce484222325ull, c.out, sizeof c.out);
  h = hash(h, &c.nzcv_out, 16);
  // The red zone and all above the stack pointer.
  return hash(h, sp - 128, kStack / 2 + 128);
}

static int compare(std::vector<Vector>& vs, const char* answers, bool record) {
  constexpr int kRounds = 40;
  Code code(size_t{32} << 20);
  for (auto& v : vs) {
    v.stub = emit_loop(code, v);
    if (record) v.own = emit_own(code, v.word);
  }
  code.done();
  FILE* f = fopen(answers, record ? "w" : "r");
  if (!f) { perror(answers); return 2; }
  int bad = 0;
  for (size_t i = 0; i < vs.size(); ++i) {
    bool said = false;
    uint64_t all = 0;
    for (int k = 0; k < kRounds; ++k) {
      Ctx a{}, b{};
      uint8_t ma[64], mb[64];
      const uint64_t seed = i * 1000003 + k;
      const uint64_t got = run(vs[i].stub, vs[i], seed, a, ma);
      all = all * 31 + got;
      if (!record) continue;
      const uint64_t want = run(vs[i].own, vs[i], seed, b, mb);
      if (got == want || said) continue;
      said = true;
      ++bad;
      printf("%08x live %x round %d:", vs[i].word, vs[i].live, k);
      for (int r = 0; r < 31; ++r)
        if (a.out[r] != b.out[r]) printf(" x%d %#llx not %#llx", r, (unsigned long long)a.out[r], (unsigned long long)b.out[r]);
      if (a.nzcv_out != b.nzcv_out) printf(" flags");
      if (a.sp_out != b.sp_out) printf(" sp");
      if (memcmp(ma, mb, 64)) printf(" memory");
      puts("");
    }
    if (record && getenv("LSETEST_SAME") && !said) printf("%08x live %x is right\n", vs[i].word, vs[i].live);
    if (record) {
      fprintf(f, "%016llx\n", (unsigned long long)all);
    } else {
      unsigned long long want;
      if (fscanf(f, "%llx", &want) != 1) { puts("too few answers"); return 2; }
      if (want != all) {
        if (++bad <= 20) printf("%08x live %x differs from the recording\n", vs[i].word, vs[i].live);
      }
    }
  }
  fclose(f);
  printf("%zu loops, %d rounds each: %d differ\n", vs.size(), kRounds, bad);
  return bad != 0;
}

// ---- races ----

constexpr int kThreads = 8;
struct Shared {
  alignas(64) uint64_t sum;
  alignas(64) uint64_t swapped;
  alignas(64) uint32_t lock;
  uint64_t guarded[2];
  alignas(64) uint64_t pair[2];
};
static Shared g_shared;
static std::atomic<bool> g_stop;
static Fn g_add, g_cas_lock, g_unlock, g_casp;

struct Racer {
  uint64_t adds = 0, locks = 0, pairs = 0, torn = 0;
  int cpu = 0;
};

// Each thread adds to one word, takes a lock by CASA and frees it by SWPL, and counts up a pair of
// words whose halves have to stay equal, by CASPAL.
static void* race(void* arg) {
  auto& r = *static_cast<Racer*>(arg);
  cpu_set_t set;
  CPU_ZERO(&set);
  CPU_SET(r.cpu, &set);
  sched_setaffinity(0, sizeof set, &set);
  alignas(16) uint8_t stack[4096];
  Ctx c{};
  c.sp_in = reinterpret_cast<uint64_t>(stack + 2048);
  uint64_t seen[2] = {0, 0};
  while (!g_stop.load(std::memory_order_relaxed)) {
    for (int i = 0; i < 64; ++i) {
      c.in[1] = 1, c.in[2] = reinterpret_cast<uint64_t>(&g_shared.sum);
      g_add(&c);
      ++r.adds;
      c.in[1] = 0, c.in[3] = 1, c.in[2] = reinterpret_cast<uint64_t>(&g_shared.lock);
      g_cas_lock(&c);
      if (c.out[1] == 0) {
        auto* g = const_cast<volatile uint64_t*>(g_shared.guarded);
        if (g[0] != g[1]) ++r.torn;
        g[0] = g[0] + 1;
        g[1] = g[1] + 1;
        c.in[1] = 0, c.in[2] = reinterpret_cast<uint64_t>(&g_shared.lock);
        g_unlock(&c);
        ++r.locks;
      }
      c.in[4] = seen[0], c.in[5] = seen[1];
      c.in[6] = seen[0] + 1, c.in[7] = seen[1] + 1, c.in[2] = reinterpret_cast<uint64_t>(g_shared.pair);
      g_casp(&c);
      if (c.out[4] != c.out[5]) ++r.torn;
      const bool stored = c.out[4] == seen[0];
      seen[0] = c.out[4] + stored, seen[1] = c.out[5] + stored;
      r.pairs += stored;
    }
  }
  return nullptr;
}

static const Vector* find(const std::vector<Vector>& vs, uint32_t word, uint32_t live) {
  for (auto& v : vs)
    if (v.word == word && v.live == live) return &v;
  printf("no vector %08x live %x\n", word, live);
  exit(2);
}

static int races(const std::vector<Vector>& vs, int seconds) {
  const int cpus = static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN));
  int bad = 0;
  for (const uint32_t live : {0u, 7u}) {  // the bodies, and the stubs that keep registers
    Code code(1 << 20);
    g_add = emit_loop(code, *find(vs, 0xf8e10043, live));       // ldaddal x1, x3, [x2]
    g_cas_lock = emit_loop(code, *find(vs, 0x88e17c43, live));  // casa w1, w3, [x2]
    g_unlock = emit_loop(code, *find(vs, 0xb861805f, live));    // swpl w1, wzr, [x2]
    g_casp = emit_loop(code, *find(vs, 0x4864fc46, live));      // caspal x4, x5, x6, x7, [x2]
    code.done();
    memset(&g_shared, 0, sizeof g_shared);
    g_stop = false;
    pthread_t t[kThreads];
    Racer r[kThreads];
    for (int i = 0; i < kThreads; ++i) r[i].cpu = i % cpus, pthread_create(&t[i], nullptr, race, &r[i]);
    sleep(seconds);
    g_stop = true;
    Racer sum;
    for (int i = 0; i < kThreads; ++i) {
      pthread_join(t[i], nullptr);
      sum.adds += r[i].adds, sum.locks += r[i].locks, sum.pairs += r[i].pairs, sum.torn += r[i].torn;
    }
    const bool ok = sum.adds == g_shared.sum && sum.locks == g_shared.guarded[0] && sum.locks == g_shared.guarded[1] &&
                    sum.pairs == g_shared.pair[0] && sum.pairs == g_shared.pair[1] && !sum.torn;
    printf("live %x: %llu adds, %llu locks, %llu pairs, %llu torn: %s\n", live, (unsigned long long)sum.adds,
           (unsigned long long)sum.locks, (unsigned long long)sum.pairs, (unsigned long long)sum.torn, ok ? "right" : "WRONG");
    bad += !ok;
  }
  return bad != 0;
}

// ---- speed ----

static double now() {
  timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e9 + t.tv_nsec;
}

// A loop of the site alone: x19 counts, as no loop touches it.
static Fn emit_timed(Code& c, const Vector* v, uint32_t word) {
  auto* fn = c.at;
  c.put(lse_in, lse_in_end);
  const bool bl = v && !(v->live & 4);
  const uint32_t out_words = lse_out_end - lse_out;
  const uint32_t site = !v ? word : (bl ? 0x94000000u : 0x14000000u) | (3 + out_words);
  const uint32_t rest[] = {site, 0xd1000673u /* sub x19, x19, #1 */, 0xb5ffffd3u /* cbnz x19, -2 */};
  c.put(rest, rest + 3);
  c.put(lse_out, lse_out_end);
  if (v) {
    c.put(v->loop.data(), v->loop.data() + v->loop.size());
    const uint32_t back = bl ? 0xd65f03c0u : 0x14000000u | (static_cast<uint32_t>(-static_cast<int>(2 + out_words + v->loop.size())) & 0x3ffffff);
    c.put(&back, &back + 1);
  }
  return reinterpret_cast<Fn>(fn);
}

static int speed(const std::vector<Vector>& vs) {
  const struct { const char* name; uint32_t word; } what[] = {
      {"ldadd   x1, x3, [x2]", 0xf8210043},  {"ldaddal x1, x3, [x2]", 0xf8e10043},
      {"ldaddl  w1, w3, [x2]", 0xb8610043},  {"casa    w1, w3, [x2]", 0x88e17c43},
      {"casal   x1, x3, [x2]", 0xc8e1fc43},  {"swpal   x1, x3, [x2]", 0xf8e18043},
  };
  Code code(1 << 20);
  std::vector<std::vector<Fn>> fns;
  for (auto& w : what) {
    std::vector<Fn> f;
    f.push_back(emit_timed(code, find(vs, w.word, 0), 0));
    f.push_back(emit_timed(code, find(vs, w.word, 4), 0));
    f.push_back(emit_timed(code, find(vs, w.word, 7), 0));
    f.push_back(has_lse() ? emit_timed(code, nullptr, w.word) : nullptr);
    fns.push_back(f);
  }
  code.done();
  alignas(64) static uint64_t word;
  const int cpus = static_cast<int>(sysconf(_SC_NPROCESSORS_CONF));
  for (int cpu : {0, cpus - 1}) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof set, &set)) continue;
    printf("cpu %d, ns each:         body   stub   stub that keeps registers   the instruction\n", cpu);
    for (size_t i = 0; i < fns.size(); ++i) {
      printf("  %s ", what[i].name);
      for (Fn fn : fns[i]) {
        if (!fn) { printf("      -"); continue; }
        double best = 1e18;
        for (int k = 0; k < 12; ++k) {
          Ctx c{};
          alignas(16) uint8_t stack[1024];
          constexpr int kTimes = 1000000;
          c.in[1] = 1, c.in[2] = reinterpret_cast<uint64_t>(&word), c.in[3] = 5, c.in[19] = kTimes;
          c.sp_in = reinterpret_cast<uint64_t>(stack + 512);
          const double t = now();
          fn(&c);
          best = std::min(best, (now() - t) / kTimes);
        }
        printf(" %6.2f", best);
      }
      puts("");
    }
  }
  return 0;
}

static void crashed(int sig, siginfo_t* si, void* uc) {
  auto& m = static_cast<ucontext_t*>(uc)->uc_mcontext;
  printf("signal %d at %#llx (address %p): %08x\n", sig, (unsigned long long)m.pc, si->si_addr,
         sig == SIGILL ? *reinterpret_cast<uint32_t*>(m.pc) : 0);
  fflush(stdout);
  _exit(3);
}

int main(int argc, char** argv) {
  static uint8_t alt[65536];
  const stack_t ss{alt, 0, sizeof alt};
  sigaltstack(&ss, nullptr);
  struct sigaction sa{};
  sa.sa_sigaction = crashed;
  sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
  for (int sig : {SIGILL, SIGSEGV, SIGBUS}) sigaction(sig, &sa, nullptr);
  if (argc < 3) { puts("usage: lsetest record|check VECTORS ANSWERS | race VECTORS SECONDS | speed VECTORS"); return 2; }
  auto vs = read_vectors(argv[2]);
  g_stack = static_cast<uint8_t*>(mmap(reinterpret_cast<void*>(0x6000000000), kStack, PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0));
  if (g_stack == MAP_FAILED) { perror("mmap"); return 2; }
  printf("%zu vectors, the processor has %s\n", vs.size(), has_lse() ? "LSE" : "no LSE");
  if (!strcmp(argv[1], "record") && argc == 4) return has_lse() ? compare(vs, argv[3], true) : 2;
  if (!strcmp(argv[1], "check") && argc == 4) return compare(vs, argv[3], false);
  if (!strcmp(argv[1], "race") && argc == 4) return races(vs, atoi(argv[3]));
  if (!strcmp(argv[1], "speed")) return speed(vs);
  return 2;
}
