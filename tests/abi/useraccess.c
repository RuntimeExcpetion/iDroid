// SPDX-License-Identifier: GPL-3.0-or-later

// ATTR_CMN_USERACCESS, from getattrlist and getattrlistbulk, against what faccessat
// (AT_EACCESS) grants. Who runs this differs (root or not), so what is recorded is whether
// the two agree, and both masks where they do not.

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include <unistd.h>

#include "abi.h"

struct Case {
  const char* name;
  mode_t mode;
  int dir;
};

static const struct Case kCases[] = {
    {"file-0644", 0644, 0}, {"file-0755", 0755, 0}, {"file-0444", 0444, 0}, {"file-0000", 0000, 0},
    {"file-0600", 0600, 0}, {"dir-0755", 0755, 1},  {"dir-0700", 0700, 1},
};
#define CASES (sizeof kCases / sizeof *kCases)

static unsigned granted(const char* path, int flags) {
  unsigned mask = 0;
  static const int bits[] = {R_OK, W_OK, X_OK};
  for (int i = 0; i < 3; ++i)
    if (faccessat(AT_FDCWD, path, bits[i], AT_EACCESS | flags) == 0) mask |= bits[i];
  return mask;
}

static void compare(const char* key, const char* path, int flags, unsigned useraccess) {
  unsigned mask = granted(path, flags);
  if (useraccess == mask) REC(key, "same as access");
  else REC(key, "useraccess=%u access=%u", useraccess, mask);
}

// 0 and the mask, or the errno. fd < 0 asks by path.
static int ask(const char* path, int fd, unsigned long options, unsigned* useraccess) {
  struct attrlist al = {0};
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.commonattr = ATTR_CMN_USERACCESS;
  struct {
    uint32_t length, useraccess;
  } out = {0, 0};
  int r = fd < 0 ? getattrlist(path, &al, &out, sizeof out, options)
                 : fgetattrlist(fd, &al, &out, sizeof out, options);
  if (r) return errno;
  *useraccess = out.useraccess;
  return 0;
}

static void one(const char* key, const char* path) {
  unsigned useraccess;
  int e = ask(path, -1, 0, &useraccess);
  if (e) REC(key, "errno=%d", e);
  else compare(key, path, 0, useraccess);
}

// Root's and on the read-only System volume on both platforms. Record W separately
// and compare read and execute with access().
static void system_file(const char* path) {
  unsigned useraccess;
  int e = ask(path, -1, 0, &useraccess);
  if (e) {
    REC("system file", "errno=%d", e);
    return;
  }
  REC("system file writable", "%d", (useraccess & W_OK) != 0);
  unsigned mask = granted(path, 0) & (R_OK | X_OK);
  if ((useraccess & (R_OK | X_OK)) == mask) REC("system file read and execute", "same as access");
  else REC("system file read and execute", "useraccess=%u access=%u", useraccess & (R_OK | X_OK), mask);
}

// A link asked about itself.
static void link_itself(const char* key, const char* path) {
  unsigned useraccess;
  int e = ask(path, -1, FSOPT_NOFOLLOW, &useraccess);
  if (e) REC(key, "errno=%d", e);
  else compare(key, path, AT_SYMLINK_NOFOLLOW, useraccess);
}

static void by_descriptor(const char* key, const char* path) {
  unsigned by_path = 0, by_fd = 0;
  int fd = open(path, O_RDONLY);
  if (fd < 0) {
    REC(key, "no descriptor errno=%d", errno);
    return;
  }
  int e = ask(path, -1, 0, &by_path), fe = ask(NULL, fd, 0, &by_fd);
  close(fd);
  if (e || fe) REC(key, "errno=%d descriptor errno=%d", e, fe);
  else if (by_fd == by_path) REC(key, "same as getattrlist");
  else REC(key, "useraccess=%u getattrlist=%u", by_fd, by_path);
}

// The same files through a listing of the directory they are in (the current one). The type
// is not asked for, so XNU computes the user access per file, as getattrlist does, and does
// not take the file system's own bulk listing.
static unsigned g_access[CASES];
static int g_seen[CASES], g_has_access[CASES];

