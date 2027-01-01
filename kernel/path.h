// SPDX-License-Identifier: GPL-3.0-or-later

// Guest paths: the guest's "/" is the rootfs directory on the host. Symbolic links are
// resolved here, component by component, so that absolute link targets stay inside the
// root (the firmware has many: /var -> private/var, /System/Cryptexes/OS -> ...).
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

struct stat;

namespace idroid::darwin { extern bool g_macos_ssv; }

namespace idroid::path {

inline constexpr size_t kMax = 4096;

// Set once at startup on hosts that allow openat2.
inline bool g_direct_lookup = false;

// Whether a name ends in a slash (but is not "/"): it asks for the directory its last component
// names, so namei follows a last link whatever the call's flags say (and refuses it under
// *_NOFOLLOW_ANY), and what it finds has to be a directory. The resolver drops the slash.
inline bool names_directory(const char* guest) {
  const size_t n = guest ? strlen(guest) : 0;
  return n > 1 && guest[n - 1] == '/';
}

// Fast decimal formatters for hot /proc and shm paths (avoids __vfprintf overhead).
inline char* append_u64(char* dst, char* end, uint64_t v) {
  char tmp[24];
  int n = 0;
  do {
    tmp[n++] = static_cast<char>('0' + (v % 10));
    v /= 10;
  } while (v);
  while (n > 0 && dst < end) *dst++ = tmp[--n];
  return dst;
}

inline char* append_int(char* dst, char* end, int v) {
  if (v < 0) {
    if (dst < end) *dst++ = '-';
    return append_u64(dst, end, static_cast<uint64_t>(-static_cast<int64_t>(v)));
  }
  return append_u64(dst, end, static_cast<uint64_t>(v));
}

inline char* append_str(char* dst, char* end, const char* s, size_t len) {
  const size_t room = dst < end ? static_cast<size_t>(end - dst) : 0;
  const size_t n = len < room ? len : room;
  if (n) memcpy(dst, s, n);
  return dst + n;
}

inline void format_proc_self_fd(char* dst, size_t cap, int fd) {
  if (!cap) return;
  char* end = dst + cap - 1;
  char* p = append_str(dst, end, "/proc/self/fd/", 14);
  p = append_int(p, end, fd);
  *p = '\0';
}

inline void format_proc_self_fdinfo(char* dst, size_t cap, int fd) {
  if (!cap) return;
  char* end = dst + cap - 1;
  char* p = append_str(dst, end, "/proc/self/fdinfo/", 18);
  p = append_int(p, end, fd);
  *p = '\0';
}

inline void format_proc_pid(char* dst, size_t cap, int pid, const char* suffix) {
  if (!cap) return;
  char* end = dst + cap - 1;
  char* p = append_str(dst, end, "/proc/", 6);
  p = append_int(p, end, pid);
  p = append_str(p, end, suffix, strlen(suffix));
  *p = '\0';
}

inline void format_proc_pid_fd(char* dst, size_t cap, int pid, int fd) {
  if (!cap) return;
  char* end = dst + cap - 1;
  char* p = append_str(dst, end, "/proc/", 6);
  p = append_int(p, end, pid);
  p = append_str(p, end, "/fd/", 4);
  p = append_int(p, end, fd);
  *p = '\0';
}

inline void format_shm_mem(char* dst, size_t cap, const char* shm, int id) {
  if (!cap) return;
  char* end = dst + cap - 1;
  char* p = append_str(dst, end, shm, strlen(shm));
  p = append_str(p, end, "/mem-", 5);
  p = append_int(p, end, id);
  *p = '\0';
}

// True when a guest path carries Darwin's "/.nofollow/" prefix (XNU CN_NOFOLLOW_ANY).
inline bool has_nofollow_prefix(const char* guest) {
  return guest && strncmp(guest, "/.nofollow/", 11) == 0;
}

// The firmlink of a Mac (/Users, /usr/local) a guest path is or is below, or nullptr.
const char* firmlink_root(const char* guest);
// A firmlink by its name on the Data volume (/System/Volumes/Data/Users). tools/fwprep lays a
// link there to the same path outside it (macFirmlinkRoots): no link to the guest but the
// folder itself, which every lookup passes through, its last component's included.
inline constexpr char kMacData[] = "/System/Volumes/Data";
inline bool is_data_firmlink(const char* guest) {
  constexpr size_t n = sizeof kMacData - 1;
  if (!darwin::g_macos_ssv || strncmp(guest, kMacData, n) != 0) return false;
  const char* root = firmlink_root(guest + n);
  return root && !strcmp(root, guest + n);
}

void set_root(const char* host_root);
const char* root();
size_t root_len();
// Installs a cross-process shared generation counter for the system path cache (optional;
// falls back to a process-local counter in standalone tests).
void init_shared_cache_gen(std::atomic<uint32_t>* shared_gen);
// Maps a root-anchored shared generation page beside root() so independent ikernel
// invocations sharing the same root (such as --scratch beside a booted guest) invalidate
// each other's system path caches; falls back to fallback_gen if the parent is not writable.
bool init_root_cache_gen(std::atomic<uint32_t>* fallback_gen = nullptr);
// Invalidates cached system path components across all processes sharing the generation counter.
void invalidate_sys_cache();
// Invalidates the system path cache when a host-side guest mutation touches a cached iOS prefix.
void maybe_invalidate_sys_cache_host(const char* host_path);

// Strips root() from host_path when host_path is root() itself or a descendant under root()/.
inline bool strip_root(const char* host_path, char* guest_out) {
  const size_t rl = root_len();
  if (!rl || !host_path || strncmp(host_path, root(), rl) != 0) return false;
  if (rl == 1 && root()[0] == '/') {
    strcpy(guest_out, host_path);
    return true;
  }
  if (host_path[rl] != '\0' && host_path[rl] != '/') return false;
  strcpy(guest_out, host_path[rl] ? host_path + rl : "/");
  return true;
}
// The host directory of this boot's shared memory files (POSIX shared memory and
// semaphores, IOSurfaces, memory entries): .ikernel-shm beside the root, where the guest
// cannot list or clean it. A boot empties it. set_shm_parent puts it in another directory
// (--scratch), so that a program can run beside a system booted on the same root.
void set_shm_parent(const char* host_dir);
const char* shm_dir();
// The calling thread's working directory (a resolved guest path): its own, or else the
// process's.
const char* cwd();
// The process-wide working directory, ignoring any calling-thread override.
const char* process_cwd();
// Changes the process's working directory, or with thread the calling thread's own
// (__pthread_chdir); returns 0 or a Darwin errno.
int chdir(const char* guest, bool thread = false);
int chdir_fd(int fd, bool thread = false);
// Moves the process's root directory to the directory guest names (chroot(2)); returns 0
// or a Darwin errno. Absolute names, ".." at the root and absolute link targets stay
// inside it; the working directory is left where it was.
int chroot(const char* guest);
// Two kinds of name differ once a process has moved its root. The names this kernel keeps
// (guest_out below, cwd(), fd_guest_path(), a process's executable) are real: they start at
// the guest's own root, so that they mean the same file to every process. The names a
// process gives and is given start at its root. resolve() takes the second kind;
// resolve_real() takes one of the first, and to_process_name() makes the second of it in
// place, or leaves it and returns false where the file is outside the process's root.
// Without a chroot the two are the same.
int resolve_real(const char* real, bool follow_last, char* host_out, char* guest_out = nullptr);
bool to_process_name(char* real);
// Whether chroot(2) has moved this process's root off the guest's own "/", and that root as
// a real name ("/" until then).
bool chrooted();
const char* process_root();
// As seen through /proc/self/fd, a real name. If supplied, sealed_host receives the
// canonical host path only for a sealed system entry. Empty otherwise.
int fd_guest_path(int fd, char* out, char* sealed_host = nullptr);
// The calling thread goes back to the process's working directory (__pthread_fchdir(-1)).
void thread_cwd_clear();
// In a child just forked: the forking thread's own directory becomes the process's.
void fork_child();

// Reads "/.vol/FSID/OBJID[/NAME...]"; `rest` is what follows the id. False for another path.
bool volfs_name(const char* guest, int32_t* fsid, uint64_t* ino, const char** rest);

// The real name of a file by volume and inode, for /.vol/FSID/OBJID paths (the kernel sets
// it; without it such a path names nothing).
extern bool (*g_path_of_id)(int32_t fsid, uint64_t ino, char* out, size_t cap);

// Resolves a guest path (relative to cwd or dirfd_guest_path if not null, both real names)
// to a host path. guest_out receives the real name.
// follow_last: resolve a symbolic link in the last component. Returns 0 or a Darwin
// errno (ELOOP, ENAMETOOLONG). A missing component is not an error here: the host call
// on the result reports it. A path that begins "/.nofollow/" loses that prefix and forbids
// traversing any symbolic link (ELOOP for intermediate links, and for the last component
// when follow_last is true), matching XNU's lookup_check_for_resolve_prefix / CN_NOFOLLOW_ANY.
// no_link_anywhere, when true, applies the same restriction for explicit flags such as
// FSOPT_NOFOLLOW_ANY. A path that begins "/.vol/FSID/OBJID" names that object, as XNU's namei
// reads it (CONFIG_VOLFS); an id that names nothing in the process's root is left as it is.
int resolve(const char* guest, bool follow_last, char* host_out, char* guest_out = nullptr,
            const char* base_guest = nullptr, bool no_link_anywhere = false);
// Like resolve(), and also gives the final component's lstat metadata, where the walk took
// one that is not a link, so the caller need not stat the same file again. have_st says
// whether it did. missing says that the walk found nothing there, for the same reason (never
// for a device: /dev is not looked up by the walk).
int resolve_stat(const char* guest, bool follow_last, char* host_out, struct stat* st_out,
                 bool* have_st, const char* base_guest = nullptr, char* guest_out = nullptr,
                 bool* missing = nullptr);

// For a resolved guest path, the inode of a directory the walker already saw on
// the sealed macOS system volume. Zero for a miss, a link or a mutable path.
uint64_t cached_sealed_directory_inode(const char* guest);

// Resolved host paths. After link fails, return the Linux errno or zero for
// a shared WebKit cache body (NetworkCache on iOS, WebKitCache on macOS),
// /private/var/jb backups, same-directory target-derived `.tmp`, `.<uuid>`, or `_partial` staged
// publication, or an app data container's tmp/ file published into a
// Shared/AppGroup container or elsewhere under the same app data container's
// tmp/. The staged `.tmp` and temporary-container copy fallbacks assume the
// source file is complete and will be discarded; they create independent
// inodes, so subsequent writes through the source are not visible through the
// destination.

// unlink_file follows unlink(2)'s return convention.
int link_fallback(const char* src, const char* dst, int error);
int unlink_file(const char* name);
// Whether the host path name is one of the links link_fallback made for a WebKit cache body
// (the hash in Blobs, a record) where a hard link was denied: body gets the file it stands for.
bool blob_alias(const char* name, char* body);

}  // namespace idroid::path
