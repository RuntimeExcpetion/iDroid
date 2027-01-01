// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the files the kernel writes itself under the guest's root: the CoreVideo
// preference and the safe-mode marker. A guest owns those names as much as any other, so a link
// planted at one of them must not carry the write to what it names: the file the link points at
// keeps its contents and its mode, the file the kernel meant to write is not there, and with no
// link in the way the same call writes it.
//   scripts/test-host.sh
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>

#include "../../kernel/gpu.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "syscalls.h"

static void check(bool ok, const char* what) {
  if (ok) return;
  printf("FAIL %s\n", what);
  ++g_failures;
}

// A directory under the guest's root, with its parents.
static bool make_dirs(const char* rel, char* out, size_t cap) {
  snprintf(out, cap, "%s%s", path::root(), rel);
  for (char* slash = strchr(out + path::root_len() + 1, '/'); slash; slash = strchr(slash + 1, '/')) {
    *slash = 0;
    mkdir(out, 0755);
    *slash = '/';
  }
  return mkdir(out, 0755) == 0 || errno == EEXIST;
}

// A file with `text` in it, readable and writable by its owner only.
static bool write_victim(const char* path, const char* text) {
  FILE* f = fopen(path, "w");
  if (!f) return false;
  fputs(text, f);
  fclose(f);
  return chmod(path, 0600) == 0;
}

static bool keeps(const char* path, const char* text, mode_t mode) {
  char have[512] = {};
  FILE* f = fopen(path, "r");
  if (!f) return false;
  const size_t n = fread(have, 1, sizeof have - 1, f);
  have[n] = 0;
  fclose(f);
  struct stat st {};
  if (stat(path, &st) != 0) return false;
  return strcmp(have, text) == 0 && (st.st_mode & 0777) == mode;
}

static bool exists(const char* path) {
  struct stat st {};
  return lstat(path, &st) == 0;
}

int main() {
  start("writenofollow");

  char dir[path::kMax], victim[path::kMax], part[path::kMax], final[path::kMax];
  snprintf(victim, sizeof victim, "%s/victim", path::root());
  check(make_dirs("/private/var/preferences", dir, sizeof dir), "the preferences folder");
  check(write_victim(victim, "untouched\n"), "a file of the guest's own, mode 0600");

  // The CoreVideo preference is written as <plist>.new and renamed: a link at that name must
  // leave both the file it names and the plist it was meant to become alone.
  snprintf(part, sizeof part, "%s/com.apple.corevideo.plist.new", dir);
  snprintf(final, sizeof final, "%s/com.apple.corevideo.plist", dir);
  check(symlink(victim, part) == 0, "a link where the CoreVideo preference is written");
  gpu::write_corevideo_alignment();
  check(keeps(victim, "untouched\n", 0600), "the file the link names keeps its contents and mode");
  check(!exists(final), "and no CoreVideo preference was written through it");
  // A write that did not happen takes its temporary name away, the link with it.
  unlink(part);
  gpu::write_corevideo_alignment();
  check(exists(final), "with no link in the way the preference is written");

  // The safe-mode marker is written the same way: <name>.part, then renamed.
  char marker_dir[path::kMax], marker_part[path::kMax], marker_final[path::kMax], second[path::kMax];
  snprintf(second, sizeof second, "%s/second-victim", path::root());
  check(make_dirs("/private/var/idroid", marker_dir, sizeof marker_dir), "the idroid folder");
  check(write_victim(second, "marker-free\n"), "a second file of the guest's own");
  snprintf(marker_part, sizeof marker_part, "%s/safe-mode.txt.part", marker_dir);
  snprintf(marker_final, sizeof marker_final, "%s/safe-mode.txt", marker_dir);
  check(symlink(second, marker_part) == 0, "a link where the marker is written");
  proc::write_safe_mode_marker("libexample.dylib", true, 3);
  check(keeps(second, "marker-free\n", 0600), "the marker's link target keeps its contents and mode");
  check(!exists(marker_final), "and no marker was written through it");
  unlink(marker_part);
  proc::write_safe_mode_marker("libexample.dylib", true, 3);
  char marker[256] = {};
  FILE* mf = fopen(marker_final, "r");
  const bool wrote = mf != nullptr;
  if (mf) {
    const size_t n = fread(marker, 1, sizeof marker - 1, mf);
    marker[n] = 0;
    fclose(mf);
  }
  check(wrote && strstr(marker, "crashes=3") && strstr(marker, "culprit=libexample.dylib"),
        "with no link in the way the marker is written");

  unlink(victim);
  unlink(second);
  return finish();
}
