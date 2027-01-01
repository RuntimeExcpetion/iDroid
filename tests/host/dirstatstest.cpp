// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of APFS space-accounting interfaces in kernel/bsd_fs.cpp:
// - APFSIOC_DIR_STATS_OP (fsctl and ffsctl): traverses beyond depth 64 without following
//   symlinks, deduplicates hard links, preserves ffsctl descriptor identity across rename,
//   and sets the inconsistency flag (bit 4) when a subdirectory cannot be read;
// - ATTR_VOL_SPACEUSED: selects accounting from the resolved mount so querying a volume root
//   and a descendant on the same mount agree (Preboot, Hardware, System);
// - APFSIOC_GET_VOLUME_ROLE and ENOTSUP for unsupported APFS ioctls.
//   scripts/test-host.sh
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../../kernel/darwin.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/sandbox.h"
#include "../../kernel/shm.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"

namespace idroid {
uint32_t g_log_mask = 0;
char g_exe_path[1024];
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}
}  // namespace idroid

namespace idroid::trap {
bool copy_in(void* dst, uint64_t src, size_t n) {
  memcpy(dst, reinterpret_cast<const void*>(src), n);
  return true;
}
bool copy_out(uint64_t dst, const void* src, size_t n) {
  memcpy(reinterpret_cast<void*>(dst), src, n);
  return true;
}
int clone_tree(char (&src)[path::kMax], char (&dst)[path::kMax], bool own);
int clone_tree(char (&src)[path::kMax], char (&dst)[path::kMax], bool own, bool copy_acl);
}  // namespace idroid::trap

using namespace idroid;
using namespace idroid::trap;

static int failures;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    ++failures;
  } else {
    printf("ok %s\n", what);
  }
}

