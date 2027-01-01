// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of Darwin ABI conversions and filesystem metadata helpers
// (kernel/darwin.h, kernel/darwin.cpp): errno translation, open flag mapping,
// kauth_filesec sizing, dev_t encoding, stat64_ and rusage layout conversion,
// sealed System volume path/time handling, and xattr-backed guest mode/flags/crtime.
//   scripts/test-host.sh
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/xattr.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/darwin.h"
#include "../../kernel/identity.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"

namespace idroid {

static char g_root[256] = "/tmp";
static bool g_ios = true;
static proc::Cred g_cred{0, 0, 0, 0, 0, 0};

namespace identity {
bool ios() { return g_ios; }
}  // namespace identity

namespace path {
const char* root() { return g_root; }
size_t root_len() { return strlen(g_root); }
bool is_immutable(const char*) { return false; }
}  // namespace path

namespace proc {
Cred& cred() { return g_cred; }
}  // namespace proc

void logf(const char*, ...) {}

}  // namespace idroid

using namespace idroid;
namespace d = darwin;

namespace {

int g_failures = 0;

void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++g_failures;
  } else {
    printf("ok %s\n", what);
  }
}

void test_err_mapping() {
  check(d::err(EAGAIN) == d::EAGAIN_, "err(EAGAIN)");
  check(d::err(EWOULDBLOCK) == d::EAGAIN_, "err(EWOULDBLOCK)");
  check(d::err(EDEADLK) == d::EDEADLK_, "err(EDEADLK)");
  check(d::err(ELOOP) == d::ELOOP_, "err(ELOOP)");
  check(d::err(ENAMETOOLONG) == d::ENAMETOOLONG_, "err(ENAMETOOLONG)");
  check(d::err(ENOTEMPTY) == d::ENOTEMPTY_, "err(ENOTEMPTY)");
  check(d::err(ETIMEDOUT) == d::ETIMEDOUT_, "err(ETIMEDOUT)");
  check(d::err(ECONNREFUSED) == d::ECONNREFUSED_, "err(ECONNREFUSED)");
  check(d::err(EINPROGRESS) == d::EINPROGRESS_, "err(EINPROGRESS)");
  check(d::err(EALREADY) == d::EALREADY_, "err(EALREADY)");
  check(d::err(ENOTSOCK) == d::ENOTSOCK_, "err(ENOTSOCK)");
  check(d::err(ENOPROTOOPT) == d::ENOPROTOOPT_, "err(ENOPROTOOPT)");
  check(d::err(EPROTONOSUPPORT) == d::EPROTONOSUPPORT_, "err(EPROTONOSUPPORT)");
  check(d::err(EAFNOSUPPORT) == d::EAFNOSUPPORT_, "err(EAFNOSUPPORT)");
  check(d::err(EADDRNOTAVAIL) == d::EADDRNOTAVAIL_, "err(EADDRNOTAVAIL)");
  check(d::err(ENODATA) == d::ENOATTR_, "err(ENODATA) -> ENOATTR");
  check(d::err(EOVERFLOW) == d::EOVERFLOW_, "err(EOVERFLOW)");
  check(d::err(ECANCELED) == d::ECANCELED_, "err(ECANCELED)");
  check(d::err(ENOSYS) == d::ENOSYS_, "err(ENOSYS)");
  check(d::err(ENOENT) == d::ENOENT_, "err(ENOENT)");
  check(d::err(EACCES) == d::EACCES_, "err(EACCES)");
  check(d::err(EFAULT) == d::EFAULT_, "err(EFAULT)");
}

void test_open_flags() {
  check((d::open_flags_to_linux(d::O_RDONLY_) & O_ACCMODE) == O_RDONLY, "O_RDONLY");
  check((d::open_flags_to_linux(d::O_WRONLY_) & O_ACCMODE) == O_WRONLY, "O_WRONLY");
  check((d::open_flags_to_linux(d::O_RDWR_) & O_ACCMODE) == O_RDWR, "O_RDWR");

  int f = d::open_flags_to_linux(d::O_RDWR_ | d::O_CREAT_ | d::O_EXCL_ | d::O_TRUNC_ |
                                 d::O_APPEND_ | d::O_NONBLOCK_ | d::O_NOFOLLOW_ |
                                 d::O_DIRECTORY_ | d::O_CLOEXEC_ | d::O_NOCTTY_ | d::O_DSYNC_);
  check((f & O_CREAT) && (f & O_EXCL) && (f & O_TRUNC) && (f & O_APPEND) &&
            (f & O_NONBLOCK) && (f & O_NOFOLLOW) && (f & O_DIRECTORY) &&
            (f & O_CLOEXEC) && (f & O_NOCTTY) && (f & O_DSYNC),
        "combined open flags map cleanly to Linux");

  int sym = d::open_flags_to_linux(d::O_SYMLINK_);
  check((sym & O_PATH) && (sym & O_NOFOLLOW), "O_SYMLINK maps to O_PATH|O_NOFOLLOW");
  check(d::open_flags_to_linux(d::O_EVTONLY_, "/proc/self/exe") == d::open_flags_to_linux(d::O_RDONLY_),
        "O_EVTONLY opens as O_RDONLY does");

  // O_NOFOLLOW_ANY is O_NOFOLLOW on the host call too, beside the resolver's no_link_anywhere:
  // a link in the last component is refused, and one put there between the resolve and the
  // open is not followed either.
  check(d::open_flags_to_linux(d::O_RDONLY_ | d::O_NOFOLLOW_ANY_) & O_NOFOLLOW,
        "O_NOFOLLOW_ANY maps to O_NOFOLLOW");
  check(!(d::open_flags_to_linux(d::O_RDONLY_) & O_NOFOLLOW), "O_NOFOLLOW is not implied");
}

