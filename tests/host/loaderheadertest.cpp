// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise the actual header reader on synthetic non-executed memfd contents.
#include <sys/syscall.h>
#include <unistd.h>
#include <cassert>
#include <cstdlib>
#include "../../kernel/loader.h"

namespace idroid::loader {
static int header_reads;
static size_t probe_limit;
static ssize_t pread(int fd, void* dst, size_t size, off_t offset) {
  if (++header_reads == 1 && probe_limit && size > probe_limit) size = probe_limit;
  return ::pread(fd, dst, size, offset);
}
}
#include "../../kernel/loader.cpp"

static bool test_mac;
bool idroid::identity::mac() { return test_mac; }
uint32_t idroid::g_log_mask;
void idroid::logf(const char*, ...) {}
void idroid::fatal(const char*, ...) { std::abort(); }
extern "C" void idroid_fast_svc_entry() {}
void idroid::vm::mark(uint64_t, uint64_t, bool) {}
bool idroid::vm::write_code(uint64_t, const void*, size_t, bool) { return false; }
static char shm_path[256];
const char* idroid::path::shm_dir() { return shm_path; }

static void check_macho_header() {
  using namespace idroid::loader;
  using namespace idroid::macho;
  int fd = static_cast<int>(syscall(SYS_memfd_create, "header", 1));
  if (fd < 0) std::abort();
  uint8_t hdr[kHeaderSize];
  uint64_t base, limit;
  auto read_header = [&](size_t size, size_t probe = 0) {
    header_reads = 0;
    probe_limit = probe;
    base = 0;
    limit = size;
    return read_macho_header(fd, "fixture", base, limit, hdr);
  };
  uint32_t thin[8] = {kMagic64, kCpuTypeArm64, 2, 2, 0, 0, 0, 0};
  for (uint32_t type : {2u, 7u}) {
    thin[3] = type;
    if (pwrite(fd, thin, sizeof thin, 0) != sizeof thin) std::abort();
    assert(read_header(sizeof thin) && header_reads == 1 && !memcmp(hdr, thin, sizeof thin));
    assert(base == 0 && limit == sizeof thin);
  }
  assert(read_header(sizeof thin, 8) && header_reads == 2 && parse_header(hdr).filetype == 7);
  assert(!read_header(sizeof thin - 1));
  if (ftruncate(fd, sizeof thin - 1)) std::abort();
  assert(!read_header(sizeof thin));  // shrank since fstat

  for (bool wide : {false, true}) {
    uint32_t fat[18] = {};
    fat[0] = __builtin_bswap32(wide ? 0xcafebabf : 0xcafebabe);
    fat[1] = __builtin_bswap32(2);
    for (int i : {0, 1}) {
      uint32_t* a = fat + 2 + i * (wide ? 8 : 5);
      a[0] = __builtin_bswap32(kCpuTypeArm64);
      a[1] = __builtin_bswap32(i * 2);
      a[wide ? 3 : 2] = __builtin_bswap32(128 + i * 64);
      a[wide ? 5 : 3] = __builtin_bswap32(sizeof thin);
      thin[2] = i * 2;
      if (pwrite(fd, thin, sizeof thin, 128 + i * 64) != sizeof thin) std::abort();
    }
    if (pwrite(fd, fat, sizeof fat, 0) != sizeof fat) std::abort();
    test_mac = false;
    assert(read_header(224) && base == 128 && limit == 32 && parse_header(hdr).cpusubtype == 0);
    test_mac = true;
    assert(read_header(224) && base == 192 && limit == 32 && parse_header(hdr).cpusubtype == 2);
    assert(read_header(224, 8) && base == 192 && limit == 32 && parse_header(hdr).cpusubtype == 2);
    assert(read_header(223) && base == 128 && parse_header(hdr).cpusubtype == 0);
    assert(!read_header(159));
    fat[2 + (wide ? 5 : 3)] = __builtin_bswap32(31);
    if (pwrite(fd, fat, sizeof fat, 0) != sizeof fat) std::abort();
    assert(!read_header(159));  // first slice fits, but not its header
  }
  test_mac = false;
  close(fd);
  printf("Mach-O headers: 1 pread each for executable and dyld, short reads and fat32/64 selection ok\n");
}

