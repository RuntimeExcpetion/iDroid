// SPDX-License-Identifier: GPL-3.0-or-later

// setattrlist, fsetattrlist, setattrlistat and utimensat, as the superuser and as a user who
// does not own the file. What a Mac's XNU can be asked as well (the order of the checks, the
// buffer's layout, the lookup's options) is in tests/abi/setattrlist.c; here is what needs
// the superuser: owners, and what another user is refused.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>

static int g_dir = -1;

// Darwin bsd/sys/fsctl.h: FSIOC_CAS_BSDFLAGS. Foundation uses the
// descriptor form to start tracking a saved document.
struct cas_flags { uint32_t expected, desired, actual; };
static int compare_flags(int fd, struct cas_flags* flags) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  return syscall(SYS_ffsctl, fd, 0xc00c4114u, flags, 0);
#pragma clang diagnostic pop
}

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      fprintf(stderr, "FAIL %s:%d: %s (errno=%d)\n", __FILE__, __LINE__, #cond, errno); \
      exit(1);                                                               \
    }                                                                        \
  } while (0)

// An APFS volume role query and a private output request observed in the
// guest. A failed lookup must leave the entire caller buffer unchanged.
static void control_targets(const char* dir) {
  char missing[1024];
  snprintf(missing, sizeof missing, "%s/absent", dir);
  uint64_t value = UINT64_MAX;
  const unsigned role = 0x40024a6cu, query = 0x40084a4au;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  CHECK(syscall(SYS_ffsctl, -1, query, &value, 0) == -1 && errno == EBADF);
  CHECK(syscall(SYS_ffsctl, -1, role, &value, 0) == -1 && errno == EBADF);
  CHECK(syscall(SYS_fsctl, missing, query, &value, 0) == -1 && errno == ENOENT);
  CHECK(syscall(SYS_fsctl, missing, role, &value, 0) == -1 && errno == ENOENT);
  snprintf(missing, sizeof missing, "%s/roots/", dir);
  CHECK(syscall(SYS_fsctl, missing, role, &value, 0) == -1 && errno == ENOTDIR);
  CHECK(syscall(SYS_fsctl, missing, query, &value, 0) == -1 && errno == ENOTDIR);
  CHECK(value == UINT64_MAX);
  uint16_t by_path = 0, by_fd = 0;
  CHECK(!syscall(SYS_fsctl, dir, role, &by_path, 0));
  CHECK(!syscall(SYS_ffsctl, g_dir, role, &by_fd, 0));
  CHECK(by_path && by_path == by_fd);

  // The compatibility reply needs no spare fd. Exhaust only the child's
  // table, as in csreplace, and retain the original directory descriptor.
  pid_t child = fork();
  CHECK(child >= 0);
  if (!child) {
    while (dup(g_dir) >= 0) {}
    if (errno != EMFILE) _exit(1);
    if (syscall(SYS_ffsctl, g_dir, query, &value, 0) || value) _exit(2);
    _exit(0);
  }
  int status;
  CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
#pragma clang diagnostic pop
}

// setattrlistat of `common` on `name` in the test's directory: 0 or the errno.
static int set_at(const char* name, attrgroup_t common, void* buf, size_t size, uint32_t options) {
  struct attrlist al = {0};
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.commonattr = common;
  return setattrlistat(g_dir, name, &al, buf, size, options) == 0 ? 0 : errno;
}

static uint32_t document_id(int fd) {
  struct attrlist al = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_FLAGS | ATTR_CMN_DOCUMENT_ID};
  struct { uint32_t len, flags, document; } info;
  CHECK(fgetattrlist(fd, &al, &info, sizeof info, FSOPT_ATTR_CMN_EXTENDED) == 0);
  CHECK(info.len == sizeof info && !!(info.flags & UF_TRACKED) == !!info.document);
  return info.document;
}

