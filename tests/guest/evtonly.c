// SPDX-License-Identifier: GPL-3.0-or-later

// A descriptor opened with O_EVTONLY is an ordinary one: iCloud Drive's bird locks a folder
// through it, and Spotlight lists folders through it.
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/attr.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
  const char *dir = "/private/var/tmp/evtonly", *file = "/private/var/tmp/evtonly/file", *alias = "/private/var/tmp/evtonly/link";
  unlink(file);
  unlink(alias);
  rmdir(dir);
  assert(!mkdir(dir, 0755));
  int fd = open(file, O_CREAT | O_EXCL | O_WRONLY, 0644);
  assert(fd >= 0 && write(fd, "abc", 3) == 3 && !close(fd));

  fd = open(dir, O_EVTONLY | O_NOFOLLOW | O_NONBLOCK);
  assert(fd >= 0 && !flock(fd, LOCK_EX | LOCK_NB));
  // Another open file cannot have the lock: it is a real one.
  const int other = open(dir, O_RDONLY);
  assert(other >= 0 && flock(other, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK);
  assert(!close(other));

  struct attrlist want = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME};
  char buf[1024];
  assert(getattrlistbulk(fd, &want, buf, sizeof buf, 0) == 1);
  assert(!close(fd));
  fd = open(dir, O_EVTONLY);
  DIR* list = fdopendir(fd);
  int entries = 0;
  assert(list);
  while (readdir(list)) ++entries;
  assert(entries == 3 && !closedir(list));

  fd = open(file, O_EVTONLY);
  assert(fd >= 0 && read(fd, buf, sizeof buf) == 3 && write(fd, "x", 1) == -1 && errno == EBADF);
  assert(!close(fd));
  assert(!symlink("file", alias));
  assert(open(alias, O_EVTONLY | O_NOFOLLOW) == -1 && errno == ELOOP);

  assert(!unlink(alias) && !unlink(file) && !rmdir(dir));
  puts("done");
  return 0;
}
