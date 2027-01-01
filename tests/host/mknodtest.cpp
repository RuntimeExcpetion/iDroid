// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of mknod/mknodat (kernel/bsd_fs.cpp make_node): FIFOs are created under
// the guest root respecting umask; repeat creates EEXIST; unsupported types return
// EINVAL for root and EPERM for non-root; device nodes require the superuser; missing
// parents fail with ENOENT.
//   scripts/test-host.sh
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/darwin.h"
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
namespace sandbox {
bool host_path_denied(const char*, bool) { return false; }
}  // namespace sandbox
namespace trap {
bool copy_in(void* dst, uint64_t src, size_t n) {
  if (!src) return false;
  memcpy(dst, reinterpret_cast<const void*>(src), n);
  return true;
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  if (!dst) return false;
  memcpy(reinterpret_cast<void*>(dst), src, n);
  return true;
}
}  // namespace trap
}  // namespace idroid

using namespace idroid;
using namespace idroid::trap;

static int failures;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

int main() {
  char dir[256] = {};
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  snprintf(dir, sizeof dir, "%s/mknodXXXXXX", tmp);
  if (!mkdtemp(dir)) {
    perror("mkdtemp");
    return 2;
  }
  struct Cleanup {
    const char* d;
    ~Cleanup() { rmdir(d); }
  } cleanup{dir};
  path::set_root(dir);
  shm::init();
  proc::init_first(getpid());  // root

  const mode_t initial_umask = umask(0022);
  char host[512];
  snprintf(host, sizeof host, "%s/fifo", dir);
  Sys r = make_node("/fifo", darwin::AT_FDCWD_, S_IFIFO | 0640, 0);
  check(!r.err, "mknod creates a FIFO");
  struct stat st{};
  check(stat(host, &st) == 0 && S_ISFIFO(st.st_mode), "the host node is a FIFO");
  darwin::apply_guest_mode(st, host, -1);
  check((st.st_mode & 07777) == 0640, "guest mode is kept");
  umask(initial_umask);

  check(make_node("/fifo", darwin::AT_FDCWD_, S_IFIFO | 0600, 0).err == darwin::EEXIST_,
        "creating the same node again is EEXIST");
  check(make_node("/fifo", darwin::AT_FDCWD_, S_IFREG | 0600, 0).err == darwin::EEXIST_,
        "S_IFREG over an existing node is EEXIST");
  check(make_node("/missing/reg", darwin::AT_FDCWD_, S_IFREG | 0600, 0).err == darwin::ENOENT_,
        "S_IFREG beneath a missing parent is ENOENT");

  check(make_node("/sock", darwin::AT_FDCWD_, S_IFSOCK | 0600, 0).err == darwin::EINVAL_,
        "mknod with S_IFSOCK is EINVAL");
  check(make_node("/regular", darwin::AT_FDCWD_, S_IFREG | 0600, 0).err == darwin::EINVAL_,
        "mknod with S_IFREG is EINVAL");

  // Verify process umask is preserved on FIFO creation.
  const mode_t old_umask = umask(0077);
  check(make_node("/maskedfifo", darwin::AT_FDCWD_, S_IFIFO | 0666, 0).err == 0,
        "mknod FIFO respects umask");
  snprintf(host, sizeof host, "%s/maskedfifo", dir);
  check(stat(host, &st) == 0 && (st.st_mode & 0777) == 0600,
        "FIFO permissions reflect umask 0077");
  umask(old_umask);

  check(make_node("/badtype", darwin::AT_FDCWD_, 0777, 0).err == darwin::EINVAL_,
        "a mode with no file type is EINVAL");
  check(make_node("/dir", darwin::AT_FDCWD_, S_IFDIR | 0755, 0).err == darwin::EINVAL_,
        "mknod with S_IFDIR is EINVAL");
  check(make_node("/missing/fifo", darwin::AT_FDCWD_, S_IFIFO | 0600, 0).err == darwin::ENOENT_,
        "a missing parent directory is ENOENT");

  check(proc::assume_identity(1000, 1000) == 0, "assume an ordinary user");
  check(make_node("/devnode2", darwin::AT_FDCWD_, S_IFBLK | 0600, 0x01000002).err == darwin::EPERM_,
        "a non-root user cannot make a device node");
  check(make_node("/userreg", darwin::AT_FDCWD_, S_IFREG | 0600, 0).err == darwin::EPERM_,
        "a non-root user requesting S_IFREG gets EPERM");
  check(make_node("/userfifo", darwin::AT_FDCWD_, S_IFIFO | 0600, 0).err == 0,
        "an ordinary user can still make a FIFO");
  check(proc::assume_identity(proc::kAuthIdNone, proc::kAuthIdNone) == 0, "back to root");

  for (const char* name : {"fifo", "maskedfifo", "userfifo"}) {
    snprintf(host, sizeof host, "%s/%s", dir, name);
    unlink(host);
  }
  rmdir(dir);

  if (failures) {
    printf("%d checks failed\n", failures);
    return 1;
  }
  printf("done\n");
  return 0;
}