// One entry: length, the returned set, then the fields that are in it. Returns 0 if a field
// or the name does not lie inside the entry.
static int entry(const unsigned char* p, uint32_t length) {
  attribute_set_t returned;
  size_t at = sizeof length + sizeof returned;
  if (length < at) return 0;
  memcpy(&returned, p + sizeof length, sizeof returned);
  if (returned.commonattr & ~(ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_USERACCESS))
    return 0;
  if (!(returned.commonattr & ATTR_CMN_NAME)) return 0;
  attrreference_t ref;
  if (at + sizeof ref > length) return 0;
  memcpy(&ref, p + at, sizeof ref);
  long name_at = (long)at + ref.attr_dataoffset;
  if (name_at < 0 || ref.attr_length == 0 || (size_t)name_at > length ||
      ref.attr_length > length - (size_t)name_at || p[name_at + ref.attr_length - 1] != '\0')
    return 0;
  const char* name = (const char*)p + name_at;
  at += sizeof ref;
  uint32_t useraccess = 0;
  const int has = (returned.commonattr & ATTR_CMN_USERACCESS) != 0;
  if (has) {
    if (at + sizeof useraccess > length) return 0;
    memcpy(&useraccess, p + at, sizeof useraccess);
  }
  for (unsigned c = 0; c < CASES; ++c)
    if (!strcmp(name, kCases[c].name)) {
      g_access[c] = useraccess;
      g_has_access[c] = has;
      g_seen[c] = 1;
    }
  return 1;
}

static void bulk(void) {
  struct attrlist al = {0};
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_USERACCESS;
  int fd = open(".", O_RDONLY | O_DIRECTORY);
  if (fd < 0) {
    REC("bulk", "no directory");
    return;
  }
  static unsigned char buf[4096];
  int n;
  while ((n = getattrlistbulk(fd, &al, buf, sizeof buf, 0)) > 0) {
    size_t off = 0;
    for (int i = 0; i < n; ++i) {
      uint32_t length = 0;
      if (off + sizeof length <= sizeof buf) memcpy(&length, buf + off, sizeof length);
      if (length < sizeof length || length > sizeof buf - off || !entry(buf + off, length)) {
        REC("bulk bad entry", "length=%u", length);
        close(fd);
        return;
      }
      off += length;
    }
  }
  REC("bulk end", "r=%d errno=%d", n, n < 0 ? errno : 0);
  close(fd);
  for (unsigned c = 0; c < CASES; ++c) {
    char key[64], returned_key[64];
    snprintf(key, sizeof key, "bulk %s", kCases[c].name);
    snprintf(returned_key, sizeof returned_key, "bulk %s user access returned", kCases[c].name);
    if (!g_seen[c]) {
      REC(key, "not listed");
      continue;
    }
    REC(returned_key, "%d", g_has_access[c]);
    if (g_has_access[c]) compare(key, kCases[c].name, 0, g_access[c]);
  }
}

int main(void) {
  char dir[] = "/tmp/abi-useraccess-XXXXXX";
  if (!mkdtemp(dir) || chdir(dir)) return 1;
  for (unsigned c = 0; c < CASES; ++c) {
    const struct Case* k = &kCases[c];
    if (k->dir) {
      if (mkdir(k->name, 0700) || chmod(k->name, k->mode)) return 1;
    } else {
      int fd = open(k->name, O_CREAT | O_EXCL | O_WRONLY, 0600);
      if (fd < 0 || fchmod(fd, k->mode) || close(fd)) return 1;
    }
  }
  for (unsigned c = 0; c < CASES; ++c) one(kCases[c].name, kCases[c].name);
  system_file("/System/Library/CoreServices/SystemVersion.plist");
  if (symlink("file-0000", "link")) return 1;
  link_itself("link itself", "link");
  by_descriptor("descriptor of file-0600", "file-0600");
  bulk();
  unlink("link");
  for (unsigned c = 0; c < CASES; ++c) {
    if (kCases[c].dir) rmdir(kCases[c].name);
    else unlink(kCases[c].name);
  }
  chdir("/");
  rmdir(dir);
  ABI_END();
  return 0;
}
