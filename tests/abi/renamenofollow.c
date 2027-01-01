// SPDX-License-Identifier: GPL-3.0-or-later
// A symlink in either parent path must stop a restricted rename before it moves the file.
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>

#include "abi.h"

static void move(const char* key, const char* from, const char* to) {
  int result = renameatx_np(AT_FDCWD, from, AT_FDCWD, to, RENAME_NOFOLLOW_ANY);
  int error = result < 0 ? errno : 0;
  REC(key, "result %d errno %d source %d destination %d", result, error,
      access("dir/a", F_OK) == 0, access("dir/b", F_OK) == 0);
}

int main(void) {
  char root[] = "/tmp/renamenofollow.XXXXXX";
  if (!mkdtemp(root) || chdir(root) || mkdir("dir", 0700) || symlink("dir", "link")) return 1;
  int fd = open("dir/a", O_CREAT | O_EXCL | O_WRONLY, 0600);
  if (fd < 0) return 1;
  close(fd);
  move("source link", "link/a", "dir/b");
  move("destination link", "dir/a", "link/b");
  move("plain", "dir/a", "dir/b");
  unlink("dir/a");
  unlink("dir/b");
  unlink("link");
  rmdir("dir");
  chdir("/");
  rmdir(root);
  ABI_END();
  return 0;
}
