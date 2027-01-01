// SPDX-License-Identifier: GPL-3.0-or-later

// ATTR_DIR_LINKCOUNT is the number of hard links to a directory, not its st_nlink: a volume
// without directory hard links answers 1 whatever the directory holds. Above 1, a directory
// reads as a hard link (XNU's vnode_hasmultipath, CarbonCore's kFSNodeHardLinkMask). Asked
// of a path, of a descriptor and of the entries of a listing, beside a file's
// ATTR_FILE_LINKCOUNT.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include <unistd.h>

#include "abi.h"

struct LinkCount {
  uint32_t length;
  uint32_t links;
} __attribute__((packed));

static unsigned char g_buf[4096];

static struct attrlist ask(attrgroup_t dir, attrgroup_t file) {
  struct attrlist al = {0};
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.dirattr = dir;
  al.fileattr = file;
  return al;
}

// The count getattrlist gives, or -errno.
static long links_of(const char* path, attrgroup_t dir, attrgroup_t file) {
  struct attrlist al = ask(dir, file);
  struct LinkCount buf = {0, 0};
  if (getattrlist(path, &al, &buf, sizeof buf, 0) != 0) return -errno;
  return buf.links;
}

static long links_of_fd(int fd) {
  struct attrlist al = ask(ATTR_DIR_LINKCOUNT, 0);
  struct LinkCount buf = {0, 0};
  if (fgetattrlist(fd, &al, &buf, sizeof buf, 0) != 0) return -errno;
  return buf.links;
}

// What a listing gave for one entry: which group carried the count, and the count.
struct Listed {
  const char* group;
  long links;
};

static void record_listed(const char* key, const struct Listed* l) {
  REC(key, "%s %ld", l->group, l->links);
}

int main(void) {
  char top[] = "/tmp/abi-dirlinkcount-XXXXXX";
  if (!mkdtemp(top)) {
    REC("temporary directory", "failed");
    ABI_END();
    return 0;
  }
  // top/full holds two folders, top/empty none, top/file is a file.
  char full[PATH_MAX], one[PATH_MAX], two[PATH_MAX], empty[PATH_MAX], file[PATH_MAX];
  snprintf(full, sizeof full, "%s/full", top);
  snprintf(one, sizeof one, "%s/one", full);
  snprintf(two, sizeof two, "%s/two", full);
  snprintf(empty, sizeof empty, "%s/empty", top);
  snprintf(file, sizeof file, "%s/file", top);
  int fd = -1;
  if (mkdir(full, 0755) || mkdir(one, 0755) || mkdir(two, 0755) || mkdir(empty, 0755) ||
      (fd = open(file, O_CREAT | O_EXCL | O_WRONLY, 0644)) < 0) {
    REC("the tree", "failed");
  } else {
    close(fd);
    REC("an empty folder", "%ld", links_of(empty, ATTR_DIR_LINKCOUNT, 0));
    REC("a folder of two folders", "%ld", links_of(full, ATTR_DIR_LINKCOUNT, 0));
    struct stat st;
    REC("st_nlink of that folder above 1", "%d", stat(full, &st) == 0 && st.st_nlink > 1);
    int dfd = open(full, O_RDONLY | O_DIRECTORY);
    REC("that folder by descriptor", "%ld", dfd < 0 ? -errno : links_of_fd(dfd));
    if (dfd >= 0) close(dfd);
    REC("a file", "%ld", links_of(file, 0, ATTR_FILE_LINKCOUNT));

    // The order of a listing is the volume's: what it gives is kept by name and recorded
    // in an order of our own.
    struct Listed listed_full = {"none", 0}, listed_empty = {"none", 0}, listed_file = {"none", 0};
    int entries = 0;
    int tfd = open(top, O_RDONLY | O_DIRECTORY);
    struct attrlist al = ask(ATTR_DIR_LINKCOUNT, ATTR_FILE_LINKCOUNT);
    al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME;
    int n = tfd < 0 ? -1 : 0;
    while (tfd >= 0 && (n = getattrlistbulk(tfd, &al, g_buf, sizeof g_buf, 0)) > 0) {
      const unsigned char* p = g_buf;
      for (int i = 0; i < n; ++i) {
        uint32_t length;
        attribute_set_t set;
        attrreference_t name_ref;
        uint32_t links = 0;
        const unsigned char* q = p + sizeof length;
        memcpy(&length, p, sizeof length);
        memcpy(&set, q, sizeof set);
        q += sizeof set;
        memcpy(&name_ref, q, sizeof name_ref);
        const char* name = (const char*)q + name_ref.attr_dataoffset;
        q += sizeof name_ref;
        memcpy(&links, q, sizeof links);
        struct Listed l = {"none", 0};
        if (set.dirattr & ATTR_DIR_LINKCOUNT) l = (struct Listed){"dir", links};
        else if (set.fileattr & ATTR_FILE_LINKCOUNT) l = (struct Listed){"file", links};
        if (!strcmp(name, "full")) listed_full = l;
        else if (!strcmp(name, "empty")) listed_empty = l;
        else if (!strcmp(name, "file")) listed_file = l;
        ++entries;
        p += length;
      }
    }
    REC("listed entries", "%d", n < 0 ? -errno : entries);
    if (tfd >= 0) close(tfd);
    record_listed("listed empty folder", &listed_empty);
    record_listed("listed folder of two folders", &listed_full);
    record_listed("listed file", &listed_file);
  }
  unlink(file);
  rmdir(empty);
  rmdir(two);
  rmdir(one);
  rmdir(full);
  rmdir(top);
  ABI_END();
  return 0;
}
