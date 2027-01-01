// SPDX-License-Identifier: GPL-3.0-or-later

// Paths of the form /.vol/FSID/OBJID[/NAME...]: namei turns them into the object's own path
// before it looks anything up, so every call that takes a path takes one (mds asks for an
// item's parent with getattrlist on /.vol/FSID/OBJID).

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#include "abi.h"

static void rec_stat(const char* key, const char* path, const struct stat* want) {
  struct stat st;
  memset(&st, 0, sizeof st);
  int r = stat(path, &st);
  REC(key, "r=%d errno=%d same=%d", r, r < 0 ? errno : 0,
      r == 0 && st.st_ino == want->st_ino && st.st_dev == want->st_dev);
}

int main(void) {
  char dir[] = "/tmp/volfs.XXXXXX";
  if (!mkdtemp(dir)) return 1;
  char file[64];
  snprintf(file, sizeof file, "%s/file", dir);
  int fd = open(file, O_CREAT | O_WRONLY, 0644);
  if (fd < 0 || write(fd, "x", 1) != 1 || close(fd)) return 1;
  struct stat fst, dst;
  if (stat(file, &fst) || stat(dir, &dst)) return 1;
  // Known by number from here on, however much else is in the volume.
  struct attrlist ids = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_FSID | ATTR_CMN_FILEID};
  struct { uint32_t len; fsid_t fsid; uint64_t ino; } __attribute__((packed)) known;
  if (getattrlist(file, &ids, &known, sizeof known, 0) || getattrlist(dir, &ids, &known, sizeof known, 0)) return 1;
  int dev = (int)fst.st_dev;
  char p[256];

  snprintf(p, sizeof p, "/.vol/%d/%llu", dev, (unsigned long long)fst.st_ino);
  rec_stat("stat of a file by id", p, &fst);
  fd = open(p, O_RDONLY);
  char c = 0;
  REC("open of a file by id", "ok=%d read=%d", fd >= 0, fd >= 0 && read(fd, &c, 1) == 1 && c == 'x');
  if (fd >= 0) close(fd);

  // The parent's id, the way mds asks for it.
  struct attrlist al = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_PARENTID};
  struct { uint32_t len; uint64_t parent; } __attribute__((packed)) buf;
  memset(&buf, 0, sizeof buf);
  int r = getattrlist(p, &al, &buf, sizeof buf, FSOPT_RETURN_REALDEV);
  REC("getattrlist parent by id", "r=%d errno=%d parent=%d", r, r < 0 ? errno : 0,
      r == 0 && buf.parent == dst.st_ino);

  snprintf(p, sizeof p, "/.vol/%d/%llu/file", dev, (unsigned long long)dst.st_ino);
  rec_stat("stat of a name under a directory by id", p, &fst);
  snprintf(p, sizeof p, "/.vol/%d/%llu/absent", dev, (unsigned long long)dst.st_ino);
  rec_stat("stat of an absent name under a directory by id", p, &fst);

  snprintf(p, sizeof p, "/.vol/%d/%llu", dev, 0x7fffffffffffull);
  rec_stat("stat of an id no file has", p, &fst);
  rec_stat("stat of a volume no mount has", "/.vol/2147483000/2", &fst);
  rec_stat("stat of no id", "/.vol/abc", &fst);

  unlink(file);
  rmdir(dir);
  ABI_END();
  return 0;
}