// The guest's own system tree, /System, /usr, /bin and /sbin below the root, is read-only;
// /usr/local is not part of it (on a Mac it is a firmlink into the Data volume, where
// installers and package managers write), and neither is anything else below the root.
void test_system_tree_read_only() {
  char saved[256];
  snprintf(saved, sizeof saved, "%s", g_root);
  snprintf(g_root, sizeof g_root, "/idroid-root");
  char p[256];
  auto under = [&](const char* rel) {
    snprintf(p, sizeof p, "/idroid-root%s", rel);
    return p;
  };

  check(d::is_read_only_host_path(under("/System")), "the system tree's /System");
  check(d::is_read_only_host_path(under("/System/Library/CoreServices/Finder.app")),
        "a path below /System");
  check(d::is_read_only_host_path(under("/usr")), "/usr itself");
  check(d::is_read_only_host_path(under("/usr/lib/libSystem.B.dylib")), "a path below /usr");
  check(d::is_read_only_host_path(under("/bin/sh")), "a path below /bin");
  check(d::is_read_only_host_path(under("/sbin/launchd")), "a path below /sbin");

  check(!d::is_read_only_host_path(under("/usr/local")), "/usr/local itself is writable");
  check(!d::is_read_only_host_path(under("/usr/local/bin/brew")), "a path below /usr/local is writable");
  check(!d::is_read_only_host_path(under("/private/var")), "/private/var is writable");
  check(!d::is_read_only_host_path(under("/private/var/mobile/Library")),
        "a path below /private/var is writable");
  check(!d::is_read_only_host_path(under("/Systems")), "a name that only begins with /System");
  check(!d::is_read_only_host_path(under("/usrlocality")), "a name that only begins with /usr");
  check(!d::is_read_only_host_path(under("")), "the root itself");
  check(!d::is_read_only_host_path("/System/Library/CoreServices"),
        "a host path outside the root is not the guest's tree");
  check(!d::is_read_only_host_path(nullptr), "no path at all");

  // On a Mac the firmware's list of the sealed volume decides, and it keeps /usr/local out.
  d::g_macos_ssv = true;
  check(d::is_read_only_host_path(under("/System/Library/Frameworks")), "sealed /System/Library");
  check(!d::is_read_only_host_path(under("/usr/local/bin/brew")), "/usr/local stays writable");
  check(!d::is_read_only_host_path(under("/private/var/tmp")), "the Data volume stays writable");
  d::g_macos_ssv = false;

  // A volume attached to the guest is read-only on its own, whatever the tree says.
  d::g_on_attached_volume = [](const char* host) { return strstr(host, "/Volumes/") != nullptr; };
  check(d::is_read_only_host_path(under("/Volumes/USB/file")), "a path on an attached volume");
  check(d::is_read_only_host_path(under("/usr/lib/libSystem.B.dylib")),
        "the tree is still read-only with a volume check in place");
  check(!d::is_read_only_host_path(under("/private/var/mobile")),
        "and the Data volume is still writable");
  d::g_on_attached_volume = nullptr;

  snprintf(g_root, sizeof g_root, "%s", saved);
}

