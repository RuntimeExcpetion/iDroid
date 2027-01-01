// SPDX-License-Identifier: GPL-3.0-or-later

// A file renamed to another spelling of its own name ("é" as one character, or as an "e" and an
// accent) keeps the one it has. XNU finds one file for both names, and on a volume that minds
// case, as iOS's do, it then does nothing (renameat_internal in bsd/vfs/vfs_syscalls.c).
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define NFC "caf\xc3\xa9"
#define NFD "cafe\xcc\x81"

static int failures;
static char dir[] = "/tmp/renamespelling.XXXXXX";

static void check(int ok, const char* what) {
  if (!ok) ++failures;
  fprintf(ok ? stdout : stderr, "%s %s\n", ok ? "ok  " : "FAIL", what);
}

// Whether the directory lists exactly these names (b may be null), byte for byte.
static int lists(const char* path, const char* a, const char* b) {
  DIR* d = opendir(path);
  int n = 0, found = 0;
  for (struct dirent* e; d && (e = readdir(d));) {
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    ++n;
    found += !strcmp(e->d_name, a) || (b && !strcmp(e->d_name, b));
  }
  if (d) closedir(d);
  return n == found && n == 1 + !!b;
}

static ino_t make(const char* name) {
  struct stat st;
  int fd = open(name, O_CREAT | O_EXCL | O_WRONLY, 0644);
  if (fd < 0 || fstat(fd, &st)) {
    fprintf(stderr, "FAIL make %s: %d\n", name, errno);
    exit(1);
  }
  close(fd);
  return st.st_ino;
}

static int is(const char* name, ino_t ino) {
  struct stat st;
  return !lstat(name, &st) && st.st_ino == ino;
}

static int fails(int r, int with) { return r == -1 && errno == with; }

int main(void) {
  if (!mkdtemp(dir) || chdir(dir)) return 1;

  ino_t f = make(NFC);
  check(!rename(NFC, NFD) && lists(".", NFC, NULL) && is(NFD, f), "a file keeps its spelling");
  check(!rename(NFD, NFC) && lists(".", NFC, NULL), "named by the other one, too");
  check(!rename(NFC, NFC) && lists(".", NFC, NULL), "a file renamed to its own name");
  check(!renameatx_np(AT_FDCWD, NFC, AT_FDCWD, NFD, RENAME_NOFOLLOW_ANY) && lists(".", NFC, NULL), "by renameatx_np");
  check(fails(renamex_np(NFC, NFD, RENAME_EXCL), EEXIST) && lists(".", NFC, NULL), "RENAME_EXCL: it is there already");
  check(!renamex_np(NFC, NFD, RENAME_SWAP) && lists(".", NFC, NULL), "RENAME_SWAP with itself");
  check(fails(link(NFC, NFD), EEXIST) && lists(".", NFC, NULL), "no hard link beside itself");
  // By way of a third name the spelling does change.
  check(!rename(NFC, "third") && !rename("third", NFD) && lists(".", NFD, NULL) && is(NFC, f), "by way of a third name");

  // Another file is replaced, or swapped with, under the spelling it has.
  ino_t other = make("other");
  check(fails(renamex_np("other", NFC, RENAME_EXCL), EEXIST), "RENAME_EXCL onto another file");
  check(!renamex_np("other", NFC, RENAME_SWAP) && is("other", f) && is(NFD, other) && lists(".", NFD, "other"),
        "RENAME_SWAP with another file");
  check(!rename("other", NFC) && lists(".", NFD, NULL) && is(NFD, f), "another file is replaced");
  check(fails(rename("missing", NFC), ENOENT) && lists(".", NFD, NULL), "a source that is not there");
  check(!unlink(NFC) && fails(rename(NFC, NFD), ENOENT), "nor under either spelling");

  // A directory, and a file in one whose name is spelled another way.
  check(!mkdir(NFC, 0755) && !mkdir(NFC "/" NFC, 0755), "make directories");
  check(!rename(NFC, NFD "/") && !rename(NFC "/" NFC, NFD "/" NFD) && lists(".", NFC, NULL) && lists(NFD, NFC, NULL),
        "directories keep theirs");
  int fd = open(NFD, O_RDONLY | O_DIRECTORY);
  check(fd >= 0 && !renameat(fd, NFC, fd, NFD) && lists(NFC, NFC, NULL), "by renameat");
  close(fd);
  check(!rmdir(NFD "/" NFD) && !rmdir(NFD), "remove them");

  if (chdir("/") || rmdir(dir)) check(0, "the directory is empty again");
  if (failures) return 1;
  printf("done\n");
  return 0;
}
