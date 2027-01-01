// SPDX-License-Identifier: GPL-3.0-or-later

// clonefile of a file and of a directory tree (how the system apps are installed), and
// the extended stat.
#include <errno.h>
#include <fcntl.h>
#include <removefile.h>
#include <stdio.h>
#include <string.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

int main(void) {
  removefile("/tmp/clone-test", NULL, REMOVEFILE_RECURSIVE);
  int bad = 0;
  mkdir("/tmp/clone-test", 0755);
  mkdir("/tmp/clone-test/src", 0750);
  mkdir("/tmp/clone-test/src/sub", 0700);
  int f = open("/tmp/clone-test/src/sub/file", O_CREAT | O_WRONLY, 0640);
  static char data[300000];
  memset(data, 'x', sizeof data);
  write(f, data, sizeof data);
  struct timeval times[] = {{1234567890, 1000}, {1334567890, 2000}};
  bad += futimes(f, times) != 0;
  close(f);
  symlink("sub/file", "/tmp/clone-test/src/link");

  // A staged bundle can contain nested extensions alongside ordinary files.
  bad += mkdir("/tmp/clone-test/src/PlugIns", 0755) != 0;
  bad += mkdir("/tmp/clone-test/src/PlugIns/Widget.appex", 0755) != 0;
  bad += mkdir("/tmp/clone-test/src/PlugIns/Widget.appex/Resources", 0755) != 0;
  f = open("/tmp/clone-test/src/PlugIns/Widget.appex/Resources/title", O_CREAT | O_WRONLY, 0644);
  bad += f < 0 || write(f, "Title", 5) != 5;
  if (f >= 0) close(f);

  int r = clonefile("/tmp/clone-test/src", "/tmp/clone-test/dst", 0);
  struct stat a, b;
  stat("/tmp/clone-test/src/sub/file", &a);
  int rs = stat("/tmp/clone-test/dst/sub/file", &b);
  bad += rs || b.st_atime != times[0].tv_sec || b.st_atimespec.tv_nsec != times[0].tv_usec * 1000 ||
         b.st_mtime != times[1].tv_sec || b.st_mtimespec.tv_nsec != times[1].tv_usec * 1000;
  char target[64] = {0};
  readlink("/tmp/clone-test/dst/link", target, sizeof target - 1);
  struct stat ds, dd;
  stat("/tmp/clone-test/src/sub", &ds);
  stat("/tmp/clone-test/dst/sub", &dd);
  printf("tree: %d; file %d size %lld mode %o; link -> %s; dir mode %o\n", r, rs, (long long)b.st_size, b.st_mode & 0777,
         target, dd.st_mode & 0777);
  bad += r || rs || b.st_size != a.st_size || (b.st_mode & 0777) != 0640 || strcmp(target, "sub/file") ||
         (dd.st_mode & 0777) != 0700;
  f = open("/tmp/clone-test/dst/PlugIns/Widget.appex/Resources/title", O_RDONLY);
  char title[5];
  bad += f < 0 || read(f, title, sizeof title) != sizeof title || memcmp(title, "Title", sizeof title);
  if (f >= 0) close(f);

  r = clonefile("/tmp/clone-test/src", "/tmp/clone-test/dst", 0);
  printf("onto an existing name: %d (%s)\n", r, r ? "refused" : "accepted");
  bad += r == 0;

  int fd = open("/tmp/clone-test/src/sub/file", O_RDONLY);
  r = fclonefileat(fd, AT_FDCWD, "/tmp/clone-test/copy", 0);
  rs = stat("/tmp/clone-test/copy", &b);
  printf("by descriptor: %d; size %lld\n", r, (long long)b.st_size);
  bad += r || rs || b.st_size != a.st_size || b.st_mtime != times[1].tv_sec ||
         b.st_mtimespec.tv_nsec != times[1].tv_usec * 1000;
  close(fd);

  // A clone takes no room of its own, so a mostly empty file must not grow by being cloned.
  // Where the file system has no holes, or does not say where they are, the whole file is read
  // and may be written: a small file will do then.
  f = open("/tmp/clone-test/disk.img", O_CREAT | O_RDWR, 0644);
  bad += f < 0 || pwrite(f, "first", 5, 0) != 5 || ftruncate(f, 1 << 20) != 0;
  const off_t hole = lseek(f, 0, SEEK_HOLE);
  const int holes = hole > 0 && hole < 1 << 20 && fstat(f, &a) == 0 && a.st_blocks < 1024;
  const off_t unit = holes ? 1LL << 30 : 1 << 20, middle = unit + 12345, size = 3 * unit;
  char back[7] = {0}, empty[7] = {0};
  bad += pwrite(f, "middle", 6, middle) != 6 || ftruncate(f, size) != 0;
  if (f >= 0) close(f);
  r = clonefile("/tmp/clone-test/disk.img", "/tmp/clone-test/disk2.img", 0);
  const int why = r ? errno : 0;
  f = open("/tmp/clone-test/disk2.img", O_RDONLY);
  rs = f < 0 || fstat(f, &b) != 0;
  printf("sparse (holes %s): %d errno %d; size %lld, %lld blocks\n", holes ? "reported" : "not reported", r, why, rs ? -1LL : (long long)b.st_size, rs ? -1LL : (long long)b.st_blocks);
  bad += r || rs || b.st_size != size || (holes && b.st_blocks > 2048) || pread(f, back, 5, 0) != 5 || strcmp(back, "first") ||
         pread(f, back, 6, middle) != 6 || strcmp(back, "middle") || pread(f, back, 6, size - 6) != 6 || memcmp(back, empty, 6);
  if (f >= 0) close(f);
  unlink("/tmp/clone-test/disk2.img");

  // WebKit counts the body once on restart if the hash still has record links.
  const char* blob = "/tmp/clone-test/NetworkCache/Blobs/hash";
  const char* record = "/tmp/clone-test/NetworkCache/Records/key-blob";
  const char* second = "/tmp/clone-test/NetworkCache/Records/second-blob";
  mkdir("/tmp/clone-test/NetworkCache", 0700);
  mkdir("/tmp/clone-test/NetworkCache/Blobs", 0700);
  mkdir("/tmp/clone-test/NetworkCache/Records", 0700);
  bad += rename("/tmp/clone-test/copy", blob) != 0;
  // A normal hard link may be denied, but must never silently become a copy.
  if (link(blob, "/tmp/clone-test/other") == 0) {
    bad += stat(blob, &a) || stat("/tmp/clone-test/other", &b) || a.st_ino != b.st_ino;
    unlink("/tmp/clone-test/other");
  }
  bad += link(blob, record) != 0;
  bad += linkat(AT_FDCWD, blob, AT_FDCWD, record, 0) == 0 || errno != EEXIST;
  bad += linkat(AT_FDCWD, blob, AT_FDCWD, second, 0) != 0;
  bad += stat(blob, &a) || stat(second, &b) || a.st_ino != b.st_ino || a.st_nlink != 3 ||
         b.st_nlink != 3 || a.st_size != sizeof data;
  bad += unlinkat(AT_FDCWD, second, 0) != 0;
  bad += stat(blob, &a) || a.st_nlink != 2;
  bad += unlink(record) != 0;
  bad += stat(blob, &a) || a.st_nlink != 1;

  // Removing the hash first must also leave a live record readable.
  bad += link(blob, record) != 0;
  bad += unlink(blob) != 0;
  fd = open(record, O_RDONLY);
  bad += fstat(fd, &b) || b.st_nlink != 1;
  static char body[sizeof data];
  bad += read(fd, body, sizeof body) != sizeof body || memcmp(body, data, sizeof body);
  bad += unlink(record) != 0;
  bad += fstat(fd, &b) || b.st_nlink != 0;
  close(fd);

  printf(bad ? "FAILED\n" : "done\n");
  return 0;
}