// A write-only host inode can still appear in a directory listing. Asking
// for its document ID must not stop the listing when no flags are stored.
static void write_only_document(void) {
  mode_t mask = umask(0444);
  int fd = openat(g_dir, "write-only", O_CREAT | O_EXCL | O_WRONLY, 0600);
  umask(mask);
  CHECK(fd >= 0);
  int dir = openat(g_dir, ".", O_DIRECTORY | O_RDONLY);
  CHECK(dir >= 0);
  struct attrlist al = {.bitmapcount = ATTR_BIT_MAP_COUNT,
                        .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_DOCUMENT_ID};
  struct { uint32_t len; attribute_set_t returned; attrreference_t name; uint32_t doc; char extra[256]; } item;
  CHECK(getattrlistbulk(dir, &al, &item, sizeof item, 0) == 1);
  CHECK((item.returned.commonattr & ATTR_CMN_DOCUMENT_ID) && !item.doc);
  CHECK(getattrlistbulk(dir, &al, &item, sizeof item, 0) == 0);
  CHECK(!document_id(fd));
  CHECK(!close(dir) && !close(fd) && !unlinkat(g_dir, "write-only", 0));
}

static void track_document(void) {
  int fd = openat(g_dir, "tracked", O_CREAT | O_EXCL | O_RDWR, 0600);
  CHECK(fd >= 0 && !document_id(fd));
  struct cas_flags cas = {0, UF_TRACKED, 0};
  CHECK(!compare_flags(fd, &cas) && !cas.actual);
  uint32_t first = document_id(fd);
  CHECK(first && !fchflags(fd, UF_TRACKED | UF_HIDDEN) && document_id(fd) == first);
  // A short buffer must not make an occupied directory appear empty.
  struct attrlist al = {.bitmapcount = ATTR_BIT_MAP_COUNT,
                        .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_DOCUMENT_ID};
  struct { uint32_t len; attribute_set_t returned; attrreference_t name; uint32_t doc; char extra[256]; } item;
  CHECK(getattrlistbulk(g_dir, &al, &item, 8, 0) == -1 && errno == ERANGE);
  CHECK(getattrlistbulk(g_dir, &al, &item, sizeof item, 0) == 1);
  CHECK((item.returned.commonattr & ATTR_CMN_DOCUMENT_ID) && item.doc == first);
  CHECK(getattrlistbulk(g_dir, &al, &item, sizeof item, 0) == 0);
  CHECK(getattrlistbulk(fd, &al, &item, sizeof item, 0) == -1 && errno == ENOTDIR);
  CHECK(!fclonefileat(fd, g_dir, "copy", 0));
  int copy = openat(g_dir, "copy", O_RDONLY);
  CHECK(copy >= 0 && !document_id(copy));
  CHECK(!fchflags(copy, UF_TRACKED));
  uint32_t second = document_id(copy);
  CHECK(second && second != first);
  CHECK(!fchflags(fd, 0) && !document_id(fd));
  CHECK(!fchflags(fd, UF_TRACKED) && document_id(fd) && document_id(fd) != first);
  close(copy);
  close(fd);
  CHECK(!unlinkat(g_dir, "tracked", 0) && !unlinkat(g_dir, "copy", 0));
}

// Replacing the contents of a tracked document keeps the history at the saved
// name. The descriptors stay open so we can also check the old inode.
static void safe_save(void) {
  int a = openat(g_dir, "doc", O_CREAT | O_EXCL | O_RDWR, 0600);
  int b = openat(g_dir, "temp", O_CREAT | O_EXCL | O_RDWR, 0600);
  CHECK(a >= 0 && b >= 0 && !fchflags(a, UF_TRACKED) && !fchflags(b, UF_HIDDEN));
  uint32_t id = document_id(a);
  CHECK(id && !document_id(b));
  CHECK(renameatx_np(g_dir, "temp", g_dir, "doc", RENAME_EXCL) == -1);
  CHECK(document_id(a) == id && !document_id(b));
  CHECK(!renameatx_np(g_dir, "temp", g_dir, "doc", RENAME_SWAP));
  CHECK(document_id(b) == id && !document_id(a));
  struct stat st;
  CHECK(!fstat(b, &st) && st.st_flags == (UF_HIDDEN | UF_TRACKED));
  CHECK(!renameatx_np(g_dir, "temp", g_dir, "doc", 0));
  CHECK(document_id(a) == id && !document_id(b));
  CHECK(!renameatx_np(g_dir, "doc", g_dir, "moved", 0) && document_id(a) == id);
  close(a);
  close(b);
  CHECK(!unlinkat(g_dir, "moved", 0));
}