// A segment's file range, checked against the image it was read from. `limit` is the
// file's size for a thin image and the slice's size for a fat one; `fileoff` is relative to
// the same base. The cases below are the ones the loader meets: a segment inside the image,
// one that ends exactly at its end, one past it, one that would wrap, and an empty one.
static void check_segment_bounds() {
  using namespace idroid::loader;
  const uint64_t limit = 4096;
  assert(segment_in_file(512, 512, limit));            // inside the image
  assert(segment_in_file(1024, limit - 1024, limit));  // ends exactly at the end
  assert(segment_in_file(0, limit, limit));            // the whole image
  assert(!segment_in_file(limit + 1, 1, limit));       // starts past the end
  assert(!segment_in_file(1ull << 40, 4096, limit));   // the segment that faults today
  assert(!segment_in_file(limit - 1, 2, limit));       // runs past the end
  assert(!segment_in_file(UINT64_MAX, 2, limit));      // would wrap when subtracted
  assert(segment_in_file(UINT64_MAX, 0, limit));       // no bytes: nothing to check
  assert(!segment_in_file(0, 1, 0));                   // an empty image holds nothing
}

// dyld's kept text is mapped only while its file is the one this process knows: a sibling that
// refreshed it put another there, whole, under the same name.
static void check_kept_dyld_text() {
  using namespace idroid::loader;
  const uint64_t len = idroid::vm::kPage;
  const auto page = [&](uint8_t fill) {
    void* p = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) std::abort();
    memset(p, fill, len);
    return reinterpret_cast<uint64_t>(p);
  };
  const auto first = [](uint64_t at) { return *reinterpret_cast<const uint8_t*>(at); };
  struct stat of{};
  of.st_ino = 7;
  const uint64_t ours = page(1), theirs = page(2), at = page(3), tramp = page(0);
  keep_dyld_text(of, "/dyld", 64, ours, len, {ours + 8});
  assert(!g_dyld_text.path.empty());
  assert(map_kept_dyld_text(of, 64, at, len, tramp) && first(at) == 1);
  uint64_t off = 4;
  assert(kept_dyld_path(g_dyld_text.path.c_str(), off) && off == 68);
  assert(kept_dyld_path((g_dyld_text.path + " (deleted)").c_str(), off));
  assert(!kept_dyld_path((g_dyld_text.path + "x").c_str(), off));

  const DyldText known = g_dyld_text;
  keep_dyld_text(of, "/dyld", 64, theirs, len, {theirs + 8});
  assert(map_kept_dyld_text(of, 64, page(3), len, page(0)));
  const std::string temp = g_dyld_text.path + "." + std::to_string(getpid());
  assert(access(temp.c_str(), F_OK) != 0);
  g_dyld_text = known;
  const uint64_t untouched = page(3);
  assert(!map_kept_dyld_text(of, 64, untouched, len, page(0)) && first(untouched) == 3);
  assert(first(at) == 1);  // a mapping made before stays as it was
  unlink(known.path.c_str());
  rmdir(idroid::path::shm_dir());
  assert(!map_kept_dyld_text(of, 64, untouched, len, page(0)));
}

// A program that checks corecrypto's code must not run on one that could not be put back.
static void check_restore_failure() {
  using namespace idroid::loader;
  assert(restore_corecrypto());
  g_cc_rewritten = true;
  g_nexec_maps = 0;
  assert(!restore_corecrypto() && g_cc_rewritten);
  g_cc_rewritten = false;
}

static void check_self_test_import() {
  using namespace idroid::loader;
  uint32_t symtab[6] = {2, 24, 0, 0, 0x120, 0x20};
  uint8_t linkedit[0x100] = {};
  const auto imports = [&] {
    return imports_self_test(reinterpret_cast<const uint8_t*>(symtab), 1, sizeof symtab, 0x100, sizeof linkedit, linkedit);
  };
  assert(!imports());
  memcpy(linkedit + 0x24, "_fipspost_post", 15);
  assert(imports());
  symtab[5] = 0x10;
  assert(!imports());  // past the strings
  symtab[5] = 0xffffffff;
  assert(!imports());
  symtab[4] = 0x80;
  assert(!imports());
}

int main() {
  const char* base = getenv("TMPDIR");
  if (!base || !*base) base = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  snprintf(shm_path, sizeof shm_path, "%s/loaderheadertest.XXXXXX", base);
  if (!mkdtemp(shm_path)) std::abort();
  check_macho_header();
  check_segment_bounds();
  check_kept_dyld_text();
  check_restore_failure();
  check_self_test_import();
}
