// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of fchmod_extended (syscall 283, kernel/bsd_fs.cpp), which macOS daemons call
// to change a descriptor's owner, mode and ACL in one go. The guest's owner and mode are
// kept in the host's user.idroid.* extended attributes, so an id of -1 has to leave what the
// file already has rather than record 0xffffffff as its owner, and a mode of -1 has to leave
// the mode alone. As fchown()'s and setattrlist's, only the superuser may move an owner, and
// the owner may set the group to one of its own; an all-(-1) call changes nothing and is
// allowed for anyone holding the descriptor.
//   scripts/test-host.sh
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/cred.h"
#include "../../kernel/darwin.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/trap.h"

namespace idroid::trap {
int chown_fd_or_path(const char* hp, int fd, uint32_t uid, uint32_t gid, bool follow,
                     bool as_dir = false);
int chmod_fd_or_path(const char* hp, int fd, uint32_t mode, bool follow, bool as_dir = false);
}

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

// What the guest's own stat() would report for the descriptor.
static bool guest_state(int fd, uint32_t* mode, uint32_t* uid, uint32_t* gid) {
  struct stat st;
  if (fstat(fd, &st) != 0) return false;
  darwin::apply_guest_mode(st, nullptr, fd);
  *mode = st.st_mode & 07777;
  *uid = st.st_uid;
  *gid = st.st_gid;
  return true;
}

