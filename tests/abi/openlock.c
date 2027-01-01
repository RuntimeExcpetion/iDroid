// SPDX-License-Identifier: GPL-3.0-or-later
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "abi.h"

static void attempt(const char *key, const char *name, int flags) {
  int fd = open(name, O_RDWR | O_NONBLOCK | flags);
  REC(key, "opened %d errno %d", fd >= 0, fd < 0 ? errno : 0);
  if (fd >= 0) close(fd);
}

// A file never locked before, after the process that mapped it is gone (with memory to take apart).
// Before main maps a locked one: a child would have that mapping too.
static int first_lock(void) {
  char fresh[] = "/tmp/openlock.XXXXXX";
  int fd = mkstemp(fresh), status;
  if (fd < 0 || write(fd, "abc", 3) != 3) return 1;
  pid_t child = fork();
  if (child == 0) {
    enum { kSize = 64 << 20 };
    char *much = mmap(NULL, kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (much == MAP_FAILED || mmap(NULL, getpagesize(), PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED) _exit(1);
    for (int i = 0; i < kSize; i += 4096) much[i] = 1;
    _exit(0);
  }
  if (child < 0 || waitpid(child, &status, 0) != child || status) return 1;
  if (flock(fd, LOCK_EX | LOCK_NB)) return 1;
  close(fd);
  attempt("mapped by one that is gone, then locked", fresh, O_EXLOCK);
  unlink(fresh);
  return 0;
}

int main(void) {
  if (first_lock()) return 1;
  char name[] = "/tmp/openlock.XXXXXX";
  int fd = mkstemp(name);
  if (fd < 0 || write(fd, "abc", 3) != 3) return 1;
  close(fd);
  int reader = open(name, O_RDONLY | O_SHLOCK | O_NONBLOCK);
  if (reader < 0) return 1;
  attempt("another reader", name, O_SHLOCK);
  attempt("exclusive", name, O_EXLOCK);
  attempt("exclusive truncate", name, O_EXLOCK | O_TRUNC);
  struct stat st;
  if (fstat(reader, &st)) return 1;
  REC("length", "%lld", (long long)st.st_size);
  void *map = mmap(NULL, getpagesize(), PROT_READ, MAP_SHARED, reader, 0);
  if (map == MAP_FAILED) return 1;
  int retained = dup(reader);
  if (retained < 0) return 1;
  close(reader);
  attempt("mapped with duplicate", name, O_EXLOCK);
  close(retained);
  if (*(volatile char *)map != 'a') return 1;
  attempt("mapped after last close", name, O_EXLOCK);
  if (munmap(map, getpagesize())) return 1;
  int writer = open(name, O_RDWR | O_EXLOCK | O_NONBLOCK);
  if (writer < 0) return 1;
  attempt("reader during write", name, O_SHLOCK);
  int alias = dup(writer);
  close(writer);
  attempt("writer still open", name, O_EXLOCK);
  close(alias);
  attempt("last close", name, O_EXLOCK);
  // A lock taken after the file was mapped, by a process that is gone.
  pid_t child = fork();
  if (child == 0) {
    fd = open(name, O_RDWR);
    if (fd < 0 || mmap(NULL, getpagesize(), PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED) _exit(1);
    _exit(flock(fd, LOCK_EX | LOCK_NB) ? 1 : 0);
  }
  int status;
  if (child < 0 || waitpid(child, &status, 0) != child || status) return 1;
  attempt("mapped, locked and exited", name, O_EXLOCK);
  // The same, locked by another process through the descriptor both have.
  int go[2];
  fd = open(name, O_RDWR);
  if (fd < 0 || pipe(go)) return 1;
  child = fork();
  if (child == 0) {
    char c;
    if (mmap(NULL, getpagesize(), PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED) _exit(1);
    _exit(read(go[0], &c, 1) != 1);
  }
  if (child < 0 || flock(fd, LOCK_EX | LOCK_NB) || write(go[1], "x", 1) != 1) return 1;
  if (waitpid(child, &status, 0) != child || status) return 1;
  close(fd);
  attempt("mapped by one, locked by another", name, O_EXLOCK);
  fd = open(name, O_RDONLY | O_EXLOCK | O_NONBLOCK | O_TRUNC);
  if (fd < 0 || fstat(fd, &st)) return 1;
  REC("truncate after release", "length %lld readonly %d", (long long)st.st_size,
      (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY);
  close(fd);
  fd = open("/tmp", O_RDONLY | O_EXLOCK | O_NONBLOCK | O_TRUNC);
  REC("directory", "opened %d errno %d", fd >= 0, fd < 0 ? errno : 0);
  if (fd >= 0) close(fd);
  unlink(name);
  ABI_END();
  return 0;
}