// A descriptor answers to the rules its path does: the guest's system tree is read-only through
// one as well, so a mode change cannot reach it by opening the file first.
void test_system_tree_read_only_fd() {
  char saved[256];
  snprintf(saved, sizeof saved, "%s", g_root);
  const char* tmp = getenv("TMPDIR");
  char dir[512];
  snprintf(dir, sizeof dir, "%s/idroid-readonly-XXXXXX", (tmp && *tmp) ? tmp : "/tmp");
  if (!mkdtemp(dir)) {
    check(false, "a temporary root for the descriptor checks");
    return;
  }
  snprintf(g_root, sizeof g_root, "%s", dir);
  char p[600];
  const char* const dirs[] = {"/System", "/System/Library", "/private", "/private/var",
                              "/private/var/tmp"};
  for (const char* rel : dirs) {
    snprintf(p, sizeof p, "%s%s", dir, rel);
    mkdir(p, 0755);
  }
  char sealed[700], data[700];
  snprintf(sealed, sizeof sealed, "%s/System/Library/CoreServices", dir);
  snprintf(data, sizeof data, "%s/private/var/tmp/scratch", dir);
  const int sealed_fd = open(sealed, O_CREAT | O_RDWR, 0644);
  const int data_fd = open(data, O_CREAT | O_RDWR, 0644);
  check(sealed_fd >= 0 && data_fd >= 0, "a file in the tree and one on the Data volume");
  check(d::is_read_only_fd(sealed_fd), "a descriptor on the system tree is read-only");
  check(d::set_guest_mode(nullptr, sealed_fd, 0644) == d::EROFS_,
        "and a mode change through it is EROFS");
  check(!d::is_read_only_fd(data_fd), "a descriptor on the Data volume is writable");
  check(d::set_guest_mode(nullptr, data_fd, 0600) == 0, "and its mode changes");
  if (sealed_fd >= 0) close(sealed_fd);
  if (data_fd >= 0) close(data_fd);
  unlink(sealed);
  unlink(data);
  snprintf(g_root, sizeof g_root, "%s", saved);
}

void test_filesec_and_dev() {
  check(d::filesec_size(0, 0) == 0, "filesec_size rejects wrong magic");
  check(d::filesec_size(d::kFilesecMagic, d::kFilesecNoAcl) == d::kFilesecHeader,
        "filesec_size accepts kFilesecNoAcl");
  check(d::filesec_size(d::kFilesecMagic, 0) == d::kFilesecHeader,
        "filesec_size accepts 0 entries");
  check(d::filesec_size(d::kFilesecMagic, 3) == d::kFilesecHeader + 3 * d::kAclEntrySize,
        "filesec_size computes entry bytes");
  check(d::filesec_size(d::kFilesecMagic, d::kAclMaxEntries) ==
            d::kFilesecHeader + d::kAclMaxEntries * d::kAclEntrySize,
        "filesec_size accepts max entries");
  check(d::filesec_size(d::kFilesecMagic, d::kAclMaxEntries + 1) == 0,
        "filesec_size rejects count > kAclMaxEntries");

  uint64_t linux_dev = makedev(12, 345);
  int32_t ddev = d::dev_from_linux(linux_dev);
  check(((ddev >> 24) & 0xff) == 12 && (ddev & 0xffffff) == 345,
        "dev_from_linux encodes major in top 8 bits and minor in low 24");
}

void test_stat_and_rusage() {
  struct stat st{};
  st.st_dev = makedev(3, 7);
  st.st_mode = S_IFREG | 0640;
  st.st_nlink = 2;
  st.st_ino = 0x123456789abcdef0ULL;
  st.st_uid = 501;
  st.st_gid = 20;
  st.st_rdev = makedev(5, 9);
  st.st_size = 4096;
  st.st_blocks = 8;
  st.st_blksize = 4096;
  st.st_atim = {1700000001, 111};
  st.st_mtim = {1700000002, 222};
  st.st_ctim = {1700000003, 333};

  d::stat64_ dst{};
  d::stat_from_linux(st, &dst);
  check(dst.dev == static_cast<int32_t>(st.st_dev) && dst.rdev == d::dev_from_linux(st.st_rdev),
        "stat64_.dev and rdev match");
  check(dst.mode == st.st_mode && dst.nlink == 2 && dst.ino == st.st_ino, "stat64_ core fields match");
  check(dst.uid == 501 && dst.gid == 20 && dst.size == 4096 && dst.blocks == 8 && dst.blksize == 4096,
        "stat64_ ownership and size fields match");
  check(dst.atime.sec == 1700000001 && dst.atime.nsec == 111 &&
            dst.mtime.sec == 1700000002 && dst.mtime.nsec == 222 &&
            dst.ctime.sec == 1700000003 && dst.ctime.nsec == 333,
        "stat64_ timestamps preserve sec and nsec");

  // rusage_from_linux converts maxrss from KiB to bytes.
  struct rusage ru{};
  ru.ru_utime = {1, 500000};
  ru.ru_stime = {2, 250000};
  ru.ru_maxrss = 1024;  // KiB
  uint8_t out[144] = {};
  d::rusage_from_linux(ru, out);
  int64_t maxrss = 0;
  memcpy(&maxrss, out + offsetof(struct rusage, ru_maxrss), sizeof maxrss);
  check(maxrss == 1024 * 1024, "rusage_from_linux converts ru_maxrss from KiB to bytes");
}

