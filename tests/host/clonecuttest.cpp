// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of clonefile's copy of a sparse file (kernel/bsd_fs.cpp) that another thread or
// process cuts short meanwhile. The cut is made from inside the copy's own calls, so that it
// always falls at the same place. The clone may then hold data that is gone from the source,
// but it is not padded with zeros to a length the source no longer has, nor where the source
// has new data.
//   scripts/test-host.sh
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/trap.h"

namespace idroid {
uint32_t g_log_mask = 0;
char g_exe_path[1024];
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
namespace trap {
int clone_tree(char (&src)[path::kMax], char (&dst)[path::kMax], bool own);  // bsd_fs.cpp
}
}  // namespace idroid

using namespace idroid;

static int failures;
static std::string source, copy;

// Before the copy's search for data number `cut_at` (from 1) the source gets the length `cut_to`,
// and right after it new data at `anew_at`: "anew.." at kMiddle, or the first part again at 0.
// The latter goes on at every later search.
constexpr off_t kSize = 64 << 20, kMiddle = 32 << 20, kNothingNew = -1;
static int cut_at, searches;
static off_t cut_to, anew_at;
static bool no_holes;  // the file system knows no SEEK_DATA

extern "C" off_t __wrap_lseek(int fd, off_t at, int whence) {
  if (whence != SEEK_DATA && whence != SEEK_HOLE) return syscall(SYS_lseek, fd, at, whence);
  const bool search = whence == SEEK_DATA && ++searches >= cut_at && cut_at;
  const bool now = search && (searches == cut_at || anew_at == 0);
  if (now && truncate(source.c_str(), cut_to) != 0) fatal("truncate: %s", strerror(errno));
  errno = EINVAL;
  const off_t result = no_holes ? -1 : syscall(SYS_lseek, fd, at, whence);
  const int error = errno;
  if (now && anew_at != kNothingNew) {
    const char* data = anew_at ? "anew.." : "first";
    const int out = open(source.c_str(), O_WRONLY);
    if (out < 0 || pwrite(out, data, strlen(data), anew_at) < 0) fatal("%s: %s", source.c_str(), strerror(errno));
    close(out);
  }
  errno = error;
  return result;
}

// No file system here makes the clone itself, or nothing would be copied.
extern "C" int __wrap_ioctl(int fd, unsigned long request, ...) {
  va_list ap;
  va_start(ap, request);
  void* arg = va_arg(ap, void*);
  va_end(ap);
  if (request != 0x40049409 /*FICLONE*/) return static_cast<int>(syscall(SYS_ioctl, fd, request, arg));
  errno = EOPNOTSUPP;
  return -1;
}

static off_t first_part;  // where the first hole begins: the file system's block size

// A source of kSize bytes with "first" at 0 and "middle" at kMiddle, cloned and cut on the way.
// The clone has to have the length `want`, with `first` telling whether it still holds the first part
// and `middle` what it holds at kMiddle, and to take little room where the source did.
static void clone(const char* what, int at, off_t to, off_t want, bool first, const char* middle, off_t anew = kNothingNew) {
  const int fd = open(source.c_str(), O_CREAT | O_TRUNC | O_RDWR, 0644);
  if (fd < 0 || pwrite(fd, "first", 5, 0) != 5 || pwrite(fd, "middle", 6, kMiddle) != 6 || ftruncate(fd, kSize) != 0)
    fatal("%s: %s", source.c_str(), strerror(errno));
  first_part = syscall(SYS_lseek, fd, 0, SEEK_HOLE);
  close(fd);
  unlink(copy.c_str());
  static char from[path::kMax], dest[path::kMax];
  snprintf(from, sizeof from, "%s", source.c_str());
  snprintf(dest, sizeof dest, "%s", copy.c_str());
  searches = 0;
  cut_at = at;
  cut_to = to;
  anew_at = anew;
  const int e = trap::clone_tree(from, dest, false);
  const bool reached = !at || searches >= at;
  cut_at = 0;
  struct stat st = {};
  char a[6] = {}, b[7] = {};
  const int out = open(copy.c_str(), O_RDONLY);
  bool ok = !e && reached && out >= 0 && fstat(out, &st) == 0 && st.st_size == want;
  if (searches) ok = ok && st.st_blocks < kSize / 512 / 4;
  if (out >= 0) {
    pread(out, a, 5, 0);
    pread(out, b, 6, kMiddle);
    close(out);
  }
  ok = ok && !strcmp(a, first ? "first" : "") && !strcmp(b, middle);
  printf("%s %s: error %d, %lld bytes (%lld wanted), \"%s\" \"%s\"\n", ok ? "ok" : "FAIL", what, e,
         static_cast<long long>(st.st_size), static_cast<long long>(want), a, b);
  failures += !ok;
}

int main() {
  shm::init();
  proc::init_first(getpid());
  const char* dir = getenv("TMPDIR");
  if (!dir || !*dir) dir = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  source = std::string(dir) + "/clonecut-" + std::to_string(getpid());
  copy = source + "-copy";

  // The copy's searches: data (at 0), data (at kMiddle), no more data. There is one where the file
  // system calls everything data, and none where it gives the whole file its room.
  clone("a source that stays", 0, 0, kSize, true, "middle");
  const int all = searches;
  if (all >= 3) {
    clone("cut to nothing after the first part", 2, 0, first_part, true, "");
    clone("cut to a hole after the first part", 2, 1 << 20, 1 << 20, true, "");
    clone("cut to a hole after the last part", 3, 48 << 20, 48 << 20, true, "middle");
    clone("made longer meanwhile", 3, 2 * kSize, kSize, true, "middle");
    clone("cut after the first part and written anew", 2, 1 << 20, kMiddle + 6, true, "anew..", kMiddle);
  }
  for (int i = 0; all && i < 2; ++i) {
    no_holes = i;
    printf("%s SEEK_DATA:\n", i ? "without" : "with");
    clone("a source that stays", 0, 0, kSize, true, "middle");
    clone("cut to nothing before anything was copied", 1, 0, 0, false, "");
    clone("cut to a hole before anything was copied", 1, 1 << 20, 1 << 20, true, "");
    clone("cut to nothing and written anew", 1, 0, kMiddle + 6, false, "anew..", kMiddle);
    clone("cut to nothing and the same written anew, each time", 1, 0, 5, true, "", 0);
  }
  if (all < 3) printf("the file system does not report these holes (%d searches): not all cuts made\n", all);

  unlink(source.c_str());
  unlink(copy.c_str());
  if (failures) {
    fprintf(stderr, "clonecuttest: %d failed\n", failures);
    return 1;
  }
  printf("done\n");
  return 0;
}
