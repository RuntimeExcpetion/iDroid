// SPDX-License-Identifier: GPL-3.0-or-later

// Which extended common attributes a volume says it answers: ATTR_VOL_ATTRIBUTES names them
// in its fork sets, the group they are asked for in. CoreServicesInternal asks a volume for
// ATTR_CMNEXT_REALDEVID only when its valid set names it, and Finder tells a Mac's System
// volume from its Data volume by that device. Also what ATTR_CMNEXT_REALDEVID answers for a
// file of "/".
#include <errno.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mount.h>

#include "abi.h"

static unsigned char g_buf[4096];

struct VolAttrs {
  uint32_t length;
  vol_attributes_attr_t attrs;
} __attribute__((packed));

struct RealDev {
  uint32_t length;
  attribute_set_t returned;
  dev_t realdev;
} __attribute__((packed));

int main(void) {
  struct attrlist al = {0};
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.volattr = ATTR_VOL_INFO | ATTR_VOL_ATTRIBUTES;
  memset(g_buf, 0xAA, sizeof g_buf);
  errno = 0;
  int r = getattrlist("/", &al, g_buf, sizeof g_buf, 0);
  REC("volume attributes", "%s", r == 0 ? "ok" : "failed");
  if (r == 0) {
    struct VolAttrs v;
    memcpy(&v, g_buf, sizeof v);
    REC("valid fork names REALDEVID", "%d", (v.attrs.validattr.forkattr & ATTR_CMNEXT_REALDEVID) != 0);
  }

  const char* path = "/usr/bin";
  memset(&al, 0, sizeof al);
  al.bitmapcount = ATTR_BIT_MAP_COUNT;
  al.commonattr = ATTR_CMN_RETURNED_ATTRS;
  al.forkattr = ATTR_CMNEXT_REALDEVID;
  memset(g_buf, 0xAA, sizeof g_buf);
  errno = 0;
  r = getattrlist(path, &al, g_buf, sizeof g_buf, FSOPT_ATTR_CMN_EXTENDED);
  REC("realdevid call", "%s", r == 0 ? "ok" : "failed");
  if (r == 0) {
    struct RealDev d;
    memcpy(&d, g_buf, sizeof d);
    REC("returned fork", "%#x", d.returned.forkattr);
    struct statfs fs;
    if (statfs(path, &fs) != 0) REC("realdevid is the volume's fsid", "statfs failed");
    else REC("realdevid is the volume's fsid", "%d", (int32_t)d.realdev == fs.f_fsid.val[0]);
  }

  ABI_END();
  return 0;
}
