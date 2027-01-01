// SPDX-License-Identifier: GPL-3.0-or-later
// open(2) of /.vol/FSID/OBJID[/NAME...] reaches the object with that id, whatever has its name.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(cond, fmt, ...) do { \
  if (!(cond)) { \
    fprintf(stderr, "FAIL line %d: " fmt " (errno=%d %s)\n", __LINE__, ##__VA_ARGS__, errno, strerror(errno)); \
    exit(1); \
  } \
} while (0)

// /.vol/FSID/OBJID, alone or with a name after it, while the object trades names with another:
// what is opened, or emptied, is the object's, or nothing.
struct SwapArgs {
  const char *a, *b;
  _Atomic int stop, swaps, error;
};

static void* swap_names(void* arg) {
  struct SwapArgs* s = (struct SwapArgs*)arg;
  while (!atomic_load(&s->stop)) {
    if (renamex_np(s->a, s->b, RENAME_SWAP)) atomic_store(&s->error, errno);
    else atomic_fetch_add(&s->swaps, 1);
  }
  return NULL;
}

int main(void) {
  char dir[] = "/private/var/tmp/volfsopen.XXXXXX";
  CHECK(mkdtemp(dir) != NULL, "race mkdtemp");
  char name[2][128], sub[2][128], in[2][160], id[96];
  int keep[2];
  struct stat file[2], inner[2], folder;
  for (int i = 0; i < 2; ++i) {
    snprintf(name[i], sizeof name[i], "%s/file%d", dir, i);
    snprintf(sub[i], sizeof sub[i], "%s/dir%d", dir, i);
    snprintf(in[i], sizeof in[i], "%s/in", sub[i]);
    keep[i] = open(name[i], O_CREAT | O_RDWR, 0644);
    CHECK(keep[i] >= 0 && write(keep[i], "x", 1) == 1 && fstat(keep[i], &file[i]) == 0, "race file");
    CHECK(mkdir(sub[i], 0755) == 0, "race dir");
    int fd = open(in[i], O_CREAT | O_WRONLY, 0644);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1 && fstat(fd, &inner[i]) == 0, "race inner");
    close(fd);
  }
  CHECK(stat(sub[0], &folder) == 0, "race stat dir");
  static const char* const kRest[] = {"", "/in", "//./in", "/new"};
  for (int form = 0; form < 4; ++form) {
    const int inside = form != 0, creates = form == 3;
    struct SwapArgs sa = {inside ? sub[0] : name[0], inside ? sub[1] : name[1], 0, 0, 0};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, swap_names, &sa) == 0, "race thread");
    const struct stat* named = inside ? &folder : &file[0];
    snprintf(id, sizeof id, "/.vol/%d/%llu%s", (int)named->st_dev, (unsigned long long)named->st_ino, kRest[form]);
    while (!atomic_load(&sa.swaps) && !atomic_load(&sa.error)) sched_yield();
    const int before = atomic_load(&sa.swaps);
    int opened = 0, wrong = 0, odd = 0;
    // Every open may meet a swap: then more are made, until one gets through.
    for (int i = 0; i < 500 || (!opened && i < 20000); ++i) {
      int fd = open(id, O_RDWR | (creates ? O_CREAT : O_TRUNC), 0644);
      struct stat st;
      if (fd < 0) { odd += errno != ENOENT; continue; }
      ++opened;
      wrong += fstat(fd, &st) != 0 || (!creates && st.st_ino != (inside ? inner[0].st_ino : file[0].st_ino));
      close(fd);
    }
    const int during = atomic_load(&sa.swaps) - before;
    atomic_store(&sa.stop, 1);
    pthread_join(th, NULL);
    printf("form=%d opened=%d wrong=%d odd=%d swaps=%d\n", form, opened, wrong, odd, during);
    CHECK(during > 0 && !sa.error, "race form=%d: swaps=%d error=%d", form, during, sa.error);
    CHECK(opened > 0 && !wrong && !odd, "race form=%d", form);
  }
  // The same while a link to the other file or folder has the name now and then.
  for (int form = 0; form < 4; ++form) {
    const int inside = form != 0, creates = form == 3;
    char link[128];
    snprintf(link, sizeof link, "%s/link", dir);
    struct stat at;
    const int now = stat(sub[0], &at) == 0 && at.st_ino == folder.st_ino ? 0 : 1;  // the folder's name
    const int fnow = stat(name[0], &at) == 0 && at.st_ino == file[0].st_ino ? 0 : 1;
    CHECK(symlink(inside ? sub[1 - now] : name[1 - fnow], link) == 0, "race symlink");
    struct SwapArgs sa = {inside ? sub[now] : name[fnow], link, 0, 0, 0};
    pthread_t th;
    CHECK(pthread_create(&th, NULL, swap_names, &sa) == 0, "race thread");
    const struct stat* named = inside ? &folder : &file[0];
    snprintf(id, sizeof id, "/.vol/%d/%llu%s", (int)named->st_dev, (unsigned long long)named->st_ino, kRest[form]);
    while (!atomic_load(&sa.swaps) && !atomic_load(&sa.error)) sched_yield();
    const int before = atomic_load(&sa.swaps);
    int opened = 0, wrong = 0, odd = 0;
    // Every open may meet a swap: then more are made, until one gets through.
    for (int i = 0; i < 500 || (!opened && i < 20000); ++i) {
      int fd = open(id, O_RDWR | (creates ? O_CREAT : O_TRUNC), 0644);
      struct stat st;
      if (fd < 0) { odd += errno != ENOENT; continue; }
      ++opened;
      wrong += fstat(fd, &st) != 0 || (!creates && st.st_ino != (inside ? inner[0].st_ino : file[0].st_ino));
      close(fd);
    }
    const int during = atomic_load(&sa.swaps) - before;
    atomic_store(&sa.stop, 1);
    pthread_join(th, NULL);
    printf("link form=%d opened=%d wrong=%d odd=%d swaps=%d\n", form, opened, wrong, odd, during);
    CHECK(during > 0 && !sa.error, "race link form=%d: swaps=%d error=%d", form, during, sa.error);
    CHECK(opened > 0 && !wrong && !odd, "race link form=%d", form);
    if (lstat(link, &at) == 0 && !S_ISLNK(at.st_mode))
      CHECK(renamex_np(link, inside ? sub[now] : name[fnow], RENAME_SWAP) == 0, "race swap back");
    unlink(link);
  }
  // Only what the ids name was changed.
  for (int i = 0; i < 2; ++i) {
    struct stat st, at;
    char made[160];
    CHECK(stat(sub[i], &at) == 0 && stat(in[i], &st) == 0, "race stat after");
    const int is_named = at.st_ino == folder.st_ino;
    CHECK(st.st_size == !is_named, "race: a file of the %s folder has %lld bytes",
          is_named ? "named" : "other", (long long)st.st_size);
    snprintf(made, sizeof made, "%s/new", sub[i]);
    CHECK((unlink(made) == 0) == is_named, "race: the %s folder's new file", is_named ? "named" : "other");
  }
  // Links and ".." after an id lead where they do in any path; a link's own id is the link.
  {
    char link[128], text[160], buf[160];
    struct stat st, lst;
    snprintf(link, sizeof link, "%s/dir0/out", dir);
    CHECK(stat(sub[0], &folder) == 0 && stat(in[1], &inner[1]) == 0 && symlink("../dir1/in", link) == 0 && lstat(link, &lst) == 0,
          "volfs links");
    static const char* const kWays[] = {"/out", "/../dir1/in", "/./../dir0/out"};
    for (int i = 0; i < 3; ++i) {
      snprintf(id, sizeof id, "/.vol/%d/%llu%s", (int)folder.st_dev, (unsigned long long)folder.st_ino, kWays[i]);
      int fd = open(id, O_RDONLY);
      CHECK(fd >= 0 && fstat(fd, &st) == 0 && st.st_ino == inner[1].st_ino, "volfs %s", kWays[i]);
      close(fd);
    }
    snprintf(id, sizeof id, "/.vol/%d/%llu/out", (int)folder.st_dev, (unsigned long long)folder.st_ino);
    CHECK(open(id, O_RDONLY | O_NOFOLLOW) < 0 && errno == ELOOP, "volfs link below, O_NOFOLLOW");
    snprintf(id, sizeof id, "/.vol/%d/%llu", (int)lst.st_dev, (unsigned long long)lst.st_ino);
    int fd = open(id, O_RDONLY);
    CHECK(fd >= 0 && fstat(fd, &st) == 0 && st.st_ino == inner[1].st_ino, "volfs of a link follows it");
    close(fd);
    CHECK(open(id, O_RDONLY | O_NOFOLLOW) < 0 && errno == ELOOP, "volfs of a link, O_NOFOLLOW");
    fd = open(id, O_RDONLY | O_SYMLINK);
    CHECK(fd >= 0 && fstat(fd, &st) == 0 && st.st_ino == lst.st_ino && S_ISLNK(st.st_mode), "volfs of a link, O_SYMLINK");
    snprintf(text, sizeof text, "../dir1/in");
    ssize_t n = freadlink(fd, buf, sizeof buf);
    CHECK(n == (ssize_t)strlen(text) && !memcmp(buf, text, n), "volfs of a link, its target");
    close(fd);
    static const struct { const char* way; int err; } kNot[] = {{"/none/../in", ENOENT}, {"/in/../in", ENOTDIR}, {"/in/.", ENOTDIR}, {"/new/.", ENOENT}};
    for (int i = 0; i < 4; ++i) {
      snprintf(id, sizeof id, "/.vol/%d/%llu%s", (int)folder.st_dev, (unsigned long long)folder.st_ino, kNot[i].way);
      CHECK(open(id, i == 3 ? O_RDWR | O_CREAT : O_RDONLY, 0644) < 0 && errno == kNot[i].err, "volfs %s errno=%d", kNot[i].way, errno);
    }
    CHECK(unlink(link) == 0, "volfs unlink link");
  }
  struct stat other;
  CHECK(fstat(keep[1], &other) == 0 && other.st_size == 1, "race: the other file was emptied");
  for (int i = 0; i < 2; ++i) {
    close(keep[i]);
    unlink(name[i]);
    unlink(in[i]);
    rmdir(sub[i]);
  }
  rmdir(dir);
  puts("done");
  return 0;
}
