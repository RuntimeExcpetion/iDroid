// SPDX-License-Identifier: GPL-3.0-or-later

#include "path.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <mutex>
#include <fcntl.h>
#if __has_include(<linux/openat2.h>)
#include <linux/openat2.h>
#endif
#include <string>
#include <string_view>
#include <vector>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <cstdlib>
#include <vector>

#include <cstring>
#include <sys/stat.h>
#include <unistd.h>

#include "darwin.h"
#include "log.h"
#include "open_guard.h"
#include "unicode_name.h"

namespace idroid::path {
namespace {

char g_root[kMax];
char g_shm[kMax + 32];
size_t g_root_len;
char g_cwd[kMax] = "/";
// A thread's own working directory (__pthread_chdir, __pthread_fchdir), or empty: the
// process's. Relative paths the thread names are taken from it while it has one.
thread_local std::string t_cwd;
// The process's root directory once chroot(2) moved it (a resolved guest path, never
// ending in a slash), or null while it is the guest's own "/". Absolute names, ".." and
// absolute symbolic link targets stop there. A root is never changed or freed once it is
// published, so a lookup on another thread keeps the one it began with.
std::atomic<const std::string*> g_chroot{nullptr};

// Appends component c (length n) to the guest path buffer p (length *len).
bool append(char* p, size_t* len, const char* c, size_t n) {
  if (*len + 1 + n + 1 > kMax) return false;
  if (*len == 0 || p[*len - 1] != '/') p[(*len)++] = '/';
  memcpy(p + *len, c, n);
  *len += n;
  p[*len] = 0;
  return true;
}

void pop(char* p, size_t* len) {
  while (*len > 1 && p[*len - 1] != '/') --*len;
  if (*len > 1) --*len;
  p[*len] = 0;
}

bool to_host(const char* guest, char* host) {
  size_t n = strlen(guest);
  if (g_root_len + n + 1 > kMax) return false;
  memcpy(host, g_root, g_root_len);
  memcpy(host + g_root_len, guest, n + 1);
  return true;
}

// APFS finds a file by any spelling of its name that is canonically the same (Apple File
// System Guide, FAQ: "normalization-insensitive"), and keeps the one it was made with. The
// host's filesystem takes a name's bytes. Foundation asks for every name decomposed, so a
// file made with a composed "é" (an app's package, a file from Android) is found only here.
// The last component of guest (from start on), when it is not there as spelled, becomes the
// first of its usual spellings that is. Each is looked up, not the directory read: that
// would cost every new name in a large directory a pass over all of it. A name that mixes
// them is found by its own bytes alone.
void find_name_variant(char* guest, size_t* len, size_t start) {
  const char* name = guest + start;
  const size_t n = *len - start;
  if (std::all_of(name, name + n, [](unsigned char c) { return c < 0x80; })) return;
  constexpr unicode::Form kForms[] = {unicode::Form::kNfc, unicode::Form::kNfd, unicode::Form::kToneMarks,
                                      unicode::Form::kComposed};
  char host[kMax], tried[std::size(kForms)][NAME_MAX + 1];
  struct stat st;
  if (!to_host(guest, host) || lstat(host, &st) == 0 || (errno != ENOENT && errno != ENAMETOOLONG)) return;
  const unicode::Name spellings(name, n);
  char* at = host + strlen(host) - n;
  size_t count = 0;
  for (auto form : kForms) {
    char* other = tried[count];
    const size_t size = spellings.spell(form, other, sizeof tried[0]);
    if (!size || start + size >= kMax || at + size >= host + kMax || !strcmp(other, name)) continue;
    if (std::any_of(tried, tried + count, [&](const char* t) { return !strcmp(t, other); })) continue;
    ++count;
    memcpy(at, other, size + 1);
    if (lstat(host, &st) != 0) continue;
    memcpy(guest + start, other, size + 1);
    *len = start + size;
    return;
  }
}

constexpr size_t kSysCacheSlots = 1024;
struct alignas(64) SysCacheSlot {
  std::atomic_flag busy{};
  bool valid{false};
  uint8_t kind{0};  // 1 = dir, 2 = symlink, 3 = nothing there (a Mac's sealed volume only)
  uint16_t klen{0};
  uint16_t tlen{0};
  uint32_t gen{0};
  uint64_t hash{0};
  uint64_t dir_ino{0};
  char key[256];
  char target[256];
};
SysCacheSlot g_sys_cache[kSysCacheSlots];
std::atomic<uint32_t> g_local_sys_cache_gen{1};
std::atomic<uint32_t>* g_sys_cache_gen = &g_local_sys_cache_gen;
void* g_sys_cache_gen_map = nullptr;

inline uint32_t current_sys_cache_gen() {
  return g_sys_cache_gen->load(std::memory_order_acquire);
}

uint64_t fnv1a(const char* s, size_t n) {
  uint64_t h = 14695981039346656037ull;
  for (size_t i = 0; i < n; ++i) {
    h ^= static_cast<uint8_t>(s[i]);
    h *= 1099511628211ull;
  }
  return h;
}

bool has_prefix(const char* s, size_t len, const char* p, size_t plen) {
  return len >= plen && memcmp(s, p, plen) == 0 && (len == plen || s[plen] == '/');
}

bool is_cacheable_system_prefix(const char* guest, size_t len) {
  if (len < 4 || len >= 256 || guest[0] != '/') return false;
  if (has_prefix(guest, len, "/System", 7)) {
    if (has_prefix(guest, len, "/System/Library/Caches", 22)) return false;
    if (has_prefix(guest, len, "/System/Volumes", 15)) return false;
    return true;
  }
  if (has_prefix(guest, len, "/usr", 4)) {
    if (has_prefix(guest, len, "/usr/local", 10)) return false;
    return true;
  }
  return has_prefix(guest, len, "/bin", 4) || has_prefix(guest, len, "/sbin", 5);
}

bool is_cacheable_system_path(const char* guest, size_t len) {
  // Of what is mounted under /System/Volumes only the cryptexes are sealed too, with the two
  // folders that lead to them. dyld looks there for each library of the shared cache.
  if (darwin::g_macos_ssv && len < 256 && has_prefix(guest, len, "/System/Volumes", 15) &&
      (len == 15 || has_prefix(guest, len, "/System/Volumes/Preboot/Cryptexes", 33) ||
       (len == 23 && !memcmp(guest, "/System/Volumes/Preboot", 23))))
    return darwin::is_macos_sealed_guest_path(guest);
  if (!is_cacheable_system_prefix(guest, len)) return false;
  return !darwin::g_macos_ssv || darwin::is_macos_sealed_guest_path(guest);
}

bool sys_cache_lookup(const char* key, size_t klen, uint64_t h, uint32_t gen, uint8_t* kind_out,
                      char* target_out, size_t* tlen_out, uint64_t* dir_ino = nullptr) {
  SysCacheSlot& slot = g_sys_cache[h & (kSysCacheSlots - 1)];
  if (slot.busy.test_and_set(std::memory_order_acquire)) return false;
  bool hit = false;
  if (slot.valid && slot.gen == gen && slot.hash == h && slot.klen == klen &&
      memcmp(slot.key, key, klen) == 0) {
    if (slot.kind == 1 || slot.kind == 3) {
      *kind_out = slot.kind;
      if (dir_ino && slot.kind == 1) *dir_ino = slot.dir_ino;
      hit = true;
    } else if (slot.kind == 2 && target_out && slot.tlen < 256) {
      *kind_out = 2;
      if (tlen_out) *tlen_out = slot.tlen;
      memcpy(target_out, slot.target, slot.tlen + 1);
      hit = true;
    }
  }
  slot.busy.clear(std::memory_order_release);
  return hit;
}

void sys_cache_insert(const char* key, size_t klen, uint64_t h, uint32_t gen, uint8_t kind,
                      const char* target, size_t tlen, uint64_t dir_ino = 0) {
  if (klen >= 256 || (kind == 2 && tlen >= 256)) return;
  SysCacheSlot& slot = g_sys_cache[h & (kSysCacheSlots - 1)];
  if (slot.busy.test_and_set(std::memory_order_acquire)) return;
  slot.valid = false;
  slot.gen = gen;
  slot.hash = h;
  slot.klen = static_cast<uint16_t>(klen);
  slot.kind = kind;
  slot.dir_ino = dir_ino;
  memcpy(slot.key, key, klen + 1);
  if (kind == 2) {
    slot.tlen = static_cast<uint16_t>(tlen);
    memcpy(slot.target, target, tlen + 1);
  } else {
    slot.tlen = 0;
  }
  slot.valid = true;
  slot.busy.clear(std::memory_order_release);
}

}  // namespace

uint64_t cached_sealed_directory_inode(const char* guest) {
  if (!darwin::g_macos_ssv) return 0;
  const size_t len = strlen(guest);
  if (!is_cacheable_system_path(guest, len)) return 0;
  uint8_t kind;
  uint64_t ino = 0;
  sys_cache_lookup(guest, len, fnv1a(guest, len), current_sys_cache_gen(), &kind, nullptr, nullptr, &ino);
  return ino;
}

void set_root(const char* r_in) {
  // Absolute: host paths read back from /proc/self/fd are matched against it.
  char abs[kMax];
  const char* r = realpath(r_in, abs) ? abs : r_in;
  g_root_len = strlen(r);
  while (g_root_len > 1 && r[g_root_len - 1] == '/') --g_root_len;
  memcpy(g_root, r, g_root_len);
  g_root[g_root_len] = 0;
  if (!g_shm[0]) snprintf(g_shm, sizeof g_shm, "%s/../.ikernel-shm", g_root);
  if (g_sys_cache_gen_map) {
    g_sys_cache_gen = &g_local_sys_cache_gen;
    munmap(g_sys_cache_gen_map, 4096);
    g_sys_cache_gen_map = nullptr;
  }
  for (SysCacheSlot& slot : g_sys_cache) slot.valid = false;
  invalidate_sys_cache();
}

void init_shared_cache_gen(std::atomic<uint32_t>* shared_gen) {
  if (!shared_gen) return;
  uint32_t zero = 0;
  shared_gen->compare_exchange_strong(zero, 1u, std::memory_order_acq_rel, std::memory_order_acquire);
  g_sys_cache_gen = shared_gen;
}

bool init_root_cache_gen(std::atomic<uint32_t>* fallback_gen) {
  if (g_sys_cache_gen_map) {
    g_sys_cache_gen = &g_local_sys_cache_gen;
    munmap(g_sys_cache_gen_map, 4096);
    g_sys_cache_gen_map = nullptr;
  }
  if (g_root_len > 1) {
    const char* slash = strrchr(g_root, '/');
    if (slash && slash > g_root) {
      const size_t plen = static_cast<size_t>(slash - g_root);
      const uint64_t rh = fnv1a(g_root, g_root_len);
      char gen_path[kMax + 64];
      if (plen + 40 < sizeof gen_path) {
        snprintf(gen_path, sizeof gen_path, "%.*s/.ikernel-pathgen-%016llx",
                 static_cast<int>(plen), g_root, static_cast<unsigned long long>(rh));
        int fd = open(gen_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (fd >= 0) {
          struct stat st{};
          bool sized = fstat(fd, &st) == 0;
          if (sized && st.st_size < 4096) {
            uint32_t z = 0;
            sized = pwrite(fd, &z, sizeof z, 4092) == static_cast<ssize_t>(sizeof z);
          }
          void* map = sized ? mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0) : MAP_FAILED;
          close(fd);
          if (map != MAP_FAILED) {
            g_sys_cache_gen_map = map;
            init_shared_cache_gen(reinterpret_cast<std::atomic<uint32_t>*>(map));
            return true;
          }
        }
      }
    }
  }
  init_shared_cache_gen(fallback_gen);
  return false;
}

void invalidate_sys_cache() {
  uint32_t next = g_sys_cache_gen->fetch_add(1, std::memory_order_acq_rel) + 1;
  if (next == 0) g_sys_cache_gen->fetch_add(1, std::memory_order_acq_rel);
}

void maybe_invalidate_sys_cache_host(const char* host_path) {
  if (darwin::g_macos_ssv || !host_path) return;
  char guest[kMax];
  if (strip_root(host_path, guest) && is_cacheable_system_prefix(guest, strlen(guest))) {
    invalidate_sys_cache();
  }
}

const char* root() { return g_root; }
size_t root_len() { return g_root_len; }

void set_shm_parent(const char* dir) {
  char abs[kMax];
  snprintf(g_shm, sizeof g_shm, "%s/.ikernel-shm", realpath(dir, abs) ? abs : dir);
}

const char* shm_dir() { return g_shm; }
const char* cwd() { return t_cwd.empty() ? g_cwd : t_cwd.c_str(); }
const char* process_cwd() { return g_cwd; }

void thread_cwd_clear() { t_cwd.clear(); }

void fork_child() {
  // XNU's fdcopy: a child forked by a thread with a directory of its own starts there.
  if (t_cwd.empty()) return;
  strcpy(g_cwd, t_cwd.c_str());
  t_cwd.clear();
}

// Use only on hosts known to allow openat2 (some Android syscall filters
// predate it). Check the entire spelling on every lookup. In particular, no
// cached assumption about a writable directory survives a rename or symlink
// replacement. Resolving symlinks still requires the guest-root rules below.
static bool direct_lookup(const char* path, size_t n, bool follow_last, char* host,
                          struct stat* st_out, bool* have_st) {
#if defined(SYS_openat2) && defined(RESOLVE_NO_SYMLINKS)
  if (!darwin::g_macos_ssv || path[0] != '/' || n < 10 || path[n - 1] == '/') return false;
  if (strncmp(path, "/Users/", 7) && strncmp(path, "/Applications/", 14) &&
      strncmp(path, "/Library/", 9) && strncmp(path, "/private/var/", 13)) return false;
  for (size_t i = 0; i < n; ++i) {
    if (path[i] == 0) return false;
    if (path[i] != '/') continue;
    const char* s = path + i + 1;
    if (*s == '/' || (*s == '.' && (!s[1] || s[1] == '/' ||
        (s[1] == '.' && (!s[2] || s[2] == '/'))))) return false;
  }
  if (!to_host(path, host)) return false;
  struct open_how how{};
  how.flags = O_PATH | O_CLOEXEC;
  // O_PATH | O_NOFOLLOW may pin a final symlink itself, never its target.
  if (!follow_last) how.flags |= O_NOFOLLOW;
  how.resolve = RESOLVE_NO_SYMLINKS;
  // change_fd and fork may neither replace nor inherit the temporary
  // descriptor. Never wait here: the caller can already hold a lock that
  // fork takes after the open guard. The walker needs no descriptor.
  std::unique_lock guard(trap::g_open_lock, std::try_to_lock);
  if (!guard || trap::g_execing) return false;
  int fd = static_cast<int>(syscall(SYS_openat2, AT_FDCWD, host, &how, sizeof how));
  if (fd < 0) return false;
  if (follow_last && st_out && have_st) *have_st = fstat(fd, st_out) == 0;
  close(fd);
  return true;
#else
  return false;
#endif
}

const char* firmlink_root(const char* guest) {
  // The same names as macFirmlinkRoots in tools/fwprep/macos.go. Whole components only.
  for (const char* root : {
           "/Users",
           "/private",
           "/Applications",
           "/Library",
           "/opt",
           "/AppleInternal",
           "/cores",
           "/pkg",
           "/System/Library/Caches",
           "/System/Library/Assets",
           "/System/Library/PreinstalledAssets",
           "/System/Library/AssetsV2",
           "/System/Library/PreinstalledAssetsV2",
           "/System/Library/CoreServices/CoreTypes.bundle/Contents/Library",
           "/System/Library/Speech",
           "/usr/local",
           "/usr/libexec/cups",
           "/usr/share/snmp",
       }) {
    if (guest[0] != '/' || guest[1] != root[1]) continue;
    const size_t len = strlen(root);
    if (!strncmp(guest, root, len) && (!guest[len] || guest[len] == '/')) return root;
  }
  return nullptr;
}

bool (*g_path_of_id)(int32_t, uint64_t, char*, size_t) = nullptr;

// `real` as seen from the root `croot`; see to_process_name().
static bool below_root(const std::string* croot, char* real) {
  if (!croot) return true;
  const size_t n = croot->size();
  if (strncmp(real, croot->c_str(), n) != 0 || (real[n] && real[n] != '/')) return false;
  if (real[n]) memmove(real, real + n, strlen(real + n) + 1);
  else strcpy(real, "/");
  return true;
}

// XNU takes no volume 0 and none above INT_MAX.
bool volfs_name(const char* guest, int32_t* fsid, uint64_t* ino, const char** rest) {
  static constexpr char kVol[] = "/.vol/";
  if (strncmp(guest, kVol, sizeof kVol - 1)) return false;
  const char* s = guest + sizeof kVol - 1;
  auto number = [&s](uint64_t max, uint64_t* out) {
    const char* const first = s;
    for (*out = 0; *s >= '0' && *s <= '9'; ++s) {
      const uint64_t digit = static_cast<uint64_t>(*s - '0');
      if (*out > (max - digit) / 10) return false;
      *out = *out * 10 + digit;
    }
    return s != first;
  };
  uint64_t volume;
  if (!number(INT32_MAX, &volume) || !volume || *s != '/') return false;
  while (*s == '/') ++s;
  if (s[0] == '@' && !s[1]) {  // the volume's root
    *ino = 2;
    ++s;
  } else if (!number(UINT64_MAX, ino) || (*s && *s != '/')) {
    return false;
  }
  *fsid = static_cast<int32_t>(volume);
  *rest = s;
  return true;
}

static int resolve_impl(const char* guest, bool follow_last, char* host_out, char* guest_out,
                        const char* base, bool no_link_anywhere,
                        struct stat* st_out, bool* have_st, bool* missing,
                        const std::string* croot, bool by_id = true) {
  if (have_st) *have_st = false;
  if (missing) *missing = false;
  if (!guest) return darwin::EFAULT_;
  // pending: the rest of the path still to walk; out: the resolved guest prefix.
  char pending[kMax], out[kMax], link[kMax], tmp[kMax];
  size_t plen = strlen(guest);
  if (plen >= kMax) return darwin::ENAMETOOLONG_;
  if (plen == 0) return darwin::ENOENT_;
  memcpy(pending, guest, plen);
  pending[plen] = 0;
  if (g_direct_lookup && !no_link_anywhere && !croot &&
      direct_lookup(pending, plen, follow_last, tmp, st_out, have_st)) {
    if (guest_out) memcpy(guest_out, pending, plen + 1);
    memcpy(host_out, tmp, g_root_len + plen + 1);
    ILOG(kPath, "path %s -> %s", pending, host_out);
    return 0;
  }
  // "/.nofollow/" (XNU vfs_lookup.c lookup_check_for_resolve_prefix) strips the prefix
  // and sets CN_NOFOLLOW_ANY: any symlink encountered during traversal fails with ELOOP
  // (including the final component when follow_last is true), while calls that do not
  // follow the final component (lstat, unlink, rename, open(O_SYMLINK), ...) still
  // address a final symlink itself. Bare "/.nofollow/" resolves to "/".
  static constexpr char kNoFollow[] = "/.nofollow/";
  bool prefixed = false;
  if (plen >= sizeof kNoFollow - 1 && !memcmp(pending, kNoFollow, sizeof kNoFollow - 1)) {
    memmove(pending + 1, pending + sizeof kNoFollow - 1, plen - (sizeof kNoFollow - 1) + 1);
    pending[0] = '/';
    prefixed = true;
  }
  // As in XNU, the object's name takes the place of its id and is looked up like any other,
  // and the path is looked up as it is where the id names nothing in the process's root.
  // A real name (resolve_real) is never an id: g_path_of_id checks the names it finds that way.
  int32_t fsid;
  uint64_t ino;
  const char* rest;
  if (by_id && volfs_name(pending, &fsid, &ino, &rest) && g_path_of_id && g_path_of_id(fsid, ino, tmp, sizeof tmp) &&
      below_root(croot, tmp)) {
    const size_t name = strcmp(tmp, "/") || !*rest ? strlen(tmp) : 0;
    if (name + strlen(rest) >= kMax) return darwin::ENAMETOOLONG_;
    memmove(pending + name, rest, strlen(rest) + 1);
    memcpy(pending, tmp, name);
  }
  size_t olen;
  const auto start_at_root = [&] {
    olen = croot ? croot->size() : 1;
    memcpy(out, croot ? croot->c_str() : "/", olen + 1);
  };
  if (guest[0] == '/') {
    start_at_root();
  } else {
    const char* b = base ? base : cwd();
    olen = strlen(b);
    memcpy(out, b, olen + 1);
  }
  int links = 0;
  size_t pos = 0;
  while (true) {
    while (pending[pos] == '/') ++pos;
    if (!pending[pos]) break;
    size_t end = pos;
    while (pending[end] && pending[end] != '/') ++end;
    size_t n = end - pos;
    bool last = true;
    for (size_t k = end; pending[k]; ++k)
      if (pending[k] != '/') { last = false; break; }
    // "." and ".." are entries of a directory: what they follow has to be one. A file
    // before them is ENOTDIR, as XNU's namei answers, and one that is not there ENOENT.
    if ((n == 1 && pending[pos] == '.') || (n == 2 && pending[pos] == '.' && pending[pos + 1] == '.')) {
      if (!to_host(out, tmp)) return darwin::ENAMETOOLONG_;
      struct stat st;
      if (lstat(tmp, &st) != 0) return darwin::err(errno);
      if (!S_ISDIR(st.st_mode)) return darwin::ENOTDIR_;
      // ".." of the chroot root is the root itself.
      if (n == 2 && !(croot && *croot == std::string_view(out, olen))) pop(out, &olen);
      pos = end;
      continue;
    }
    size_t saved = olen;
    if (!append(out, &olen, pending + pos, n)) return darwin::ENAMETOOLONG_;
    find_name_variant(out, &olen, olen - n);
    pos = end;
    const bool firmlink = is_data_firmlink(out);
    if (last && !follow_last && !firmlink) break;
    // A lookup that may pass through no link is left to the walk below, which answers it.
    const bool cacheable = !prefixed && !no_link_anywhere && is_cacheable_system_path(out, olen);
    uint64_t ch = 0;
    uint32_t cgen = 0;
    ssize_t ln = 0;
    bool gone = false;
    if (cacheable) {
      ch = fnv1a(out, olen);
      // Sample generation before any lookup or lstat so a concurrent mutation that bumps
      // the generation invalidates an in-flight insertion rather than publishing stale state.
      cgen = current_sys_cache_gen();
      uint8_t ckind = 0;
      size_t clen = 0;
      if (sys_cache_lookup(out, olen, ch, cgen, &ckind, link, &clen)) {
        if (ckind == 1 && (!last || !st_out)) continue;
        gone = ckind == 3;
        if (ckind == 2) {
          ln = static_cast<ssize_t>(clen);
          link[ln] = 0;
          goto follow_link;
        }
      }
    }
    if (!to_host(out, tmp)) return darwin::ENAMETOOLONG_;
    struct stat st;
    if (gone || lstat(tmp, &st) != 0) {
      // Nothing can appear on a Mac's sealed volume, so what is missing there stays so: dyld
      // asks for every library of the shared cache by name, at each launch.
      if (!gone && errno == ENOENT) {
        gone = true;
        if (cacheable && darwin::g_macos_ssv) sys_cache_insert(out, olen, ch, cgen, 3, nullptr, 0);
      }
      if (last && missing) *missing = gone;
      // Once an intermediate component does not exist (ENOENT), none of its
      // descendants can be symlinks. Append the remaining normalized components
      // without issuing redundant lstat() calls unless "." or ".." appears,
      // which keeps existing traversal semantics intact.
      if (!last && gone) {
        size_t rp = pos;
        bool has_dot = false;
        while (pending[rp]) {
          while (pending[rp] == '/') ++rp;
          if (!pending[rp]) break;
          size_t re = rp;
          while (pending[re] && pending[re] != '/') ++re;
          size_t rn = re - rp;
          if ((rn == 1 && pending[rp] == '.') ||
              (rn == 2 && pending[rp] == '.' && pending[rp + 1] == '.')) {
            has_dot = true;
            break;
          }
          rp = re;
        }
        if (!has_dot) {
          while (pending[pos]) {
            while (pending[pos] == '/') ++pos;
            if (!pending[pos]) break;
            size_t re = pos;
            while (pending[re] && pending[re] != '/') ++re;
            if (!append(out, &olen, pending + pos, re - pos)) return darwin::ENAMETOOLONG_;
            pos = re;
          }
          if (missing) *missing = true;
          break;
        }
      }
      continue;
    }
    if (!S_ISLNK(st.st_mode)) {
      if (cacheable && S_ISDIR(st.st_mode))
        sys_cache_insert(out, olen, ch, cgen, 1, nullptr, 0, st.st_ino);
      if (last && follow_last && st_out && have_st) {
        *st_out = st;
        *have_st = true;
      }
      continue;
    }
    // A lookup that may not pass through a link at all stops at the first one it meets in
    // the middle of the path, the way XNU's namei answers FSOPT_NOFOLLOW_ANY. A path
    // under "/.nofollow/" (that prefix taken off above) passes through none: that is
    // XNU's own rule (vfs_lookup.c), and the one main's resolver keeps as well.
    if ((prefixed || no_link_anywhere) && !firmlink) return darwin::ELOOP_;
    ln = readlink(tmp, link, sizeof link - 1);
    if (ln <= 0) continue;
    link[ln] = 0;
    if (cacheable) sys_cache_insert(out, olen, ch, cgen, 2, link, static_cast<size_t>(ln));
  follow_link:
    if (!firmlink || strcmp(link, out + sizeof kMacData - 1) != 0) {
      if (last && !follow_last) break;
      if (prefixed || no_link_anywhere || ++links > 32) return darwin::ELOOP_;
    }
    // New pending = link target + rest of the old pending.
    size_t rest = strlen(pending + pos);
    if (static_cast<size_t>(ln) + rest + 1 >= kMax) return darwin::ENAMETOOLONG_;
    memmove(pending + ln, pending + pos, rest + 1);
    memcpy(pending, link, ln);
    pos = 0;
    if (link[0] == '/') {
      start_at_root();
    } else {
      olen = saved; out[olen] = 0;
      if (olen == 0) { out[0] = '/'; out[1] = 0; olen = 1; }
    }
  }
  if (guest_out) memcpy(guest_out, out, olen + 1);
  // Device nodes are the host's (null, zero, random, urandom, tty, ...).
  if (strncmp(out, "/dev/", 5) == 0 && olen < kMax) {
    if (have_st) *have_st = false;
    if (missing) *missing = false;
    // Darwin names a PTY slave /dev/ttysNNN; the host's is /dev/pts/N.
    // (The master, /dev/ptmx, and a slave named /dev/pts/N already pass
    // through unchanged.) The guest name stays /dev/ttysNNN.
    if (strncmp(out, "/dev/ttys", 9) == 0 && out[9]) {
      unsigned ptn = 0;
      bool digits = true;
      for (const char* p = out + 9; *p; ++p) {
        if (*p < '0' || *p > '9' || ptn > 1000000u) { digits = false; break; }
        ptn = ptn * 10 + static_cast<unsigned>(*p - '0');
      }
      if (digits) {
        snprintf(host_out, kMax, "/dev/pts/%u", ptn);
        return 0;
      }
    }
    memcpy(host_out, out, olen + 1);
    return 0;
  }
  if (!to_host(out, host_out)) return darwin::ENAMETOOLONG_;
  ILOG(kPath, "path %s -> %s", guest, host_out);
  return 0;
}

static int resolve_impl(const char* guest, bool follow_last, char* host_out, char* guest_out,
                        const char* base, bool no_link_anywhere,
                        struct stat* st_out, bool* have_st, bool* missing) {
  return resolve_impl(guest, follow_last, host_out, guest_out, base, no_link_anywhere,
                      st_out, have_st, missing, g_chroot.load(std::memory_order_acquire));
}

int fd_guest_path(int fd, char* out, char* sealed_host) {
  char proc[64], host[kMax];
  format_proc_self_fd(proc, sizeof proc, fd);
  ssize_t n = readlink(proc, host, sizeof host);
  if (n <= 0) return darwin::EBADF_;
  if (n == sizeof host) return darwin::ENAMETOOLONG_;
  host[n] = 0;
  const bool rooted = strip_root(host, out);
  if (!rooted) strcpy(out, host);
  if (sealed_host) {
    // The kernel's path to an open directory is already canonical. Keep
    // mutable paths, virtual devices, unlinked directories, and non-directory
    // descriptors (such as O_SYMLINK / O_PATH|O_NOFOLLOW links) on the walk.
    struct stat st{};
    if (rooted && is_cacheable_system_path(out, strlen(out)) &&
        !std::string_view(host).ends_with(" (deleted)") &&
        fstat(fd, &st) == 0 && S_ISDIR(st.st_mode))
      memcpy(sealed_host, host, n + 1);
    else
      sealed_host[0] = 0;
  }
  return 0;
}

int resolve_real(const char* real, bool follow_last, char* host_out, char* guest_out) {
  const std::string* const croot = g_chroot.load(std::memory_order_acquire);
  if (!real || real[0] != '/' || !croot)
    return resolve_impl(real, follow_last, host_out, guest_out, nullptr, false, nullptr, nullptr,
                        nullptr, croot, false);
  while (*real == '/') ++real;
  return resolve_impl(*real ? real : ".", follow_last, host_out, guest_out, "/", false, nullptr,
                      nullptr, nullptr, croot, false);
}

bool to_process_name(char* real) { return below_root(g_chroot.load(std::memory_order_acquire), real); }

bool chrooted() { return g_chroot.load(std::memory_order_acquire) != nullptr; }

const char* process_root() {
  const std::string* const croot = g_chroot.load(std::memory_order_acquire);
  return croot ? croot->c_str() : "/";
}

static int set_cwd(const char* resolved, const struct stat& st, bool thread) {
  if (!S_ISDIR(st.st_mode)) return darwin::ENOTDIR_;
  if (thread) t_cwd = resolved;
  else strcpy(g_cwd, resolved);
  return 0;
}

int chdir_fd(int fd, bool thread) {
  char guest[kMax], sealed[kMax];
  if (int e = fd_guest_path(fd, guest, sealed)) return e;
  struct stat st;
  if (!sealed[0]) {
    char host[kMax], resolved[kMax];
    if (int e = resolve_real(guest, true, host, resolved)) return e;
    if (stat(host, &st) != 0) return darwin::err(errno);
    return set_cwd(resolved, st, thread);
  }
  // The caller can replace fd after the path read. Check that same sealed path.
  if (stat(sealed, &st) != 0) return darwin::err(errno);
  return set_cwd(guest, st, thread);
}

int chdir(const char* guest, bool thread) {
  char host[kMax], resolved[kMax];
  struct stat st;
  bool have_st;
  if (int e = resolve_impl(guest, true, host, resolved, nullptr, false, &st, &have_st, nullptr))
    return e;
  if (!have_st && stat(host, &st) != 0) return darwin::err(errno);
  return set_cwd(resolved, st, thread);
}

// chroot(2): moves the process's root to the directory guest names paths from now on.
// The working directory stays where it was, as XNU leaves it (and a relative name can
// still walk out of the root from there, as on any system). The caller's privilege is
// the syscall's check.
int chroot(const char* guest) {
  char host[kMax], resolved[kMax];
  struct stat st{};
  bool have_st = false;
  if (int e = resolve_impl(guest, true, host, resolved, nullptr, false, &st, &have_st, nullptr))
    return e;
  if (!have_st && stat(host, &st) != 0) return darwin::err(errno);
  if (!S_ISDIR(st.st_mode)) return darwin::ENOTDIR_;
  size_t n = strlen(resolved);
  while (n > 1 && resolved[n - 1] == '/') --n;
  // "/" is the guest's own root: no root of the process's own to keep.
  g_chroot.store(n == 1 ? nullptr : new std::string(resolved, n), std::memory_order_release);
  return 0;
}

int resolve(const char* guest, bool follow_last, char* host_out, char* guest_out,
            const char* base, bool no_link_anywhere) {
  return resolve_impl(guest, follow_last, host_out, guest_out, base, no_link_anywhere,
                      nullptr, nullptr, nullptr);
}

int resolve_stat(const char* guest, bool follow_last, char* host_out, struct stat* st_out,
                 bool* have_st, const char* base, char* guest_out, bool* missing) {
  return resolve_impl(guest, follow_last, host_out, guest_out, base, false, st_out, have_st,
                      missing);
}

namespace {

const char* webkit_cache_dir(const char* guest) {
  if (const char* c = strstr(guest, "/NetworkCache/")) return c;
  return strstr(guest, "/WebKitCache/");
}

bool network_cache_link(const char* src, const char* dst) {
  const char* cache = webkit_cache_dir(src + g_root_len);
  const char* blobs = cache ? strstr(cache, "/Blobs/") : nullptr;
  if (!blobs || strncmp(src, dst, blobs - src)) return false;
  std::string_view record(dst + (blobs - src));
  return record.starts_with("/Records/") && record.ends_with("-blob");
}

// WebKit counts each immutable body once via Blobs and deletes it when only
// that name remains. Android can deny hard links, so give the hash and records
// aliases to one file outside WebKit's non-recursive scan of Blobs.
int publish_blob(int fd, const char* src, const char* dst) {
  std::string body = src;
  uint32_t links = 1;
  if (body.find("/Blobs/.idroid/") != std::string::npos) {
    if (fgetxattr(fd, darwin::kBlobLinks, &links, sizeof links) != sizeof links) return EIO;
  } else {
    struct stat st;
    if (fstat(fd, &st)) return errno;
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1) return EACCES;
    std::string parent = body.substr(0, body.rfind('/') + 1);
    std::string dir = parent + ".idroid";
    std::string target = ".idroid/" + std::to_string(st.st_ino);
    body = parent + target;
    if (mkdir(dir.c_str(), 0700) && errno != EEXIST) return errno;
    if (lstat(dir.c_str(), &st) || !S_ISDIR(st.st_mode)) return ENOTDIR;
    if (fsetxattr(fd, darwin::kBlobLinks, &links, sizeof links, 0)) return errno;
    // Exchange the file and its alias without a window where the hash is missing.
    if (symlink(target.c_str(), body.c_str())) return errno;
    if (syscall(SYS_renameat2, AT_FDCWD, src, AT_FDCWD, body.c_str(), 2 /*RENAME_EXCHANGE*/)) {
      int error = errno;
      unlink(body.c_str());
      return error;
    }
  }
  if (symlink(body.c_str() + g_root_len, dst)) return errno;
  ++links;
  if (!fsetxattr(fd, darwin::kBlobLinks, &links, sizeof links, 0)) return 0;
  int error = errno;
  unlink(dst);
  return error;
}

bool in_guest_root(const char* p) {
  return g_root_len && strncmp(p, g_root, g_root_len) == 0 && p[g_root_len] == '/';
}

bool is_hex(char c) {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool is_roothide_root_name(std::string_view name) {
  if (name.size() != 24 || name.substr(0, 8) != ".jbroot-") return false;
  uint64_t val = 0;
  for (size_t i = 8; i < 24; ++i) {
    char c = name[i];
    uint8_t nib = 0;
    if (c >= '0' && c <= '9') nib = static_cast<uint8_t>(c - '0');
    else if (c >= 'a' && c <= 'f') nib = static_cast<uint8_t>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F') nib = static_cast<uint8_t>(c - 'A' + 10);
    else return false;
    val = (val << 4) | nib;
  }
  uint8_t check = 0;
  for (int b = 1; b <= 7; ++b) check ^= static_cast<uint8_t>(val >> (b * 8));
  return check == static_cast<uint8_t>(val);
}

bool jb_bootstrap_path(const char* p) {
  if (!in_guest_root(p)) return false;
  const char* rel = p + g_root_len;
  if (strncmp(rel, "/private/var/jb", 15) == 0 && (rel[15] == 0 || rel[15] == '/')) return true;
  static constexpr std::string_view kRhParent = "/private/var/containers/Bundle/Application/";
  std::string_view sv(rel);
  if (sv.size() < kRhParent.size() + 24 || sv.substr(0, kRhParent.size()) != kRhParent) return false;
  std::string_view rest = sv.substr(kRhParent.size());
  if (!is_roothide_root_name(rest.substr(0, 24))) return false;
  return rest.size() == 24 || rest[24] == '/';
}

bool is_uuid_suffix(std::string_view s) {
  if (s.size() != 36) return false;
  for (size_t i = 0; i < 36; ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (s[i] != '-') return false;
    } else if (!is_hex(s[i])) {
      return false;
    }
  }
  return true;
}

// Matches target-derived sibling temp filenames used for atomic no-clobber publication
// (`<dst>.tmp`, `<dst>.<suffix>.tmp`, `.<dst>.tmp`, `.<dst>.<suffix>.tmp`, `<dst>.<uuid>`,
// or `<dst>_partial` -> `<dst>`).
bool target_derived_tmp_name(std::string_view src_name, std::string_view dst_name) {
  if (dst_name.empty() || dst_name == "." || dst_name == "..") return false;
  if (!dst_name.ends_with(".tmp") && src_name.ends_with(".tmp")) {
    std::string_view stem = src_name.substr(0, src_name.size() - 4);
    auto matches = [&](std::string_view candidate) {
      if (candidate == dst_name) return true;
      if (candidate.size() <= dst_name.size() + 1) return false;
      if (!candidate.starts_with(dst_name) || candidate[dst_name.size()] != '.') return false;
      std::string_view suffix = candidate.substr(dst_name.size() + 1);
      return !suffix.empty() && suffix.front() != '.' && suffix.back() != '.';
    };
    if (matches(stem)) return true;
    return dst_name.front() != '.' && stem.starts_with('.') && matches(stem.substr(1));
  }
  // Same-directory `<dst>.<uuid>` atomic publication (e.g. ChatGPT Local Work executor).
  if (src_name.size() == dst_name.size() + 1 + 36 &&
      src_name.starts_with(dst_name) &&
      src_name[dst_name.size()] == '.' &&
      is_uuid_suffix(src_name.substr(dst_name.size() + 1))) {
    return true;
  }
  // Same-directory `<dst>_partial` atomic publication (e.g. Telegram Postbox MediaBox).
  static constexpr std::string_view kPartial = "_partial";
  if (!dst_name.ends_with(kPartial) &&
      src_name.size() == dst_name.size() + kPartial.size() &&
      src_name.starts_with(dst_name) &&
      src_name.ends_with(kPartial)) {
    return true;
  }
  return false;
}

bool staged_tmp_publish_link(const char* src, const char* dst) {
  if (!in_guest_root(src) || !in_guest_root(dst)) return false;
  if (webkit_cache_dir(src + g_root_len)) return false;
  const char* src_slash = strrchr(src, '/');
  const char* dst_slash = strrchr(dst, '/');
  if (!src_slash || !dst_slash) return false;
  const size_t dir_len = static_cast<size_t>(src_slash - src);
  if (dir_len != static_cast<size_t>(dst_slash - dst) || memcmp(src, dst, dir_len) != 0)
    return false;
  return target_derived_tmp_name(src_slash + 1, dst_slash + 1);
}

// Where a guest path sits inside one of the mobile Containers directories:
// /private/var/mobile/Containers/<kind><uuid>/... Returns the slash after the UUID, or
// null when the path is not inside that container kind.
const char* container_rest(const char* p, const char* kind) {
  if (!in_guest_root(p)) return nullptr;
  const char* rel = p + g_root_len;
  static constexpr char kPrefix[] = "/private/var/mobile/Containers/";
  const size_t prefix_len = sizeof kPrefix - 1;
  if (strncmp(rel, kPrefix, prefix_len) != 0) return nullptr;
  rel += prefix_len;
  const size_t kind_len = strlen(kind);
  if (strncmp(rel, kind, kind_len) != 0) return nullptr;
  rel += kind_len;
  const std::string_view sv(rel);
  if (sv.size() < 36 || !is_uuid_suffix(sv.substr(0, 36))) return nullptr;
  rel += 36;
  return *rel == '/' ? rel : nullptr;
}

const char* app_data_container_rest(const char* p) {
  if (const char* rest = container_rest(p, "Data/Application/")) return rest;
  return container_rest(p, "Data/PluginKitPlugin/");
}

// An app stages a completed file in its own data container's tmp/ and publishes it into a
// Shared/AppGroup container with a hard link (WhatsApp media sending and downloading, #4336).
// Android SELinux denies link on app_data_file, so copy that cross-container publication.
// Only a source inside the app container's tmp/ and a destination inside Shared/AppGroup
// match; links between AppGroups or from a non-tmp source keep the original error, because
// nothing there says the source is a finished file to dispose of.
bool app_tmp_appgroup_publish_link(const char* src, const char* dst) {
  const char* src_rest = app_data_container_rest(src);
  const char* dst_rest = container_rest(dst, "Shared/AppGroup/");
  if (!src_rest || !dst_rest) return false;
  if (webkit_cache_dir(src + g_root_len) || webkit_cache_dir(dst + g_root_len)) return false;
  if (strncmp(src_rest, "/tmp/", 5) != 0 || src_rest[5] == '\0') return false;
  if (dst_rest[1] == '\0' || dst[strlen(dst) - 1] == '/') return false;
  return true;
}

// WhatsApp also stages outgoing media inside its own app container's tmp/ (from
// tmp/documents/<uuid>/ into tmp/documents/ChatMediaSend/) and materialises sticker `.was`
// files with same-directory links in tmp/documents/. Both ends are temporary staging paths in
// the same container, so copy those same-container publications too; links from tmp/ into the
// rest of the container or across containers still keep the original error.
bool app_tmp_same_container_publish_link(const char* src, const char* dst) {
  const char* src_rest = app_data_container_rest(src);
  const char* dst_rest = app_data_container_rest(dst);
  if (!src_rest || !dst_rest) return false;
  if (webkit_cache_dir(src + g_root_len) || webkit_cache_dir(dst + g_root_len)) return false;
  const size_t src_prefix = static_cast<size_t>(src_rest - src);
  if (src_prefix != static_cast<size_t>(dst_rest - dst) || memcmp(src, dst, src_prefix) != 0)
    return false;
  if (strncmp(src_rest, "/tmp/", 5) != 0 || src_rest[5] == '\0') return false;
  if (strncmp(dst_rest, "/tmp/", 5) != 0 || dst_rest[5] == '\0') return false;
  return dst[strlen(dst) - 1] != '/';
}

// On macOS, BOMCopier (installd / ditto) stages framework symlinks (.BC.D_*) and payload
// files (.BC.T_*) under a temporary ".BC.*" name in the destination directory and publishes
// them with linkat(2) followed by unlink(2), which Android SELinux denies with EACCES.
bool macos_bomcopier_link(const char* src, const char* dst) {
  if (!darwin::g_macos_ssv || !in_guest_root(src) || !in_guest_root(dst)) return false;
  if (webkit_cache_dir(src + g_root_len) || webkit_cache_dir(dst + g_root_len)) return false;
  const char* src_slash = strrchr(src, '/');
  const char* dst_slash = strrchr(dst, '/');
  if (!src_slash || !dst_slash) return false;
  const size_t dir_len = static_cast<size_t>(src_slash - src);
  if (dir_len != static_cast<size_t>(dst_slash - dst) || memcmp(src, dst, dir_len) != 0)
    return false;
  return strncmp(src_slash + 1, ".BC.", 4) == 0;
}

int darwin_to_linux_errno(int de) {
  if (de >= 1 && de <= 34 && de != darwin::EDEADLK_) return de;
  switch (de) {
    case darwin::EDEADLK_: return EDEADLK;
    case darwin::EAGAIN_: return EAGAIN;
    case darwin::ENOTSUP_:
    case darwin::EOPNOTSUPP_: return EOPNOTSUPP;
    case darwin::ELOOP_: return ELOOP;
    case darwin::ENAMETOOLONG_: return ENAMETOOLONG;
    case 69: return EDQUOT;
    case 70: return ESTALE;
    case darwin::EOVERFLOW_: return EOVERFLOW;
    case darwin::ENOATTR_: return ENODATA;
    default: return EIO;
  }
}

// Copies guest-visible `user.*` xattrs (excluding internal `user.idroid.*`
// bookkeeping) directly across the opened descriptors so staged publication
// never drops attributes such as quarantine metadata or resource forks.
int copy_guest_xattrs(int in, int out) {
  std::vector<char> names;
  ssize_t list_len = 0;
  for (int attempt = 0; attempt < 4; ++attempt) {
    ssize_t need = flistxattr(in, nullptr, 0);
    if (need < 0) return (errno == ENOTSUP || errno == EOPNOTSUPP) ? 0 : errno;
    if (need == 0) return 0;
    names.resize(static_cast<size_t>(need));
    list_len = flistxattr(in, names.data(), names.size());
    if (list_len >= 0) break;
    if (errno != ERANGE) return errno;
  }
  if (list_len < 0) return ERANGE;

  std::vector<char> value;
  for (ssize_t i = 0; i < list_len;) {
    const char* key = names.data() + i;
    const size_t avail = static_cast<size_t>(list_len - i);
    const size_t key_len = strnlen(key, avail);
    if (key_len == avail) break;
    i += static_cast<ssize_t>(key_len) + 1;
    if (key_len < 5 || strncmp(key, "user.", 5) != 0 ||
        (key_len >= 12 && strncmp(key, "user.idroid.", 12) == 0)) {
      continue;
    }
    ssize_t val_len = -1;
    bool missing = false;
    for (int attempt = 0; attempt < 4; ++attempt) {
      ssize_t need = fgetxattr(in, key, nullptr, 0);
      if (need < 0) {
        if (errno == ENODATA) {
          missing = true;
          break;
        }
        return errno;
      }
      if (need == 0) {
        val_len = 0;
        break;
      }
      value.resize(static_cast<size_t>(need));
      val_len = fgetxattr(in, key, value.data(), value.size());
      if (val_len >= 0) break;
      if (errno == ENODATA) {
        missing = true;
        break;
      }
      if (errno != ERANGE) return errno;
    }
    if (missing) continue;
    if (val_len < 0) return ERANGE;
    const void* data = val_len > 0 ? value.data() : "";
    if (fsetxattr(out, key, data, static_cast<size_t>(val_len), 0) != 0) return errno;
  }
  return 0;
}

// Android SELinux denies file:link / lnk_file:link on app_data_file (EACCES), which breaks
// dpkg's status-old and .dpkg-tmp backup hard links under /private/var/jb, same-directory
// staged `.tmp` atomic publication, an app publishing a tmp/ file into a Shared/AppGroup
// container or within its own tmp/, and macOS BOMCopier `.BC.*` symlink/file publication.

// Materialize an atomic sibling copy (or symlink) with preserved guest metadata/xattrs
// and publish via RENAME_NOREPLACE so EEXIST semantics stay intact.
int copy_file_link(const char* src, const char* dst, bool allow_symlink, bool single_link_only,
                   int fallback_error) {
  struct stat st;
  if (lstat(src, &st) != 0) return errno;
  if (S_ISLNK(st.st_mode)) {
    if (!allow_symlink) return fallback_error;
  } else if (!S_ISREG(st.st_mode)) {
    return (allow_symlink || S_ISDIR(st.st_mode)) ? EPERM : fallback_error;
  } else if (single_link_only && st.st_nlink != 1) {
    return fallback_error;
  }
  struct stat dst_st;
  if (lstat(dst, &dst_st) == 0) return EEXIST;

  static std::atomic<uint64_t> seq{0};
  const char* slash = strrchr(dst, '/');
  std::string dir = slash ? std::string(dst, static_cast<size_t>(slash - dst + 1)) : std::string();
  char suffix[64];
  snprintf(suffix, sizeof suffix, ".idroid-link-%d-%llu",
           static_cast<int>(syscall(SYS_gettid)),
           static_cast<unsigned long long>(seq.fetch_add(1, std::memory_order_relaxed)));
  std::string tmp = dir + suffix;

  if (S_ISLNK(st.st_mode)) {
    char target[kMax];
    ssize_t len = readlink(src, target, sizeof target - 1);
    if (len < 0) return errno;
    target[len] = '\0';
    if (symlink(target, tmp.c_str()) != 0) return errno;
    struct timespec ts[2] = {st.st_atim, st.st_mtim};
    (void)utimensat(AT_FDCWD, tmp.c_str(), ts, AT_SYMLINK_NOFOLLOW);
    if (syscall(SYS_renameat2, AT_FDCWD, tmp.c_str(), AT_FDCWD, dst, 1u /*RENAME_NOREPLACE*/) != 0) {
      int e = errno;
      unlink(tmp.c_str());
      return e;
    }
    return 0;
  }

  int in = open(src, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (in < 0) return (!allow_symlink && errno == ELOOP) ? fallback_error : errno;
  if (fstat(in, &st) != 0) {
    int e = errno;
    close(in);
    return e;
  }
  if (!S_ISREG(st.st_mode)) {
    close(in);
    return (allow_symlink || S_ISDIR(st.st_mode)) ? EPERM : fallback_error;
  }
  if (single_link_only && st.st_nlink != 1) {
    close(in);
    return fallback_error;
  }
  darwin::apply_guest_mode(st, src, in, false);
  int out = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (out < 0) {
    int e = errno;
    close(in);
    return e;
  }
  // Ensure owner rw even under a restrictive umask (e.g. 0222), since Linux requires
  // owner write permission on the inode to write user.* extended attributes.
  int copy_err = fchmod(out, 0600) != 0 ? errno : 0;
  char buf[65536];
  while (!copy_err) {
    ssize_t n = read(in, buf, sizeof buf);
    if (n < 0) {
      if (errno == EINTR) continue;
      copy_err = errno;
      break;
    }
    if (n == 0) break;
    for (ssize_t w = 0; w < n;) {
      ssize_t k = write(out, buf + w, static_cast<size_t>(n - w));
      if (k < 0) {
        if (errno == EINTR) continue;
        copy_err = errno;
        break;
      }
      w += k;
    }
    if (copy_err) break;
  }
  if (!copy_err) copy_err = copy_guest_xattrs(in, out);
  if (!copy_err) {
    int64_t cr_sec = st.st_ctim.tv_sec, cr_nsec = st.st_ctim.tv_nsec;
    (void)darwin::get_guest_crtime(src, in, false, &cr_sec, &cr_nsec);
    if (int de = darwin::set_guest_crtime(tmp.c_str(), out, cr_sec, cr_nsec, false))
      copy_err = darwin_to_linux_errno(de);
  }
  if (!copy_err) {
    uint32_t flags = 0;
    int de = darwin::read_guest_flags(src, in, false, &flags, nullptr);
    if (de == 0) {
      if (darwin::g_macos_ssv) flags &= ~darwin::UF_TRACKED_;
      if (flags) {
        if (int sde = darwin::set_guest_flags(tmp.c_str(), out, flags, false))
          copy_err = darwin_to_linux_errno(sde);
      }
    } else if (de != darwin::ENOTSUP_ && de != darwin::EOPNOTSUPP_) {
      copy_err = darwin_to_linux_errno(de);
    }
  }
  if (!copy_err) {
    if (int de = darwin::set_owner(tmp.c_str(), out, st.st_uid, st.st_gid, false, true))
      copy_err = darwin_to_linux_errno(de);
  }
  if (!copy_err) {
    const uint32_t perms = st.st_mode & 07777;
    if (int de = darwin::set_guest_mode(tmp.c_str(), out, perms, false)) {
      copy_err = darwin_to_linux_errno(de);
    } else if (((perms & 0777) | 0600) != perms) {
      uint16_t v = static_cast<uint16_t>(perms);
      if (fsetxattr(out, darwin::kModeAttr, &v, sizeof v, 0) != 0 &&
          errno != ENOTSUP && errno != EOPNOTSUPP) {
        copy_err = errno;
      }
    }
  }
  if (!copy_err) {
    const struct timespec times[2] = {st.st_atim, st.st_mtim};
    if (futimens(out, times) != 0) copy_err = errno;
  }
  close(in);
  if (close(out) != 0 && !copy_err) copy_err = errno;
  if (copy_err) {
    unlink(tmp.c_str());
    return copy_err;
  }
  if (syscall(SYS_renameat2, AT_FDCWD, tmp.c_str(), AT_FDCWD, dst, 1u /*RENAME_NOREPLACE*/) != 0) {
    int e = errno;
    unlink(tmp.c_str());
    return e;
  }
  return 0;
}

bool same_cache_blob_alias(const char* name, const char* body, const char* backing) {
  const size_t prefix = static_cast<size_t>(backing - body);
  if (strncmp(body, name, prefix) != 0) return false;
  const char* tail = name + prefix;
  if (strncmp(tail, "/Blobs/", 7) == 0) return strchr(tail + 7, '/') == nullptr;
  return strncmp(tail, "/Records/", 9) == 0 && std::string_view(tail).ends_with("-blob");
}

}  // namespace

int link_fallback(const char* src, const char* dst, int error) {
  if (error != EACCES && error != EPERM) return error;
  if (!in_guest_root(src) || !in_guest_root(dst)) return error;
  if (network_cache_link(src, dst)) {
    struct stat st;
    if (!lstat(dst, &st)) return EEXIST;
    int fd = open(src, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return errno;
    error = flock(fd, LOCK_EX) ? errno : publish_blob(fd, src, dst);
    close(fd);
    return error;
  }
  if (jb_bootstrap_path(src) && jb_bootstrap_path(dst)) {
    return copy_file_link(src, dst, /*allow_symlink=*/true, /*single_link_only=*/false, error);
  }
  if (staged_tmp_publish_link(src, dst)) {
    return copy_file_link(src, dst, /*allow_symlink=*/false, /*single_link_only=*/true, error);
  }
  if (app_tmp_appgroup_publish_link(src, dst)) {
    return copy_file_link(src, dst, /*allow_symlink=*/false, /*single_link_only=*/true, error);
  }
  if (app_tmp_same_container_publish_link(src, dst)) {
    return copy_file_link(src, dst, /*allow_symlink=*/false, /*single_link_only=*/true, error);
  }
  if (macos_bomcopier_link(src, dst)) {
    return copy_file_link(src, dst, /*allow_symlink=*/true, /*single_link_only=*/true, error);
  }
  return error;
}

bool blob_alias(const char* name, char* body) {
  if (strncmp(name, g_root, g_root_len) || name[g_root_len] != '/' || !webkit_cache_dir(name + g_root_len))
    return false;
  // The link's own target, in one of the two forms publish_blob writes: the hash's
  // ".idroid/INODE" beside it in Blobs, or a record's guest path to that file. A guest's link
  // that only leads through one of them is the guest's, and stays a link.
  char target[kMax];
  const ssize_t n = readlink(name, target, sizeof target - 1);
  if (n <= 0) return false;
  target[n] = 0;
  const char* slash = strrchr(name, '/');
  int len;
  if (!strncmp(target, ".idroid/", 8)) {
    if (slash - name < 6 || strncmp(slash - 6, "/Blobs", 6)) return false;
    len = snprintf(body, kMax, "%.*s/%s", static_cast<int>(slash - name), name, target);
  } else if (target[0] == '/') {
    len = snprintf(body, kMax, "%s%s", g_root, target);
  } else {
    return false;
  }
  if (len < 0 || static_cast<size_t>(len) >= kMax) return false;
  // The body is in the same cache's Blobs/.idroid, named by its inode, and counts its links.
  const char* backing = strstr(body, "/Blobs/.idroid/");
  if (!backing || !same_cache_blob_alias(name, body, backing)) return false;
  const char* inode = backing + strlen("/Blobs/.idroid/");
  if (!*inode || strspn(inode, "0123456789") != strlen(inode)) return false;
  struct stat st;
  uint32_t links;
  return !lstat(body, &st) && S_ISREG(st.st_mode) &&
         lgetxattr(body, darwin::kBlobLinks, &links, sizeof links) == sizeof links;
}

int unlink_file(const char* name) {
  if (strncmp(name, g_root, g_root_len) || name[g_root_len] != '/' ||
      !webkit_cache_dir(name + g_root_len) ||
      (!strstr(name + g_root_len, "/Blobs/") && !std::string_view(name).ends_with("-blob")))
    return unlink(name);
  char body[kMax];
  if (resolve(name + g_root_len, true, body) || !strcmp(body, name)) return unlink(name);
  const char* backing = strstr(body, "/Blobs/.idroid/");
  if (!backing || !same_cache_blob_alias(name, body, backing)) return unlink(name);
  int fd = open(body, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0) return errno == ENOENT ? unlink(name) : -1;
  uint32_t links;
  int error = 0;
  if (flock(fd, LOCK_EX)) error = errno;
  else if (fgetxattr(fd, darwin::kBlobLinks, &links, sizeof links) != sizeof links || !links) {
    error = unlink(name) ? errno : 0;
  } else {
    --links;
    if (fsetxattr(fd, darwin::kBlobLinks, &links, sizeof links, 0)) error = errno;
    else if (unlink(name)) {
      error = errno;
      ++links;
      fsetxattr(fd, darwin::kBlobLinks, &links, sizeof links, 0);
    } else if (!links && unlink(body)) error = errno;
  }
  close(fd);
  if (!error) return 0;
  errno = error;
  return -1;
}

}  // namespace idroid::path