void test_sealed_volume_and_times() {
  d::g_macos_ssv = true;
  check(d::is_macos_sealed_guest_path("/System/Library/Frameworks"), "sealed /System/Library");
  check(d::is_macos_sealed_guest_path("/usr/bin/ls"), "sealed /usr/bin");
  check(d::is_macos_sealed_guest_path("/bin/sh"), "sealed /bin");
  check(d::is_macos_sealed_guest_path("/sbin/launchd"), "sealed /sbin");
  check(!d::is_macos_sealed_guest_path("/System/Volumes/Data/Users"), "/System/Volumes/Data writable");
  check(!d::is_macos_sealed_guest_path("/private/var/tmp"), "/private/var/tmp writable");

  struct stat st{};
  st.st_atim = {100, 555};
  st.st_mtim = {200, 666};
  st.st_ctim = {300, 777};
  d::whole_second_times(st);
  check(st.st_atim.tv_nsec == 0 && st.st_mtim.tv_nsec == 0 && st.st_ctim.tv_nsec == 0 &&
            st.st_atim.tv_sec == 100 && st.st_mtim.tv_sec == 200 && st.st_ctim.tv_sec == 300,
        "whole_second_times zeros nanoseconds only");
  d::g_macos_ssv = false;
}

void test_guest_xattr_metadata() {
  const char* tmpdir = getenv("TMPDIR");
  char dir[256];
  if (tmpdir && tmpdir[0]) snprintf(dir, sizeof dir, "%s/idroid-darwin-XXXXXX", tmpdir);
  else if (access("/tmp", W_OK) == 0) snprintf(dir, sizeof dir, "/tmp/idroid-darwin-XXXXXX");
  else snprintf(dir, sizeof dir, "/data/local/tmp/idroid-darwin-XXXXXX");
  if (!mkdtemp(dir)) {
    fprintf(stderr, "mkdtemp(%s) failed: %s\n", dir, strerror(errno));
    ++g_failures;
    return;
  }
  snprintf(g_root, sizeof g_root, "%s", dir);
  char fpath[300];
  snprintf(fpath, sizeof fpath, "%s/sample", dir);
  int fd = open(fpath, O_CREAT | O_RDWR, 0644);
  if (fd < 0) {
    rmdir(dir);
    check(false, "create temp file for xattr tests");
    return;
  }

  // Only assert xattr persistence if the underlying filesystem supports user.* xattrs.
  if (fsetxattr(fd, "user.idroid.probe", "1", 1, 0) == 0) {
    fremovexattr(fd, "user.idroid.probe");

    // Creation time round-trip.
    check(d::set_guest_crtime(fpath, fd, 1650000000, 424242) == 0, "set_guest_crtime succeeds");
    int64_t sec = 0, nsec = 0;
    check(d::get_guest_crtime(fpath, fd, true, &sec, &nsec) && sec == 1650000000 && nsec == 424242,
          "get_guest_crtime round-trips");

    // Guest mode (0444) keeps owner writable on host while reporting 0444 to guest.
    check(d::set_guest_mode(fpath, fd, 0444) == 0, "set_guest_mode(0444) succeeds");
    struct stat st{};
    check(fstat(fd, &st) == 0, "fstat succeeds");
    d::apply_guest_mode(st, fpath, fd, true, false, true);
    check((st.st_mode & 0777) == 0444, "apply_guest_mode restores 0444");

    // Guest flags round-trip.
    check(d::set_guest_flags(fpath, fd, 0x00020000u) == 0, "set_guest_flags succeeds");
    check(d::get_guest_flags(fpath, fd) == 0x00020000u, "get_guest_flags round-trips");
  } else if (errno == ENOTSUP || errno == EOPNOTSUPP) {
    printf("skip xattr persistence checks (fs does not support user.* xattrs)\n");
  } else {
    fprintf(stderr, "FAIL fsetxattr probe failed unexpectedly: %s\n", strerror(errno));
    ++g_failures;
  }

  close(fd);
  unlink(fpath);
  rmdir(dir);
}

}  // namespace

int main() {
  test_err_mapping();
  test_open_flags();
  test_system_tree_read_only();
  test_system_tree_read_only_fd();
  test_filesec_and_dev();
  test_stat_and_rusage();
  test_sealed_volume_and_times();
  test_guest_xattr_metadata();
  if (g_failures) {
    fprintf(stderr, "%d failure(s)\n", g_failures);
    return 1;
  }
  puts("all darwin tests passed");
  return 0;
}