// A safe save swaps two single-link files. The saved name must keep its
// ID throughout, with the owner and mode of the inode at that name.
static void lookup_race(const char* dir) {
  int a = openat(g_dir, "first", O_CREAT | O_EXCL | O_RDWR, 0600);
  int b = openat(g_dir, "second", O_CREAT | O_EXCL | O_RDWR, 0600);
  CHECK(a >= 0 && b >= 0 && !fchflags(a, UF_TRACKED));
  CHECK(!fchmod(a, 0400) && !fchown(a, 501, 20));
  struct stat sa, sb;
  CHECK(!fstat(a, &sa) && !fstat(b, &sb));
  uint32_t id = document_id(a);
  CHECK(id && !document_id(b));
  char path[1024];
  snprintf(path, sizeof path, "%s/first", dir);
  struct attrlist al = {.bitmapcount = ATTR_BIT_MAP_COUNT,
                        .commonattr = ATTR_CMN_OWNERID | ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK |
                                      ATTR_CMN_FILEID | ATTR_CMN_DOCUMENT_ID};
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (!pid) {
    for (int i = 0; i < 512; ++i)
      if (renameatx_np(g_dir, "first", g_dir, "second", RENAME_SWAP)) _exit(1);
    _exit(0);
  }
  for (int i = 0; i < 512; ++i) {
    struct __attribute__((packed)) { uint32_t len, uid, gid, mode, doc; uint64_t ino; } info;
    CHECK(!getattrlist(path, &al, &info, sizeof info, FSOPT_ATTR_CMN_EXTENDED | FSOPT_NOFOLLOW));
    const struct stat* expected = info.ino == sa.st_ino ? &sa : &sb;
    CHECK(info.doc == id && info.ino == expected->st_ino && info.uid == expected->st_uid &&
          info.gid == expected->st_gid && info.mode == expected->st_mode);
  }
  int status;
  CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
  close(a);
  close(b);
  CHECK(!unlinkat(g_dir, "first", 0) && !unlinkat(g_dir, "second", 0));
}

// What a user who owns nothing here is refused, and the one thing it is not.
static void as_another_user(void) {
  CHECK(setgid(501) == 0 && setuid(501) == 0);
  struct timespec ts[2] = {{1700001000, 0}, {1700001100, 0}};
  uint32_t word = 0600;
  // Times of its choosing are the owner's to set; the current time whoever may write.
  errno = 0;
  CHECK(utimensat(g_dir, "roots", ts, 0) == -1 && errno == EACCES);
  CHECK(utimensat(g_dir, "roots", NULL, 0) == -1 && errno == EACCES);
  CHECK(utimensat(g_dir, "writable", ts, 0) == -1 && errno == EACCES);
  CHECK(utimensat(g_dir, "writable", NULL, 0) == 0);
  CHECK(set_at("writable", ATTR_CMN_ACCESSMASK, &word, 4, 0) == EACCES);
  word = UF_HIDDEN;
  CHECK(set_at("writable", ATTR_CMN_FLAGS, &word, 4, 0) == EPERM);
  int other = openat(g_dir, "writable", O_RDWR);
  struct cas_flags cas = {0, UF_HIDDEN, 0};
  CHECK(other >= 0 && compare_flags(other, &cas) == -1 && errno == EPERM);
  close(other);
  word = 501;
  CHECK(set_at("writable", ATTR_CMN_OWNERID, &word, 4, 0) == EPERM);
  CHECK(set_at("writable", ATTR_CMN_GRPID, &word, 4, 0) == EPERM);
  // What it would not change is not refused.
  word = 0666;
  CHECK(set_at("writable", ATTR_CMN_ACCESSMASK, &word, 4, 0) == 0);
  word = 0;
  CHECK(set_at("writable", ATTR_CMN_OWNERID, &word, 4, 0) == 0);
  // Its own file: the group to its own, not the owner.
  int fd = openat(g_dir, "mine", O_CREAT | O_RDWR, 0644);
  CHECK(fd >= 0);
  close(fd);
  CHECK(utimensat(g_dir, "mine", ts, 0) == 0);
  word = 0;
  CHECK(set_at("mine", ATTR_CMN_OWNERID, &word, 4, 0) == EPERM);
  CHECK(set_at("mine", ATTR_CMN_GRPID, &word, 4, 0) == EPERM);
  word = 0600;
  CHECK(set_at("mine", ATTR_CMN_ACCESSMASK, &word, 4, 0) == 0);
  // Set-group-id only for a group it is in ("theirs" is its own, in the superuser's group).
  word = 02644;
  CHECK(set_at("mine", ATTR_CMN_ACCESSMASK, &word, 4, 0) == 0);
  CHECK(set_at("theirs", ATTR_CMN_ACCESSMASK, &word, 4, 0) == EPERM);
  word = 04644;
  CHECK(set_at("theirs", ATTR_CMN_ACCESSMASK, &word, 4, 0) == 0);
}