int main() {
  shm::init();
  trap::init_ino_cache();
  proc::init_first(getpid());  // the caller's credentials, as root

  const char* dir = getenv("TMPDIR");
  if (!dir || !*dir) dir = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";

  char path[512];
  snprintf(path, sizeof path, "%s/fchmodext-XXXXXX", dir);
  int fd = mkstemp(path);
  if (fd < 0) fatal("mkstemp %s: %s", path, strerror(errno));
  int closed = open(path, O_RDONLY);
  if (closed < 0) fatal("open %s: %s", path, strerror(errno));
  close(closed);  // a descriptor that is really closed

  uint32_t mode = 0, uid = 0, gid = 0;
  guest_state(fd, &mode, &uid, &gid);
  const uint32_t owner_uid = uid, owner_gid = gid;

  check(fchmod_extended(fd, 0xffffffffu, 0xffffffffu, 0444) == 0, "a read-only mode is set");
  check(guest_state(fd, &mode, &uid, &gid) && mode == 0444, "the guest sees mode 0444");

  check(fchmod_extended(fd, 501, 0xffffffffu, -1) == 0, "a uid alone is changed");
  check(guest_state(fd, &mode, &uid, &gid) && uid == 501 && gid == owner_gid && mode == 0444,
        "the guest sees the new uid with the gid and the mode kept");

  check(fchmod_extended(fd, 0xffffffffu, 502, -1) == 0, "a gid alone is changed");
  check(guest_state(fd, &mode, &uid, &gid) && uid == 501 && gid == 502 && mode == 0444,
        "the guest sees the new gid with the uid and the mode kept");

  check(fchmod_extended(fd, 0xffffffffu, 0xffffffffu, 0644) == 0, "a group-readable mode is set");
  check(guest_state(fd, &mode, &uid, &gid) && mode == 0644 && uid == 501 && gid == 502,
        "the guest sees mode 0644 with the owner kept");

  check(fchmod_extended(fd, 0xffffffffu, 0xffffffffu, -1) == 0, "nothing to change succeeds");
  check(guest_state(fd, &mode, &uid, &gid) && mode == 0644 && uid == 501 && gid == 502,
        "an all-(-1) call leaves the file as it was");

  // libSystem's acl_set_fd: "no id" is KAUTH_UID_NONE, and only the ACL is given.
  uint8_t acl[darwin::kFilesecHeader + darwin::kAclEntrySize] = {}, got[darwin::kAclMaxSize];
  const uint32_t magic = darwin::kFilesecMagic, entries = 1;
  memcpy(acl, &magic, 4);
  memcpy(acl + 36, &entries, 4);
  uint32_t uid0 = 0, gid0 = 0, mode0 = 0;
  guest_state(fd, &mode0, &uid0, &gid0);
  check(fchmod_extended(fd, proc::kAuthIdNone, proc::kAuthIdNone, -1, acl, sizeof acl) == 0 &&
            darwin::get_guest_acl(nullptr, fd, true, got, sizeof got) == static_cast<ssize_t>(sizeof acl) &&
            !memcmp(got, acl, sizeof acl),
        "an ACL is kept");
  guest_state(fd, &mode, &uid, &gid);
  check(uid == uid0 && gid == gid0 && mode == mode0, "and the owner, the group and the mode stay");
  check(fchmod_extended(fd, proc::kAuthIdNone, proc::kAuthIdNone, -1, acl, 0) == 0 &&
            darwin::get_guest_acl(nullptr, fd, true, got, sizeof got) == 0,
        "an ACL is removed");
  // On an attached read-only volume nothing changes, the ACL before the mode neither.
  darwin::g_read_only_folders = [] { return true; };
  darwin::g_on_attached_volume = [](const char*) { return true; };
  check(fchmod_extended(fd, 601, 602, 0600, acl, sizeof acl) == EROFS, "a read-only volume's file is EROFS");
  check(fchmod_extended(fd, proc::kAuthIdNone, proc::kAuthIdNone, -1, acl, sizeof acl) == EROFS,
        "and so is its ACL alone");
  check(fchmod_extended(fd, proc::kAuthIdNone, proc::kAuthIdNone, -1) == 0, "no change is no error there");
  darwin::g_read_only_folders = nullptr;
  darwin::g_on_attached_volume = nullptr;
  guest_state(fd, &mode, &uid, &gid);
  check(uid == uid0 && gid == gid0 && mode == mode0 &&
            darwin::get_guest_acl(nullptr, fd, true, got, sizeof got) == 0,
        "the read-only volume's file is as it was");
  check(fchmod_extended(fd, 601, 602, 0600) == 0, "a new owner and mode together");
  check(guest_state(fd, &mode, &uid, &gid) && mode == 0600 && uid == 601 && gid == 602,
        "the guest sees both of them");

  check(fchmod_extended(-1, 0xffffffffu, 0xffffffffu, 0644) == EBADF, "a bad descriptor is EBADF");
  check(fchmod_extended(closed, 501, 502, 0644) == EBADF, "a closed descriptor is EBADF");

  // A second file, so an ordinary caller has one of its own to change the group of.
  char other[512];
  snprintf(other, sizeof other, "%s/fchmodext-XXXXXX", dir);
  int other_fd = mkstemp(other);
  if (other_fd < 0) fatal("mkstemp %s: %s", other, strerror(errno));
  check(fchmod_extended(other_fd, 4321, 502, -1) == 0, "root hands the second file to uid 4321");
  check(guest_state(other_fd, &mode, &uid, &gid) && uid == 4321 && gid == 502,
        "the guest sees the second file under uid 4321 with gid 502");

  // As fchown()'s and setattrlist's, a non-root caller may not move an owner, and may only
  // move the group of a file it owns (proc::assume_identity, as setuid() does).
  check(proc::assume_identity(4321, 4321) == 0, "the caller assumes an ordinary identity");
  check(fchmod_extended(fd, 0xffffffffu, 0xffffffffu, -1) == 0,
        "an all-(-1) call is allowed for anyone with the descriptor");
  check(fchmod_extended(fd, 501, 502, 0600) == EPERM, "moving the owner to a third party is EPERM");
  check(fchmod_extended(fd, proc::kAuthIdNone, proc::kAuthIdNone, -1) == 0, "no id is no change for anyone");
  check(fchmod_extended(fd, 4321, 0xffffffffu, -1) == EPERM,
        "taking over another user's file is EPERM");
  check(fchmod_extended(fd, 0xffffffffu, 4321, -1) == EPERM,
        "changing another user's file's group is EPERM");
  check(guest_state(fd, &mode, &uid, &gid) && uid == 601 && gid == 602 && mode == 0600,
        "a refused change leaves the owner, the group and the mode as they were");
  check(fchmod_extended(other_fd, 0xffffffffu, 4321, -1) == 0, "an owner may set its own group");
  check(guest_state(other_fd, &mode, &uid, &gid) && uid == 4321 && gid == 4321,
        "the guest sees the second file under uid 4321 with gid 4321");

  // An O_PATH descriptor (O_EVTONLY's), on which Linux takes no extended attribute calls: the
  // recorded owner counts there too, and a recorded mode is replaced.
  check(fchmod_extended(other_fd, 0xffffffffu, 0xffffffffu, 0444) == 0, "an owner may set the mode");
  const int event_fd = open(other, O_PATH | O_CLOEXEC);
  check(fchmod_extended(event_fd, proc::kAuthIdNone, proc::kAuthIdNone, 0640, acl, sizeof acl) == 0 &&
            darwin::get_guest_acl(nullptr, other_fd, true, got, sizeof got) == static_cast<ssize_t>(sizeof acl),
        "an owner may give an ACL and a mode through an O_PATH descriptor");
  check(guest_state(other_fd, &mode, &uid, &gid) && uid == 4321 && mode == 0640,
        "the guest sees mode 0640 with the owner kept");
  close(event_fd);

  check(proc::assume_identity(proc::kAuthIdNone, proc::kAuthIdNone) == 0, "the caller returns to root");
  check(fchmod_extended(fd, 501, 502, 0600) == 0, "root may move the owner again");

  // Back to the file's own owner, so the next run starts from the same state.
  check(fchmod_extended(fd, owner_uid, owner_gid, 0600) == 0, "the owner returns to the caller's");

  // chown/lchown/fchown/fchownat: group authorization and set-ID clearing (XNU semantics).
  const uint32_t supp[] = {505};
  check(proc::set_groups(supp, 1) == 0, "root adds supplementary group 505");
  check(fchmod_extended(other_fd, 4321, 502, 02755) == 0, "root marks other_fd 4321:502 mode 02755");
  char other_dir[512];
  snprintf(other_dir, sizeof other_dir, "%s/fchmodext-dir-XXXXXX", dir);
  if (!mkdtemp(other_dir)) fatal("mkdtemp %s: %s", other_dir, strerror(errno));
  int other_dir_fd = open(other_dir, O_RDONLY);
  if (other_dir_fd < 0) fatal("open %s: %s", other_dir, strerror(errno));
  check(fchmod_extended(other_dir_fd, 4321, 502, 02755) == 0,
        "root marks other_dir 4321:502 mode 02755");
  char link_path[512];
  snprintf(link_path, sizeof link_path, "%s/fchmodext-lnk-XXXXXX", dir);
  int ltmp = mkstemp(link_path);
  if (ltmp < 0) fatal("mkstemp %s: %s", link_path, strerror(errno));
  close(ltmp);
  unlink(link_path);
  const char* other_base = strrchr(other, '/');
  other_base = other_base ? other_base + 1 : other;
  if (symlink(other_base, link_path) != 0) fatal("symlink %s: %s", link_path, strerror(errno));
  struct stat st_link{}, st_other{};
  check(stat(link_path, &st_link) == 0 && fstat(other_fd, &st_other) == 0 &&
            st_link.st_dev == st_other.st_dev && st_link.st_ino == st_other.st_ino,
        "symlink resolves to other_fd before lchown");

  check(proc::assume_identity(4321, 4321) == 0,
        "caller assumes 4321:4321 (without supplementary groups)");
  check(chown_fd_or_path(nullptr, other_fd, 0xffffffffu, 0, true) == EPERM,
        "non-root fchown to unowned group 0 is EPERM");
  check(chown_fd_or_path(other, -1, 0xffffffffu, 0, true) == EPERM,
        "non-root chown to unowned group 0 is EPERM");
  check(guest_state(other_fd, &mode, &uid, &gid) && uid == 4321 && gid == 502 && mode == 02755,
        "refused chown leaves owner, group, and setgid bit intact");
  check(chown_fd_or_path(nullptr, other_fd, 0xffffffffu, 0xffffffffu, true) == 0 &&
            guest_state(other_fd, &mode, &uid, &gid) && mode == 02755,
        "chown(-1, -1) preserves setgid bit");
  check(chown_fd_or_path(nullptr, other_fd, 0xffffffffu, 502, true) == 0 &&
            guest_state(other_fd, &mode, &uid, &gid) && gid == 502 && mode == 0755,
        "chown(-1, st_gid) clears setgid bit");
  check(chown_fd_or_path(nullptr, other_fd, 0xffffffffu, 505, true) == EPERM,
        "assumed identity without supplementary group 505 cannot chgrp to 505");
  check(chown_fd_or_path(nullptr, other_dir_fd, 0xffffffffu, 4321, true) == 0 &&
            guest_state(other_dir_fd, &mode, &uid, &gid) && gid == 4321 && mode == 0755,
        "non-root directory fchown to egid clears setgid bit");

  check(proc::assume_identity(proc::kAuthIdNone, proc::kAuthIdNone) == 0, "caller returns to root");
  check(fchmod_extended(other_fd, 4321, 502, 04755) == 0, "root marks other_fd 4321:502 mode 04755");
  check(proc::assume_identity(4321, 4321) == 0, "caller assumes 4321:4321 again");
  check(chown_fd_or_path(other, -1, 4321, 0xffffffffu, true) == 0 &&
            guest_state(other_fd, &mode, &uid, &gid) && uid == 4321 && gid == 502 && mode == 0755,
        "non-root chown(euid, -1) clears setuid bit");
  check(proc::assume_identity(proc::kAuthIdNone, proc::kAuthIdNone) == 0, "caller returns to root again");
  check(fchmod_extended(fd, 501, 502, 04755) == 0, "root marks fd 501:502 mode 04755");
  check(chown_fd_or_path(nullptr, fd, 0xffffffffu, 0xffffffffu, true) == 0 &&
            guest_state(fd, &mode, &uid, &gid) && mode == 04755,
        "root chown(-1, -1) preserves setuid bit");
  check(chown_fd_or_path(nullptr, fd, 501, 503, true) == 0 &&
            guest_state(fd, &mode, &uid, &gid) && uid == 501 && gid == 503 && mode == 0755,
        "root chown clears setuid bit");
  check(fchmod_extended(other_fd, 4321, 502, 04755) == 0,
        "root restores other_fd mode 04755 before lchown");
  check(chown_fd_or_path(link_path, -1, 501, 502, false) == 0 &&
            guest_state(other_fd, &mode, &uid, &gid) && uid == 4321 && gid == 502 && mode == 04755,
        "lchown on symlink succeeds without touching target owner or mode");
  check(chmod_fd_or_path(link_path, -1, 0600, false) == 0 &&
            guest_state(other_fd, &mode, &uid, &gid) && uid == 4321 && gid == 502 && mode == 04755,
        "no-follow chmod on symlink leaves target owner and mode untouched");
  {
    struct stat lst{};
    auto link_mode = [&](uint32_t* out_mode) {
      if (lstat(link_path, &lst) != 0 || !S_ISLNK(lst.st_mode)) return false;
      darwin::apply_guest_mode(lst, link_path, -1, false);
      *out_mode = lst.st_mode & 07777;
      return true;
    };
    uint32_t lmode = 0;
    check(link_mode(&lmode) && lmode == 0600, "no-follow chmod updates symlink's own mode to 0600");
    check(chmod_fd_or_path(link_path, -1, 0750, false) == 0 &&
              link_mode(&lmode) && lmode == 0750 &&
              guest_state(other_fd, &mode, &uid, &gid) && uid == 4321 && gid == 502 && mode == 04755,
          "no-follow chmod updates symlink mode again without touching target");
    int sym_fd = open(link_path, O_PATH | O_NOFOLLOW | O_CLOEXEC);
    check(sym_fd >= 0 && chmod_fd_or_path(nullptr, sym_fd, 0640, true) == 0 &&
              link_mode(&lmode) && lmode == 0640 &&
              guest_state(other_fd, &mode, &uid, &gid) && uid == 4321 && gid == 502 && mode == 04755,
          "fchmod on O_PATH symlink descriptor updates symlink mode without touching target");
    if (sym_fd >= 0) close(sym_fd);
  }
  check(chown_fd_or_path(nullptr, -1, 501, 502, true) == EBADF, "chown invalid fd is EBADF");
  check(chmod_fd_or_path(nullptr, -1, 0600, true) == EBADF, "chmod invalid fd is EBADF");
  check(fchmod_extended(fd, owner_uid, owner_gid, 0600) == 0, "restore fd owner");

  // Concurrent chmod/fchmod_extended vs chown must serialize via AttrHold so a stale 0755 from
  // chown's set-ID clear never overwrites a concurrent 0600 update.
  {
    char race_path[512];
    snprintf(race_path, sizeof race_path, "%s/fchmodext-race-XXXXXX", dir);
    int race_fd = mkstemp(race_path);
    if (race_fd < 0) fatal("mkstemp %s: %s", race_path, strerror(errno));
    struct RaceSync {
      std::atomic<int> round{0};
      std::atomic<int> ready{0};
      std::atomic<int> go{0};
      std::atomic<int> done{0};
      std::atomic<int> failed{0};
    };
    RaceSync* sync = shm::make<RaceSync>();
    constexpr int kRounds = 300;
    pid_t child = fork();
    if (child < 0) fatal("fork: %s", strerror(errno));
    if (child == 0) {
      for (int i = 1; i <= kRounds; ++i) {
        while (sync->round.load(std::memory_order_acquire) != i) {}
        sync->ready.store(i, std::memory_order_release);
        while (sync->go.load(std::memory_order_acquire) != i) {}
        int cr = 0;
        if (i % 3 == 0) {
          cr = chmod_fd_or_path(race_path, -1, 0600, true);
        } else if (i % 2 == 0) {
          cr = chmod_fd_or_path(nullptr, race_fd, 0600, true);
        } else {
          cr = fchmod_extended(race_fd, 0xffffffffu, 0xffffffffu, 0600);
        }
        if (cr != 0) {
          sync->failed.store(1, std::memory_order_release);
          sync->done.store(i, std::memory_order_release);
          _exit(10);
        }
        sync->done.store(i, std::memory_order_release);
      }
      _exit(0);
    }
    auto wait_eq = [&](const std::atomic<int>& field, int target) {
      while (field.load(std::memory_order_acquire) != target) {
        if (sync->failed.load(std::memory_order_acquire)) return false;
      }
      return true;
    };
    int lost_updates = 0;
    int chown_errs = 0;
    for (int i = 1; i <= kRounds; ++i) {
      if (fchmod_extended(race_fd, 501, 502, 04755) != 0) {
        ++chown_errs;
        sync->round.store(i, std::memory_order_release);
        if (!wait_eq(sync->ready, i)) break;
        sync->go.store(i, std::memory_order_release);
        if (!wait_eq(sync->done, i)) break;
        continue;
      }
      sync->round.store(i, std::memory_order_release);
      if (!wait_eq(sync->ready, i)) break;
      sync->go.store(i, std::memory_order_release);
      int pr = (i % 2 == 0) ? chown_fd_or_path(nullptr, race_fd, 501, 503, true)
                            : chown_fd_or_path(race_path, -1, 501, 503, true);
      if (pr != 0) ++chown_errs;
      if (!wait_eq(sync->done, i)) break;
      if (!guest_state(race_fd, &mode, &uid, &gid) || mode != 0600) ++lost_updates;
    }
    int status = 0;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "concurrent chmod/fchmod_extended child exits cleanly");
    check(chown_errs == 0 && lost_updates == 0,
          "concurrent chown preserves chmod 0600 without stale 0755 overwrite");
    if (lost_updates) fprintf(stderr, "  lost_updates=%d chown_errs=%d\n", lost_updates, chown_errs);
    close(race_fd);
    unlink(race_path);
  }

  // Drop the process credentials (keeping supplementary group 505) to confirm non-root
  // owners may chgrp to a supplementary group and still lose setgid.
  check(fchmod_extended(other_fd, 4321, 502, 02755) == 0,
        "root marks other_fd 4321:502 mode 02755 for supplementary-group test");
  proc::Cred next_cred{};
  check(proc::set_ids(true, cred::kSet, 4321, 0, &next_cred) &&
            proc::set_ids(false, cred::kSet, 4321, 0, &next_cred),
        "process drops to 4321:4321 keeping supplementary group 505");
  check(chown_fd_or_path(nullptr, other_fd, 0xffffffffu, 505, true) == 0 &&
            guest_state(other_fd, &mode, &uid, &gid) && uid == 4321 && gid == 505 && mode == 0755,
        "non-root owner may chown to supplementary group 505 and clears setgid");
  check(chown_fd_or_path(nullptr, other_fd, 0xffffffffu, 0, true) == EPERM,
        "non-root process with supplementary group 505 still rejects unowned group 0");

  unlink(link_path);
  close(other_dir_fd);
  rmdir(other_dir);
  close(other_fd);
  unlink(other);
  close(fd);
  unlink(path);
  if (failures) {
    printf("%d checks failed\n", failures);
    return 1;
  }
  printf("done\n");
  return 0;
}
