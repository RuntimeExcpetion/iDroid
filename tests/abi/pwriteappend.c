// SPDX-License-Identifier: GPL-3.0-or-later
// Backpatch a log header through an append descriptor, then append through its duplicate.
#include <fcntl.h>
#include <stdlib.h>
#include <sys/uio.h>

#include "abi.h"

int main(void) {
  char name[] = "/tmp/pwriteappend.XXXXXX";
  int fd = mkstemp(name);
  if (fd < 0 || unlink(name) || fcntl(fd, F_SETFL, O_APPEND) || write(fd, "....log", 7) != 7)
    return 1;
  int other = dup(fd);
  if (other < 0 || lseek(fd, 1, SEEK_SET) != 1) return 1;
  REC("scalar", "%zd", pwrite(fd, "AB", 2, 0));
  struct iovec parts[] = {{"C", 1}, {"D", 1}};
  REC("vector", "%zd", pwritev(other, parts, 2, 2));
  REC("position", "%lld", (long long)lseek(fd, 0, SEEK_CUR));
  REC("append", "%d", !!(fcntl(other, F_GETFL) & O_APPEND));
  if (write(other, "!", 1) != 1) return 1;
  char buf[32] = {0};
  ssize_t n = pread(fd, buf, sizeof buf - 1, 0);
  REC("file", "%zd %s", n, buf);
  close(other);
  close(fd);
  ABI_END();
  return 0;
}