int main(void) {
  CHECK(geteuid() == 0);
  char dir[] = "/tmp/setattrlist-XXXXXX";
  CHECK(mkdtemp(dir) != NULL);
  CHECK(chmod(dir, 0777) == 0);
  g_dir = open(dir, O_RDONLY | O_DIRECTORY);
  CHECK(g_dir >= 0);
  char machine[64];
  size_t len = sizeof machine;
  CHECK(!sysctlbyname("hw.machine", machine, &len, NULL, 0));
  int ios = !strncmp(machine, "iPhone", 6) || !strncmp(machine, "iPad", 4);
  if (access("/System/Volumes/Data", F_OK) == 0 || ios) {
    // The test directory is on the Data volume, which assigns and keeps document IDs; the
    // sealed system volume has none, and says so.
    struct attrlist caps = {.bitmapcount = ATTR_BIT_MAP_COUNT,
                            .volattr = ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES};
    struct {
      uint32_t len;
      vol_capabilities_attr_t volume;
    } info;
    CHECK(fgetattrlist(g_dir, &caps, &info, sizeof info, 0) == 0 && info.len == sizeof info);
    CHECK(info.volume.valid[VOL_CAPABILITIES_FORMAT] & VOL_CAP_FMT_DOCUMENT_ID);
    CHECK(info.volume.capabilities[VOL_CAPABILITIES_FORMAT] & VOL_CAP_FMT_DOCUMENT_ID);
    CHECK(getattrlist("/", &caps, &info, sizeof info, 0) == 0 && info.len == sizeof info);
    CHECK(!(info.volume.capabilities[VOL_CAPABILITIES_FORMAT] & VOL_CAP_FMT_DOCUMENT_ID));
    write_only_document();
    track_document();
    safe_save();
    lookup_race(dir);
  }
  struct stat st;

  // What an archive's extraction does (iSH's first run): a directory, then its times.
  struct timespec ts[2] = {{1700000100, 123456789}, {1700000200, 987654321}};
  CHECK(mkdirat(g_dir, "made", 0755) == 0);
  CHECK(utimensat(g_dir, "made", ts, 0) == 0);
  CHECK(fstatat(g_dir, "made", &st, 0) == 0);
  CHECK(st.st_atimespec.tv_sec == 1700000100 && st.st_atimespec.tv_nsec == 123456789);
  CHECK(st.st_mtimespec.tv_sec == 1700000200 && st.st_mtimespec.tv_nsec == 987654321);

  // A link's own times, and its file's left alone.
  int fd = openat(g_dir, "roots", O_CREAT | O_RDWR, 0644);
  CHECK(fd >= 0);
  CHECK(futimens(fd, ts) == 0);
  CHECK(symlinkat("roots", g_dir, "link") == 0);
  struct timespec lts[2] = {{1700000300, 1}, {1700000400, 2}};
  CHECK(utimensat(g_dir, "link", lts, AT_SYMLINK_NOFOLLOW) == 0);
  CHECK(fstatat(g_dir, "link", &st, AT_SYMLINK_NOFOLLOW) == 0);
  CHECK(st.st_mtimespec.tv_sec == 1700000400 && st.st_mtimespec.tv_nsec == 2);
  CHECK(fstat(fd, &st) == 0);
  CHECK(st.st_mtimespec.tv_sec == 1700000200 && st.st_mtimespec.tv_nsec == 987654321);

  // The superuser gives a file away, in one call with its mode and by descriptor.
  struct {
    uint32_t uid, gid, mode;
  } own = {33, 34, 0640};
  CHECK(set_at("roots", ATTR_CMN_OWNERID | ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK, &own, sizeof own, 0) == 0);
  CHECK(fstat(fd, &st) == 0);
  CHECK(st.st_uid == 33 && st.st_gid == 34 && (st.st_mode & 07777) == 0640);
  struct attrlist al = {0};
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.commonattr = ATTR_CMN_GRPID;
  uint32_t word = 35;
  CHECK(fsetattrlist(fd, &al, &word, 4, 0) == 0);
  CHECK(fstat(fd, &st) == 0);
  CHECK(st.st_uid == 33 && st.st_gid == 35);
  own.uid = own.gid = 0;
  own.mode = 0644;
  CHECK(set_at("roots", ATTR_CMN_OWNERID | ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK, &own, sizeof own, 0) == 0);
  CHECK(fstat(fd, &st) == 0);
  CHECK(st.st_uid == 0 && st.st_gid == 0 && (st.st_mode & 07777) == 0644);
  // A new owner takes the set-id bits away, unless the call gives the mode as well.
  CHECK(fchmod(fd, 06755) == 0);
  word = 33;
  CHECK(set_at("roots", ATTR_CMN_OWNERID, &word, 4, 0) == 0);
  CHECK(fstat(fd, &st) == 0 && st.st_uid == 33 && (st.st_mode & 07777) == 0755);
  own.uid = own.gid = 0;
  own.mode = 06755;
  CHECK(set_at("roots", ATTR_CMN_OWNERID | ATTR_CMN_GRPID | ATTR_CMN_ACCESSMASK, &own, sizeof own, 0) == 0);
  CHECK(fstat(fd, &st) == 0 && st.st_uid == 0 && (st.st_mode & 07777) == 06755);
  CHECK(fchmod(fd, 0644) == 0);
  word = 35;
  // A link's owner is not kept, and giving it one is not an error.
  CHECK(set_at("link", ATTR_CMN_OWNERID, &word, 4, FSOPT_NOFOLLOW) == 0);
  CHECK(fstat(fd, &st) == 0 && st.st_uid == 0);
  // A flag of the superuser's.
  word = SF_ARCHIVED | UF_HIDDEN;
  CHECK(set_at("roots", ATTR_CMN_FLAGS, &word, 4, 0) == 0);
  CHECK(fstat(fd, &st) == 0 && st.st_flags == (SF_ARCHIVED | UF_HIDDEN));
  control_targets(dir);
  // A stale comparison returns the current flags, leaving the file alone.
  struct cas_flags cas = {0, UF_HIDDEN, 0};
  CHECK(compare_flags(fd, &cas) == 0 && cas.actual == word);
  CHECK(fstat(fd, &st) == 0 && st.st_flags == word);
  cas.expected = word;
  cas.actual = 0;
  CHECK(compare_flags(fd, &cas) == 0 && cas.actual == word);
  CHECK(fstat(fd, &st) == 0 && st.st_flags == UF_HIDDEN);
  word = 0;
  CHECK(set_at("roots", ATTR_CMN_FLAGS, &word, 4, 0) == 0);
  close(fd);

  fd = openat(g_dir, "theirs", O_CREAT | O_RDWR, 0644);
  CHECK(fd >= 0 && fchown(fd, 501, 0) == 0);
  close(fd);
  fd = openat(g_dir, "writable", O_CREAT | O_RDWR, 0666);
  CHECK(fd >= 0 && fchmod(fd, 0666) == 0);
  close(fd);
  fflush(NULL);
  pid_t pid = fork();
  CHECK(pid >= 0);
  if (pid == 0) {
    as_another_user();
    _exit(0);
  }
  int status = 0;
  CHECK(waitpid(pid, &status, 0) == pid);
  CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);

  unlinkat(g_dir, "mine", 0);
  unlinkat(g_dir, "theirs", 0);
  unlinkat(g_dir, "writable", 0);
  unlinkat(g_dir, "link", 0);
  unlinkat(g_dir, "roots", 0);
  unlinkat(g_dir, "made", AT_REMOVEDIR);
  close(g_dir);
  rmdir(dir);
  printf("done\n");
  return 0;
}
