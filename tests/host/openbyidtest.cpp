// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of openbyid_np's cached pathname when the file has been renamed and its old name
// is now a link: the directory the cached path names is still there, so the file is looked up
// from it and found. The file sits below the volume walk's eight-level depth limit, so the walk
// from the root cannot reach it and the hint is the only way it is found.
//   scripts/test-host.sh
#include "syscalls.h"

#include <string>
#include <vector>

static void make_dirs(const std::string& path) {
  for (size_t i = 1; i <= path.size(); ++i) {
    if (i == path.size() || path[i] == '/') {
      std::string part = path.substr(0, i);
      if (mkdir(part.c_str(), 0755) != 0 && errno != EEXIST) {
        perror(part.c_str());
        exit(1);
      }
    }
  }
}


// Every check prints, passing or failing, so a green log shows what was checked; a setup step
// that cannot run says so and exits non-zero instead of leaving a silent zero behind.
static void report(const char* what, bool ok) {
  printf("%s %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++g_failures;
}

static void cannot(const char* what) {
  printf("FAIL %s: %s\n", what, strerror(errno));
  exit(1);
}
int main() {
  start("openbyidtest");

  // Ten levels below the root: deeper than the walk's limit of eight.
  const std::string dir = std::string(path::root()) + "/a/b/c/d/e/f/g/h/i/j";
  make_dirs(dir);
  const std::string file = dir + "/target";
  const char payload[] = "the file the inode names";
  {
    FILE* f = fopen(file.c_str(), "w");
    if (!f) {
      cannot(file.c_str());
    }
    fwrite(payload, 1, sizeof payload, f);
    fclose(f);
  }

  trap::init_ino_cache();

  struct stat st;
  if (stat(file.c_str(), &st) != 0) {
    cannot("stat");
  }
  const uint64_t ino = static_cast<uint64_t>(st.st_ino);
  const char* guest = "/a/b/c/d/e/f/g/h/i/j/target";
  // The number the kernel answers with for this file: its volume's, from the mount table, not
  // the host's st_dev.
  char guest_host[path::kMax];
  if (path::resolve(guest, true, guest_host) != 0) {
    cannot("resolve");
  }
  const int32_t fsid = trap::volume_dev(guest_host);
  printf("volume dev %#x for %s\n", fsid, guest);
  // What a lookup records: the file's guest path, so openbyid_np has a cached name for it.
  trap::record_inode_path(fsid, ino, guest);
  char cached_probe[path::kMax];
  const bool cached_ok = trap::lookup_inode_path(fsid, ino, cached_probe, sizeof cached_probe);
  printf("cached path: %s (%s)\n", cached_ok ? cached_probe : "-", cached_ok ? "hit" : "miss");
  char walk_probe[path::kMax];
  const bool walk_ok = trap::find_inode_path(fsid, ino, walk_probe, sizeof walk_probe, guest);
  printf("walk from the cached parent: %s\n", walk_ok ? walk_probe : "-");

  // The rename Foundation does: the file keeps its inode and gets another name in the same
  // directory, and the old name is a link by the time the inode is opened again.
  const std::string renamed = dir + "/renamed";
  if (rename(file.c_str(), renamed.c_str()) != 0) {
    cannot("rename");
  }
  if (symlink("/etc", file.c_str()) != 0) {
    cannot("symlink");
  }

  const uint64_t at = guest_pages(4096);
  int32_t pair[2] = {fsid, 0};
  memcpy(reinterpret_cast<void*>(at), pair, sizeof pair);
  memcpy(reinterpret_cast<void*>(at + 8), &ino, sizeof ino);
  const trap::Sys r = call(B_openbyid_np, at, at + 8, O_RDONLY | O_NOFOLLOW | darwin::O_NOFOLLOW_ANY_);
  report("openbyid_np finds the file renamed in the cached directory", result(r) >= 0);
  if (!r.err) {
    char got[sizeof payload] = {0};
    const ssize_t n = pread(static_cast<int>(r.v0), got, sizeof got, 0);
    report("the descriptor is the file the inode names",
           n == static_cast<ssize_t>(sizeof payload) && memcmp(got, payload, sizeof payload) == 0);
    close(static_cast<int>(r.v0));
  }

  // The other side of the same refusal: a link in an earlier component moves the directory
  // itself, so the cached path is not the hint the file is looked up from.
  const std::string dir2 = std::string(path::root()) + "/k/l/m/n/o/p/q/r/s/t";
  make_dirs(dir2);
  const std::string deep = dir2 + "/leaf";
  {
    FILE* f = fopen(deep.c_str(), "w");
    if (!f) {
      cannot(deep.c_str());
    }
    fwrite(payload, 1, sizeof payload, f);
    fclose(f);
  }
  if (stat(deep.c_str(), &st) != 0) {
    cannot("stat deep");
  }
  char deep_host[path::kMax];
  if (path::resolve("/k/l/m/n/o/p/q/r/s/t/leaf", true, deep_host) != 0) {
    cannot("resolve deep");
  }
  const int32_t fsid2 = trap::volume_dev(deep_host);
  const uint64_t ino2 = static_cast<uint64_t>(st.st_ino);
  trap::record_inode_path(fsid2, ino2, "/k/l/m/n/o/p/q/r/s/t/leaf");
  // The whole directory becomes a link to an empty one, and the file moves with it.
  const std::string elsewhere = std::string(path::root()) + "/moved";
  make_dirs(elsewhere);
  if (rename(deep.c_str(), (elsewhere + "/leaf").c_str()) != 0 ||
      rmdir(dir2.c_str()) != 0 || symlink(elsewhere.c_str(), dir2.c_str()) != 0) {
    cannot("move the directory aside");
  }
  int32_t pair2[2] = {fsid2, 0};
  memcpy(reinterpret_cast<void*>(at), pair2, sizeof pair2);
  memcpy(reinterpret_cast<void*>(at + 8), &ino2, sizeof ino2);
  const trap::Sys r2 = call(B_openbyid_np, at, at + 8, O_RDONLY | O_NOFOLLOW | darwin::O_NOFOLLOW_ANY_);
  report("a link where the directory was is not followed to find the file", result(r2) < 0);
  if (!r2.err) close(static_cast<int>(r2.v0));

  // O_NOFOLLOW_ANY refuses a link in an intermediate component, which plain O_NOFOLLOW leaves to
  // the resolver: the same path opens when the flag is absent.
  const std::string base3 = std::string(path::root()) + "/aa";
  make_dirs(base3 + "/real");
  {
    FILE* f = fopen((base3 + "/real/file").c_str(), "w");
    if (!f) cannot("fopen aa/real/file");
    fwrite(payload, 1, sizeof payload, f);
    fclose(f);
  }
  if (symlink("real", (base3 + "/link").c_str()) != 0) cannot("symlink aa/link");
  const uint64_t g3 = guest_pages(4096);
  report("open with O_NOFOLLOW_ANY refuses a link in an intermediate component",
         result(call(B_open, put_text(g3, "/aa/link/file"), O_RDONLY | darwin::O_NOFOLLOW_ANY_, 0)) < 0);
  const long long plain = result(call(B_open, put_text(g3, "/aa/link/file"), O_RDONLY, 0));
  report("open without it follows the same link", plain >= 0);
  if (plain >= 0) close(static_cast<int>(plain));

  return finish();
}
