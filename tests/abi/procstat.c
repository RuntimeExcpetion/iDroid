// SPDX-License-Identifier: GPL-3.0-or-later

// proc_info tells of a file what stat does: the one mapped at an address
// (PROC_PIDREGIONPATHINFO), the current directory (PROC_PIDVNODEPATHINFO) and the one behind a
// descriptor (PROC_PIDFDVNODEINFO, PROC_PIDFDVNODEPATHINFO). A program that wants to know
// whether another process runs a certain file compares the device and the inode of both.
//
// The iOS SDK has neither <libproc.h> nor <sys/proc_info.h>: the flavor numbers and the
// offsets of the fields read are those of XNU's bsd/sys/proc_info.h.
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "abi.h"

extern int proc_pidinfo(int pid, int flavor, uint64_t arg, void* buffer, int buffersize);
extern int proc_pidfdinfo(int pid, int fd, int flavor, void* buffer, int buffersize);

enum {
  PIDVNODEPATHINFO = 9, PIDREGIONPATHINFO = 8, FDVNODEINFO = 1, FDVNODEPATHINFO = 2,
  REGIONINFO_SIZE = 96, FILEINFO_SIZE = 24, VNODE_INFO_SIZE = 152, PATH_SIZE = 1024,
};

static uint64_t field(const uint8_t* b, int off, int size) {
  uint64_t v = 0;
  memcpy(&v, b + off, (size_t)size);
  return v;
}

// struct vinfo_stat at v: which of its fields are not stat's.
static void same(const char* what, const uint8_t* v, const struct stat* st) {
  const struct { const char* name; int off, size; uint64_t want; } f[] = {
    {"dev", 0, 4, (uint32_t)st->st_dev},
    {"mode", 4, 2, st->st_mode},
    {"nlink", 6, 2, st->st_nlink},
    {"ino", 8, 8, st->st_ino},
    {"uid", 16, 4, st->st_uid},
    {"gid", 20, 4, st->st_gid},
    {"mtime", 40, 8, (uint64_t)st->st_mtimespec.tv_sec},
    {"mtimensec", 48, 8, (uint64_t)st->st_mtimespec.tv_nsec},
    {"ctime", 56, 8, (uint64_t)st->st_ctimespec.tv_sec},
    {"birthtime", 72, 8, (uint64_t)st->st_birthtimespec.tv_sec},
    {"size", 88, 8, (uint64_t)st->st_size},
    {"flags", 108, 4, st->st_flags},
    {"rdev", 116, 4, (uint32_t)st->st_rdev},
  };
  char differ[256] = "";
  for (size_t i = 0; i < sizeof f / sizeof *f; ++i)
    if (field(v, f[i].off, f[i].size) != f[i].want) {
      strlcat(differ, " ", sizeof differ);
      strlcat(differ, f[i].name, sizeof differ);
    }
  char key[96];
  snprintf(key, sizeof key, "%s, not as stat's", what);
  REC(key, "%s", *differ ? differ + 1 : "nothing");
}

static void region(const char* what, const void* address) {
  uint8_t b[REGIONINFO_SIZE + VNODE_INFO_SIZE + PATH_SIZE] = {0};
  struct stat st;
  int n = proc_pidinfo(getpid(), PIDREGIONPATHINFO, (uint64_t)address, b, sizeof b);
  const char* path = (const char*)b + REGIONINFO_SIZE + VNODE_INFO_SIZE;
  char key[96];
  snprintf(key, sizeof key, "%s, size and whether its path is there", what);
  int there = path[0] == '/' && !stat(path, &st);
  REC(key, "%d, %d", n, there);
  if (there) same(what, b + REGIONINFO_SIZE, &st);
}

static void directory(const char* what, const char* path) {
  uint8_t b[2 * (VNODE_INFO_SIZE + PATH_SIZE)] = {0};
  struct stat st;
  int home = open(".", O_RDONLY);
  if (chdir(path) || stat(".", &st)) return;
  int n = proc_pidinfo(getpid(), PIDVNODEPATHINFO, 0, b, sizeof b);
  if (fchdir(home)) return;
  close(home);
  char key[96];
  snprintf(key, sizeof key, "%s, size", what);
  REC(key, "%d", n);
  same(what, b, &st);
}

static void descriptor(const char* what, const char* path) {
  uint8_t b[FILEINFO_SIZE + VNODE_INFO_SIZE + PATH_SIZE] = {0};
  struct stat st;
  int fd = open(path, O_RDONLY);
  if (fd < 0 || stat(path, &st)) return;
  char key[96];
  int n = proc_pidfdinfo(getpid(), fd, FDVNODEINFO, b, FILEINFO_SIZE + VNODE_INFO_SIZE);
  snprintf(key, sizeof key, "%s, without its path", what);
  same(key, b + FILEINFO_SIZE, &st);
  memset(b, 0, sizeof b);
  int with = proc_pidfdinfo(getpid(), fd, FDVNODEPATHINFO, b, sizeof b);
  same(what, b + FILEINFO_SIZE, &st);
  snprintf(key, sizeof key, "%s, sizes", what);
  REC(key, "%d %d", n, with);
  close(fd);
}

// A file with no name left, by a descriptor of this process and by a child's, while another
// file has the name Linux gives it from then on.
static void unlinked(const char* file) {
  uint8_t b[FILEINFO_SIZE + VNODE_INFO_SIZE] = {0};
  char other[96], c;
  int ends[2];
  struct stat st;
  snprintf(other, sizeof other, "%s (deleted)", file);
  int fd = open(file, O_RDONLY), ofd = open(other, O_CREAT | O_RDWR, 0600);
  if (fd < 0 || ofd < 0 || chmod(other, 0640) || unlink(file) || fstat(fd, &st) || pipe(ends)) return;
  close(ofd);
  int n = proc_pidfdinfo(getpid(), fd, FDVNODEINFO, b, sizeof b);
  REC("an unlinked file, size", "%d", n);
  same("an unlinked file", b + FILEINFO_SIZE, &st);
  pid_t child = fork();
  if (child == 0) {
    close(ends[1]);
    _exit(read(ends[0], &c, 1) != 0);  // until the parent is done
  }
  memset(b, 0, sizeof b);
  n = proc_pidfdinfo(child, fd, FDVNODEINFO, b, sizeof b);
  REC("an unlinked file of a child, size", "%d", n);
  same("an unlinked file of a child", b + FILEINFO_SIZE, &st);
  close(ends[0]);
  close(ends[1]);
  waitpid(child, NULL, 0);
  close(fd);
  unlink(other);
}

int main(int argc, char** argv) {
  (void)argc, (void)argv;
  char dir[] = "/tmp/abi-procstat-XXXXXX", file[64];
  if (!mkdtemp(dir)) return 1;
  snprintf(file, sizeof file, "%s/f", dir);
  int fd = open(file, O_CREAT | O_RDWR, 0644);
  if (fd < 0 || write(fd, "x", 1) != 1) return 1;
  close(fd);
  // What the host's own file has otherwise: a mode without the owner's right to write, a flag.
  if (chflags(file, UF_NODUMP) || chmod(file, 0444) || chmod(dir, 0750)) return 1;

  region("the program", (const void*)main);
  directory("the directory /", "/");
  directory("a directory", dir);
  descriptor("a file", file);
  descriptor("a file of the system", "/usr/lib/dyld");
  descriptor("the directory / opened", "/");
  descriptor("/dev/null", "/dev/null");

  unlinked(file);

  chflags(file, 0);
  unlink(file);
  rmdir(dir);
  ABI_END();
  return 0;
}