static bool write_file(const std::string& p, size_t len) {
  int fd = open(p.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (fd < 0) return false;
  std::string buf(len, 'x');
  ssize_t w = write(fd, buf.data(), buf.size());
  close(fd);
  return w == static_cast<ssize_t>(len);
}

static Sys call_fsctl_path(const char* guest_path, uint32_t req, void* data, uint64_t opts = 0) {
  Sys out{};
  if (!apfs_fsctl(-1, reinterpret_cast<uint64_t>(guest_path), req, reinterpret_cast<uint64_t>(data), opts, &out))
    fatal("apfs_fsctl(path) did not handle %#x", req);
  return out;
}

static Sys call_ffsctl(int fd, uint32_t req, void* data, uint64_t opts = 0) {
  Sys out{};
  if (!apfs_fsctl(fd, 0, req, reinterpret_cast<uint64_t>(data), opts, &out))
    fatal("apfs_fsctl(fd) did not handle %#x", req);
  return out;
}

// getattrlist refuses a result buffer outside the guest's addresses, where the stack is.
static uint8_t* guest_buf;

// Count only the final component. A document ID query must pin and stat the
// replacement if the name changes after the walk.
static const char *watched, *replacement;
static int lookups;
extern "C" int __real_stat(const char*, struct stat*);
extern "C" int __real_lstat(const char*, struct stat*);
extern "C" int __wrap_stat(const char* name, struct stat* st) {
  if (watched && !strcmp(watched, name)) ++lookups;
  return __real_stat(name, st);
}
extern "C" int __wrap_lstat(const char* name, struct stat* st) {
  int r = __real_lstat(name, st);
  if (watched && !strcmp(watched, name)) {
    ++lookups;
    if (!r && replacement && rename(replacement, name)) fatal("replace during lookup: %s", strerror(errno));
  }
  return r;
}

static void test_getattrlist() {
  const bool saved = darwin::g_macos_ssv;
  darwin::g_macos_ssv = true;
  const char* name = "/private/var/outside/attrs";
  const std::string file = std::string(path::root()) + name;
  const std::string next = file + "-next";
  check(write_file(file, 11) && write_file(next, 33), "prepare getattrlist files");
  // ATTR_CMN_OBJTYPE, ATTR_CMN_FULLPATH and ATTR_FILE_TOTALSIZE.
  uint32_t al[6] = {5, 0x8000008, 0, 0, 2, 0};
  uint32_t type;
  uint64_t size;
  auto get = [&](const char* path, uint64_t flags = 0) {
    lookups = 0;
    memset(guest_buf, 0, 128);
    Sys r = getattrlist_path(path, reinterpret_cast<uint64_t>(al), reinterpret_cast<uint64_t>(guest_buf), 128, flags);
    memcpy(&type, guest_buf + 4, 4);
    memcpy(&size, guest_buf + 16, 8);
    return r.err;
  };
  watched = file.c_str();
  check(!get(name) && type == 1 && size == 11 && lookups == 1,
        "getattrlist uses the final lstat once");
  check(write_file(file, 22) && !get("/private/var/app/escape/attrs") && size == 22 && lookups == 1 &&
            !memcmp(guest_buf + 24, name, strlen(name) + 1),
        "getattrlist returns the resolved guest path and fresh size with one lookup");
  check(!get("/private/var/app/escape", 1) && type == 5 && !get("/private/var/app/escape/", 1) && type == 2,
        "FSOPT_NOFOLLOW reports the link unless a slash requires its directory");
  check(get("/private/var/app/escape/attrs", 0x800) == darwin::ELOOP_ &&
            get("/private/var/app/escape/", 0x800) == darwin::ELOOP_,
        "FSOPT_NOFOLLOW_ANY forbids traversal even for a trailing slash");
  check(get("/private/var/app/escape/attrs/") == darwin::ENOTDIR_ && get("/absent") == darwin::ENOENT_,
        "getattrlist preserves directory and missing-file errors");
  al[1] = 0x8100000;  // ATTR_CMN_DOCUMENT_ID instead of ATTR_CMN_OBJTYPE
  replacement = next.c_str();
  check(!get(name) && size == 33, "document ID uses the pinned file's size");
  replacement = watched = nullptr;
  darwin::g_macos_ssv = saved;
}

static bool query_vol_spaceused(const char* guest_path, uint64_t* used_out) {
  uint32_t al[6] = {5 /*ATTR_BIT_MAP_COUNT*/, 0, 0x80000000u /*ATTR_VOL_INFO*/ | 0x800000u /*ATTR_VOL_SPACEUSED*/, 0, 0, 0};
  uint8_t* buf = guest_buf;
  memset(buf, 0, 32);
  Sys out = getattrlist_path(guest_path, reinterpret_cast<uint64_t>(al), reinterpret_cast<uint64_t>(buf), 32, 0);
  if (out.err != 0) return false;
  memcpy(used_out, buf + 4, sizeof *used_out);
  return true;
}

static bool query_vol_caps(const char* guest_path, uint32_t* fmt_caps_out) {
  uint32_t al[6] = {5 /*ATTR_BIT_MAP_COUNT*/, 0, 0x80000000u /*ATTR_VOL_INFO*/ | 0x20000u /*ATTR_VOL_CAPABILITIES*/, 0, 0, 0};
  uint8_t* buf = guest_buf;
  memset(buf, 0, 64);
  Sys out = getattrlist_path(guest_path, reinterpret_cast<uint64_t>(al), reinterpret_cast<uint64_t>(buf), 64, 0);
  if (out.err != 0) return false;
  memcpy(fmt_caps_out, buf + 4, sizeof *fmt_caps_out);
  return true;
}

struct DirStatsResp {
  uint64_t flags, key, count, bytes, clones, purgeable;
  uint32_t attrs;
};

static bool parse_dir_stats(const uint8_t resp[272], DirStatsResp* r) {
  memcpy(&r->flags, resp + 0x08, 8);
  memcpy(&r->attrs, resp + 0x10, 4);
  memcpy(&r->key, resp + 0x20, 8);
  memcpy(&r->count, resp + 0x38, 8);
  memcpy(&r->bytes, resp + 0x40, 8);
  memcpy(&r->clones, resp + 0x48, 8);
  memcpy(&r->purgeable, resp + 0x50, 8);
  return true;
}

int main() {
  shm::init();
  proc::init_first(getpid());
  void* page = mmap(reinterpret_cast<void*>(vm::kGuestLo), vm::kPage, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
  if (page != reinterpret_cast<void*>(vm::kGuestLo)) fatal("mmap guest memory: %s", strerror(errno));
  guest_buf = static_cast<uint8_t*>(page);

  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root_tpl[256];
  snprintf(root_tpl, sizeof root_tpl, "%s/dirstatstest-XXXXXX", tmp);
  char* root = mkdtemp(root_tpl);
  if (!root) fatal("mkdtemp: %s", strerror(errno));

  auto mk = [&](const std::string& rel) {
    std::string full = std::string(root) + rel;
    if (mkdir(full.c_str(), 0755) != 0 && errno != EEXIST) fatal("mkdir %s: %s", full.c_str(), strerror(errno));
    return full;
  };
  mk("/private");
  mk("/private/var");
  mk("/private/var/hardware");
  mk("/private/var/hardware/sub");
  mk("/private/preboot");
  mk("/private/preboot/Cryptexes");
  mk("/private/xarts");
  std::string app = mk("/private/var/app");
  std::string outside = mk("/private/var/outside");

  path::set_root(root);

  // realpath asks about each component before descending through it. A later
  // walk can reuse a sealed directory but must return the same packed bytes.
  {
    darwin::g_macos_ssv = true;
    mk("/System");
    std::string lib = mk("/System/Library");
    mk("/System/Library/Caches");
    check(symlink("Library", (std::string(root) + "/System/alias").c_str()) == 0, "create system link");
    uint32_t attrs[] = {5, 0x2b, 0, 0, 0, 0};  // NAME, DEVID, OBJTYPE, OBJID
    auto query = [&](const char* name) {
      memset(guest_buf, 0xaa, 64);
      return getattrlist_path(name, reinterpret_cast<uint64_t>(attrs),
                              reinterpret_cast<uint64_t>(guest_buf), 64, 1 /* FSOPT_NOFOLLOW */).err;
    };
    check(!query("/System/Library"), "cold directory identity");
    uint8_t cold[64];
    memcpy(cold, guest_buf, sizeof cold);
    char host[path::kMax];
    struct stat st{};
    check(!path::resolve("/System/alias/Caches", true, host) && !stat(lib.c_str(), &st) &&
              path::cached_sealed_directory_inode("/System/Library") == st.st_ino,
          "the walk records the resolved sealed directory");
    check(!query("/System/Library") && !memcmp(cold, guest_buf, sizeof cold),
          "warm and cold directory attributes agree including padding");
    attrs[1] |= 0x20000;  // ACCESSMASK needs the real permissions too.
    check(!query("/System/Library"), "warm directory with additional attributes");
    uint32_t mode;
    memcpy(&mode, guest_buf + 28, sizeof mode);
    check(mode == (st.st_mode & 0177777), "directory mode comes from stat");
    attrs[1] = 0x2b;
    check(!path::cached_sealed_directory_inode("/System/Library/Caches") &&
              !path::cached_sealed_directory_inode("/System/alias") && !query("/System/alias"),
          "writable directories and symlinks have no sealed directory identity");
    uint32_t type;
    memcpy(&type, guest_buf + 16, sizeof type);
    check(type == 5 /* VLNK */, "no-follow reports the link itself");
    check(query("/System/Library/absent") == darwin::ENOENT_, "missing leaf still fails");
    path::invalidate_sys_cache();
    check(!path::cached_sealed_directory_inode("/System/Library"), "invalidation drops directory identity");
    darwin::g_macos_ssv = false;
    check(!path::resolve("/System/Library", true, host) &&
              !path::cached_sealed_directory_inode("/System/Library"), "iOS directories stay mutable");
  }

  // 1. VOL_CAP_FMT_CLONE_MAPPING is advertised in ATTR_VOL_CAPABILITIES.
  uint32_t fmt_caps = 0;
  check(query_vol_caps("/private/var", &fmt_caps) && (fmt_caps & 0x04000000u) != 0,
        "ATTR_VOL_CAPABILITIES advertises VOL_CAP_FMT_CLONE_MAPPING");

  // 2. APFSIOC_DIR_STATS_OP traverses beyond depth 64, deduplicates hard links,
  //    and does not follow symlinks to outside trees.
  check(write_file(outside + "/big.bin", 2 * 1024 * 1024), "create outside file");
  check(symlink("/private/var/outside", (app + "/escape").c_str()) == 0, "create symlink to outside dir");
  test_getattrlist();

  std::string deep = app;
  constexpr int kDepth = 70;
  for (int i = 0; i < kDepth; ++i) {
    deep += "/d";
    if (mkdir(deep.c_str(), 0755) != 0) fatal("mkdir deep %d: %s", i, strerror(errno));
  }
  std::string leaf = deep + "/payload.bin";
  std::string hlink = deep + "/payload_hardlink.bin";
  check(write_file(leaf, 512 * 1024), "create payload beyond depth 64");
  // Android's SELinux policy refuses link(2); the rest of the scan is checked without it.
  const bool linked = link(leaf.c_str(), hlink.c_str()) == 0;
  if (!linked && (errno == EACCES || errno == EPERM))
    printf("skip hard link deduplication (link: %s)\n", strerror(errno));
  else
    check(linked, "create hard link to payload");

  struct stat leaf_st{}, app_st{};
  check(stat(leaf.c_str(), &leaf_st) == 0 && stat(app.c_str(), &app_st) == 0, "stat test files");
  const uint64_t leaf_alloc = static_cast<uint64_t>(leaf_st.st_blocks) * 512ull;

  uint8_t req_buf[272] = {};
  uint32_t op3 = 3;
  memcpy(req_buf, &op3, 4);
  Sys r = call_fsctl_path("/private/var/app", 0xc1104a71u, req_buf, 1);
  DirStatsResp ds{};
  parse_dir_stats(req_buf, &ds);
  check(r.err == 0 && ds.flags == 0x4ull && ds.attrs == 0xbu && ds.key == static_cast<uint64_t>(app_st.st_ino),
        "APFSIOC_DIR_STATS_OP succeeds with consistent SAF mode flags and inode key");
  // Entries: 70 nested dirs + 1 symlink + 1 file, and its hard link where there is one.
  check(ds.count == static_cast<uint64_t>(kDepth + 2 + linked), "dir-stats counts all entries beyond depth 64");
  // Hard link is deduplicated and the 2 MiB outside file behind the symlink is not counted.
  check(leaf_alloc > 0 && ds.bytes >= leaf_alloc && ds.bytes < 2 * leaf_alloc,
        "dir-stats includes deep payload, deduplicates hard link, and ignores symlink target");

  // 3. ffsctl retains the descriptor's identity even after the directory is renamed and replaced.
  std::string held_dir = mk("/private/var/held");
  check(write_file(held_dir + "/only.bin", 32 * 1024), "create file inside held dir");
  struct stat held_st{}, only_st{};
  check(stat(held_dir.c_str(), &held_st) == 0 && stat((held_dir + "/only.bin").c_str(), &only_st) == 0, "stat held dir");
  int dfd = open(held_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  check(dfd >= 0, "open held dir");
  std::string moved_dir = std::string(root) + "/private/var/held_moved";
  check(rename(held_dir.c_str(), moved_dir.c_str()) == 0, "rename held dir");
  check(symlink("/private/var/outside", held_dir.c_str()) == 0, "replace old path with symlink");

  memset(req_buf, 0, sizeof req_buf);
  memcpy(req_buf, &op3, 4);
  r = call_ffsctl(dfd, 0xc1104a71u, req_buf, 0);
  parse_dir_stats(req_buf, &ds);
  close(dfd);
  const uint64_t only_alloc = static_cast<uint64_t>(only_st.st_blocks) * 512ull;
  check(r.err == 0 && ds.flags == 0x4ull && ds.key == static_cast<uint64_t>(held_st.st_ino) &&
            ds.count == 1 && ds.bytes == only_alloc,
        "ffsctl APFSIOC_DIR_STATS_OP keeps descriptor identity after rename/symlink replacement");

  // 4. Incomplete directory scan sets bit 4 (DIR_STATS_POSSIBLY_INCONSISTENT) when non-root.
  if (geteuid() != 0) {
    std::string partial = mk("/private/var/partial");
    std::string locked = mk("/private/var/partial/locked");
    check(write_file(locked + "/secret.bin", 16 * 1024), "create file in locked subdir");
    check(chmod(locked.c_str(), 0000) == 0, "chmod 0000 on locked subdir");
    memset(req_buf, 0, sizeof req_buf);
    memcpy(req_buf, &op3, 4);
    r = call_fsctl_path("/private/var/partial", 0xc1104a71u, req_buf, 1);
    parse_dir_stats(req_buf, &ds);
    chmod(locked.c_str(), 0755);
    check(r.err == 0 && (ds.flags & 0x4ull) != 0 && (ds.flags & 0x10ull) != 0,
          "unreadable subdirectory marks APFSIOC_DIR_STATS_OP flags possibly inconsistent");
  }

  // 5. APFSIOC_DIR_STATS_OP op != 3 and unsupported APFS ioctls return ENOTSUP.
  memset(req_buf, 0, sizeof req_buf);
  uint32_t op1 = 1;
  memcpy(req_buf, &op1, 4);
  r = call_fsctl_path("/private/var/app", 0xc1104a71u, req_buf, 1);
  check(r.err == darwin::ENOTSUP_, "APFSIOC_DIR_STATS_OP op 1 returns ENOTSUP");
  uint8_t dummy[256] = {};
  check(call_fsctl_path("/private/var", 0xc0684a87u, dummy, 0).err == darwin::ENOTSUP_,
        "APFSIOC_CLONEGROUP_ITERATE returns ENOTSUP");
  check(call_fsctl_path("/private/var", 0xc0f84a7eu, dummy, 0).err == darwin::ENOTSUP_,
        "APFSIOC_SPEC_TELEM_OP returns ENOTSUP");

  // 6. APFSIOC_GET_VOLUME_ROLE maps mounts to APFS roles.
  auto check_role = [&](const char* p, uint16_t want, const char* what) {
    uint16_t role = 0xffff;
    Sys sr = call_fsctl_path(p, 0x40024a6cu, &role, 0);
    check(sr.err == 0 && role == want, what);
  };
  check_role("/", 0x0001, "role of / is System (0x0001)");
  check_role("/private/var", 0x0040, "role of /private/var is Data (0x0040)");
  check_role("/private/preboot", 0x0010, "role of /private/preboot is Preboot (0x0010)");
  check_role("/private/var/hardware", 0x0140, "role of /private/var/hardware is Hardware (0x0140)");

  // 7. ATTR_VOL_SPACEUSED agrees between mount root and descendants on the same volume.
  std::string pb_file = std::string(root) + "/private/preboot/Cryptexes/os.dmg";
  std::string hw_file = std::string(root) + "/private/var/hardware/sub/hw.bin";
  check(write_file(pb_file, 128 * 1024), "create preboot payload");
  check(write_file(hw_file, 16 * 1024), "create hardware payload");
  struct stat pb_st{}, hw_st{};
  check(stat(pb_file.c_str(), &pb_st) == 0 && stat(hw_file.c_str(), &hw_st) == 0, "stat volume payloads");
  const uint64_t pb_alloc = static_cast<uint64_t>(pb_st.st_blocks) * 512ull;
  const uint64_t hw_alloc = static_cast<uint64_t>(hw_st.st_blocks) * 512ull;

  uint64_t sys_root = 1, sys_xarts = 1, pb_root = 0, pb_child = 0, hw_root = 0, hw_child = 0;
  check(query_vol_spaceused("/", &sys_root) && query_vol_spaceused("/private/xarts", &sys_xarts) &&
            sys_root == 0 && sys_xarts == 0,
        "ATTR_VOL_SPACEUSED on / and /private/xarts agree (0)");
  check(query_vol_spaceused("/private/preboot", &pb_root) &&
            query_vol_spaceused("/private/preboot/Cryptexes", &pb_child) &&
            pb_alloc > 0 && pb_root >= pb_alloc && pb_root == pb_child,
        "ATTR_VOL_SPACEUSED on /private/preboot and /private/preboot/Cryptexes agree");
  check(query_vol_spaceused("/private/var/hardware", &hw_root) &&
            query_vol_spaceused("/private/var/hardware/sub", &hw_child) &&
            hw_alloc > 0 && hw_root >= hw_alloc && hw_root == hw_child,
        "ATTR_VOL_SPACEUSED on /private/var/hardware and descendant agree");

  // 8. Syscall-level ACL round-trip (fsetattrlist_fd / getattrlist_path / clone_tree).
  {
    std::string acl_host = std::string(root) + "/private/var/acl-src";
    check(write_file(acl_host, 16), "create file for ACL syscall checks");
    int afd = open(acl_host.c_str(), O_RDWR);
    check(afd >= 0, "open file for ACL syscall checks");
    auto set_acl_fd = [&](int fd, const void* filesec, size_t len) -> Sys {
      uint32_t al[6] = {5, 0x400000u /*ATTR_CMN_EXTENDED_SECURITY*/, 0, 0, 0, 0};
      uint8_t buf[8 + darwin::kAclMaxSize] = {};
      int32_t ref_off = 8;
      uint32_t ref_len = static_cast<uint32_t>(len);
      memcpy(buf, &ref_off, 4);
      memcpy(buf + 4, &ref_len, 4);
      if (len) memcpy(buf + 8, filesec, len);
      return fsetattrlist_fd(fd, reinterpret_cast<uint64_t>(al), reinterpret_cast<uint64_t>(buf), 8 + len, 0);
    };
    auto get_acl_path = [&](const char* guest_path, uint8_t* out, uint32_t* out_len) -> bool {
      uint32_t al[6] = {5, 0x400000u /*ATTR_CMN_EXTENDED_SECURITY*/, 0, 0, 0, 0};
      const uint32_t cap = 12 + darwin::kAclMaxSize;
      memset(guest_buf, 0, cap);
      Sys res = getattrlist_path(guest_path, reinterpret_cast<uint64_t>(al),
                                 reinterpret_cast<uint64_t>(guest_buf), cap, 0);
      if (res.err != 0) return false;
      int32_t ref_off = 0;
      uint32_t ref_len = 0;
      memcpy(&ref_off, guest_buf + 4, 4);
      memcpy(&ref_len, guest_buf + 8, 4);
      if (ref_len > darwin::kAclMaxSize || 4 + ref_off < 0 ||
          static_cast<uint32_t>(4 + ref_off) + ref_len > cap)
        return false;
      if (ref_len) memcpy(out, guest_buf + 4 + ref_off, ref_len);
      *out_len = ref_len;
      return true;
    };
    const uint32_t magic = darwin::kFilesecMagic, one = 1, zero = 0, no_acl = darwin::kFilesecNoAcl;
    uint8_t populated[darwin::kFilesecHeader + darwin::kAclEntrySize] = {};
    memcpy(populated, &magic, 4);
    memcpy(populated + 36, &one, 4);
    populated[darwin::kFilesecHeader + 16] = 1;  // KAUTH_ACE_PERMIT
    uint8_t empty_acl[darwin::kFilesecHeader] = {};
    memcpy(empty_acl, &magic, 4);
    memcpy(empty_acl + 36, &zero, 4);
    uint8_t remove_acl[darwin::kFilesecHeader] = {};
    memcpy(remove_acl, &magic, 4);
    memcpy(remove_acl + 36, &no_acl, 4);
    uint8_t got[darwin::kAclMaxSize] = {};
    uint32_t got_len = 999;

    check(set_acl_fd(afd, populated, sizeof populated).err == 0 &&
              get_acl_path("/private/var/acl-src", got, &got_len) &&
              got_len == sizeof populated && memcmp(got, populated, sizeof populated) == 0,
          "fsetattrlist/getattrlist round-trip populated ACL");

    char src[path::kMax], dst_plain[path::kMax], dst_acl[path::kMax];
    snprintf(src, sizeof src, "%s", acl_host.c_str());
    snprintf(dst_plain, sizeof dst_plain, "%s/private/var/acl-clone-plain", root);
    snprintf(dst_acl, sizeof dst_acl, "%s/private/var/acl-clone-acl", root);
    got_len = 999;
    check(clone_tree(src, dst_plain, true) == 0 &&
              get_acl_path("/private/var/acl-clone-plain", got, &got_len) && got_len == 0,
          "clone_tree without CLONE_ACL does not copy ACL");
    got_len = 999;
    memset(got, 0, sizeof got);
    check(clone_tree(src, dst_acl, true, true) == 0 &&
              get_acl_path("/private/var/acl-clone-acl", got, &got_len) &&
              got_len == sizeof populated && memcmp(got, populated, sizeof populated) == 0,
          "clone_tree with CLONE_ACL copies ACL");

    std::string acl_dir_host = std::string(root) + "/private/var/acl-dir";
    check(mkdir(acl_dir_host.c_str(), 0755) == 0, "create dir for ACL clone checks");
    int adfd = open(acl_dir_host.c_str(), O_RDONLY | O_DIRECTORY);
    check(adfd >= 0 && set_acl_fd(adfd, populated, sizeof populated).err == 0,
          "set ACL on directory for clone checks");
    if (adfd >= 0) close(adfd);
    char dsrc[path::kMax], ddst_plain[path::kMax], ddst_acl[path::kMax];
    snprintf(dsrc, sizeof dsrc, "%s", acl_dir_host.c_str());
    snprintf(ddst_plain, sizeof ddst_plain, "%s/private/var/acl-dir-plain", root);
    snprintf(ddst_acl, sizeof ddst_acl, "%s/private/var/acl-dir-acl", root);
    got_len = 999;
    check(clone_tree(dsrc, ddst_plain, true) == 0 &&
              get_acl_path("/private/var/acl-dir-plain", got, &got_len) && got_len == 0,
          "clone_tree on dir without CLONE_ACL does not copy ACL");
    got_len = 999;
    memset(got, 0, sizeof got);
    check(clone_tree(dsrc, ddst_acl, true, true) == 0 &&
              get_acl_path("/private/var/acl-dir-acl", got, &got_len) &&
              got_len == sizeof populated && memcmp(got, populated, sizeof populated) == 0,
          "clone_tree on dir with CLONE_ACL copies ACL");

    got_len = 999;
    memset(got, 0, sizeof got);
    check(set_acl_fd(afd, empty_acl, sizeof empty_acl).err == 0 &&
              get_acl_path("/private/var/acl-src", got, &got_len) &&
              got_len == sizeof empty_acl && memcmp(got, empty_acl, sizeof empty_acl) == 0,
          "fsetattrlist preserves zero-entry ACL separately from kFilesecNoAcl");

    got_len = 999;
    check(set_acl_fd(afd, remove_acl, sizeof remove_acl).err == 0 &&
              get_acl_path("/private/var/acl-src", got, &got_len) && got_len == 0,
          "fsetattrlist with kFilesecNoAcl removes stored ACL");
    if (afd >= 0) close(afd);
  }

  std::string rm = std::string("rm -rf ") + root;
  if (system(rm.c_str()) != 0) {}

  if (failures) {
    fprintf(stderr, "%d failures\n", failures);
    return 1;
  }
  printf("done\n");
  return 0;
}
