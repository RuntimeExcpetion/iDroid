// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of path::resolve (built for Android, run on the device): "." and ".." are
// looked up inside a directory, as XNU's namei does, so a path prefix that is a file is
// ENOTDIR and one that is not there ENOENT; symbolic links are resolved before them.
//   scripts/test-host.sh
#include <fcntl.h>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../../kernel/darwin.h"
#include "../../kernel/open_guard.h"
#include "../../kernel/path.h"

namespace idroid {
uint32_t g_log_mask = 0;
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc(10, stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  abort();
}
}  // namespace idroid

using namespace idroid;

static int failures;

// Like openlock's probe_race, target the next free descriptor. Both
// change_fd on an empty slot and open_before_fork take this guard. At
// that point a temporary lookup fd must never be visible to either.
static void lookup_race(const char* name, const struct stat& expected) {
  const int source = open("/dev/null", O_RDONLY);
  const int slot = dup(source);
  if (slot < 0 || close(slot)) {
    if (source >= 0) close(source);
    ++failures;
    return;
  }
  auto check = [&] {
    char host[path::kMax];
    struct stat st{};
    bool have = false;
    return !path::resolve_stat(name, true, host, &st, &have) && have &&
           st.st_dev == expected.st_dev && st.st_ino == expected.st_ino;
  };
  {
    Hold guard(trap::g_open_lock);
    if (!check()) ++failures;  // fallback must also work with the guard held
  }
  std::atomic<bool> started{false}, stop{false};
  bool lookup_ok = true, slot_ok = true;
  std::thread reader([&] {
    do {
      if (!check()) lookup_ok = false;
      started = true;
    } while (!stop);
  });
  while (!started) std::this_thread::yield();
  for (int i = 0; i < 1024; ++i) {
    {
      Hold guard(trap::g_open_lock);
      if (fcntl(slot, F_GETFD) >= 0 || errno != EBADF || dup2(source, slot) != slot) {
        slot_ok = false;
        break;
      }
    }
    struct stat st{};
    if (fstat(slot, &st) || !S_ISCHR(st.st_mode) || close(slot)) {
      slot_ok = false;
      break;
    }
  }
  stop = true;
  reader.join();
  close(source);
  if (!lookup_ok || !slot_ok) {
    fprintf(stderr, "FAIL direct lookup racing descriptor replacement\n");
    ++failures;
  }
}

// Resolves path; it has to fail with want (0: succeed), into host_want when given.
static void expect(const char* path, int want, const char* host_want = nullptr, bool follow = true,
                   bool no_link_anywhere = false) {
  char host[path::kMax];
  int e = path::resolve(path, follow, host, nullptr, nullptr, no_link_anywhere);
  if (e != want) {
    fprintf(stderr, "FAIL %s: errno %d, want %d\n", path, e, want);
    ++failures;
  } else if (want == 0 && host_want && strcmp(host, host_want) != 0) {
    fprintf(stderr, "FAIL %s: host %s, want %s\n", path, host, host_want);
    ++failures;
  } else {
    printf("ok %s\n", path);
  }
}

// Linux CI normally permits link(2). Exercise the same fallback as a denied Android link
// for both iOS (NetworkCache) and macOS Safari (WebKitCache/Version 17/Records/...).
static bool cache_links(const char* base_guest, bool nested_records) {
  std::string cache = std::string(path::root()) + base_guest;
  std::string blobs = cache + "/Blobs", records = cache + "/Records";
  std::string rec_dir = nested_records ? records + "/part/Resource" : records;
  std::string hash = blobs + "/hash";
  std::string record = rec_dir + "/key-blob", other = rec_dir + "/other-blob";
  if (mkdir(cache.c_str(), 0700) || mkdir(blobs.c_str(), 0700) || mkdir(records.c_str(), 0700)) return false;
  if (nested_records && (mkdir((records + "/part").c_str(), 0700) || mkdir(rec_dir.c_str(), 0700))) return false;
  FILE* f = fopen(hash.c_str(), "w");
  if (!f) return false;
  fputs("body", f);
  fclose(f);

  char body[path::kMax];
  auto check = [&](const char* guest, unsigned links) {
    struct stat st;
    if (path::resolve(guest, true, body) || stat(body, &st)) return false;
    darwin::apply_guest_mode(st, body, -1);
    return st.st_nlink == links && st.st_size == 4;
  };
  std::string source = std::string(base_guest) + "/Blobs/hash";
  std::string rec_guest = std::string(base_guest) + (nested_records ? "/Records/part/Resource/key-blob" : "/Records/key-blob");
  bool ok = path::link_fallback(hash.c_str(), record.c_str(), EACCES) == 0 && check(source.c_str(), 2);
  // A second link starts from the hash again, now the alias link_fallback left there (WebKit
  // links the hash to each record): linkat takes the alias for the body it stands for.
  char alias[path::kMax];
  if (ok) ok = path::blob_alias(hash.c_str(), alias) && !strcmp(alias, body);
  // A guest's own link to the hash leads to the body too, but is no alias: it stays a link.
  std::string guest_link = blobs + "/guest-link";
  if (ok && symlink("hash", guest_link.c_str())) ok = false;
  if (ok && path::blob_alias(guest_link.c_str(), alias)) {
    fprintf(stderr, "FAIL a guest link to the hash alias taken for one\n");
    ok = false;
  }
  unlink(guest_link.c_str());
  if (ok) ok = path::link_fallback(alias, other.c_str(), EPERM) == 0 && check(source.c_str(), 3);
  if (ok) ok = check((std::string(base_guest) + (nested_records ? "/Records/part/Resource/other-blob" : "/Records/other-blob")).c_str(), 3);
  if (ok) ok = check(rec_guest.c_str(), 3);
  if (path::unlink_file(record.c_str()) || !check(source.c_str(), 2)) ok = false;
  if (path::unlink_file(other.c_str()) || !check(source.c_str(), 1)) ok = false;
  if (path::unlink_file(hash.c_str()) || access(body, F_OK) == 0 || errno != ENOENT) ok = false;
  rmdir((blobs + "/.idroid").c_str());
  rmdir(blobs.c_str());
  if (nested_records) {
    rmdir(rec_dir.c_str());
    rmdir((records + "/part").c_str());
  }
  rmdir(records.c_str());
  rmdir(cache.c_str());
  return ok;
}

int main() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char root[path::kMax], p[path::kMax], want[path::kMax];
  snprintf(root, sizeof root, "%s/pathtest.XXXXXX", tmp);
  if (!mkdtemp(root)) {
    perror("mkdtemp");
    return 2;
  }
  auto at = [&](const char* rel, char* out) { snprintf(out, path::kMax, "%s%s", root, rel); };
  at("/dir", p); mkdir(p, 0755);
  at("/dir/sub", p); mkdir(p, 0755);
  at("/dir/file", p); if (FILE* f = fopen(p, "w")) fclose(f);
  at("/other", p); mkdir(p, 0755);
  at("/link", p); symlink("dir", p);
  path::set_root(root);
  if (!cache_links("/NetworkCache", false)) {
    fprintf(stderr, "FAIL NetworkCache blob links\n");
    ++failures;
  }
  at("/WebKitCache", p); mkdir(p, 0700);
  if (!cache_links("/WebKitCache/Version 17", true)) {
    fprintf(stderr, "FAIL WebKitCache blob links\n");
    ++failures;
  }
  // Unrelated directories and cross-cache targets must keep the original link(2) error.
  std::string unrelated_src = std::string(root) + "/dir/file";
  std::string unrelated_dst = std::string(root) + "/other/key-blob";
  if (path::link_fallback(unrelated_src.c_str(), unrelated_dst.c_str(), EACCES) != EACCES) {
    fprintf(stderr, "FAIL unrelated link_fallback should return EACCES\n");
    ++failures;
  }
  std::string cross_src = std::string(root) + "/NetworkCache/Blobs/hash";
  std::string cross_dst = std::string(root) + "/WebKitCache/Records/key-blob";
  if (path::link_fallback(cross_src.c_str(), cross_dst.c_str(), EACCES) != EACCES) {
    fprintf(stderr, "FAIL cross-cache link_fallback should return EACCES\n");
    ++failures;
  }
  at("/WebKitCache", p); rmdir(p);
  // A guest's own links are no aliases of a body: outside a cache, and inside one.
  char alias[path::kMax];
  at("/link", p);
  if (path::blob_alias(p, alias)) {
    fprintf(stderr, "FAIL an ordinary link taken for a blob alias\n");
    ++failures;
  }
  at("/NetworkCache", p); mkdir(p, 0700);
  at("/NetworkCache/Blobs", p); mkdir(p, 0700);
  at("/NetworkCache/Blobs/real", p); if (FILE* f = fopen(p, "w")) fclose(f);
  at("/NetworkCache/Blobs/guest-link", p); symlink("real", p);
  if (path::blob_alias(p, alias)) {
    fprintf(stderr, "FAIL a guest link in Blobs taken for a blob alias\n");
    ++failures;
  } else {
    printf("ok blob aliases are publish_blob's links only\n");
  }
  unlink(p);
  at("/NetworkCache/Blobs/real", p); unlink(p);
  at("/NetworkCache/Blobs", p); rmdir(p);
  at("/NetworkCache", p); rmdir(p);

  // Sibling cache directories sharing a path prefix (e.g. "Version 1" vs "Version 17") and
  // nested subdirectories must not be treated as aliases of another cache's backing blob or
  // decrement/unlink its reference-counted file.
  {
    std::string wk = std::string(root) + "/WebKitCache";
    std::string c1 = wk + "/Version 1";
    std::string c1_blobs = c1 + "/Blobs";
    std::string c1_rec = c1 + "/Records";
    std::string c1_hash = c1_blobs + "/hash";
    std::string c1_record = c1_rec + "/key-blob";
    std::string c17 = wk + "/Version 17";
    std::string c17_blobs = c17 + "/Blobs";
    std::string c17_rec = c17 + "/Records";
    std::string c17_link = c17_blobs + "/guest-link";
    std::string c17_rec_link = c17_rec + "/key-blob";
    std::string c1_sub = c1 + "/sub";
    std::string c1_sub_blobs = c1_sub + "/Blobs";
    std::string c1_sub_link = c1_sub_blobs + "/guest-link";
    std::string c1_nested_blobs = c1_blobs + "/sub";
    std::string c1_nested_link = c1_nested_blobs + "/guest-link";
    std::string c1_idroid_link = c1_blobs + "/.idroid/guest-link";

    bool ok_bound = !mkdir(wk.c_str(), 0700) &&
                    !mkdir(c1.c_str(), 0700) && !mkdir(c1_blobs.c_str(), 0700) &&
                    !mkdir(c1_rec.c_str(), 0700) &&
                    !mkdir(c17.c_str(), 0700) && !mkdir(c17_blobs.c_str(), 0700) &&
                    !mkdir(c17_rec.c_str(), 0700) &&
                    !mkdir(c1_sub.c_str(), 0700) && !mkdir(c1_sub_blobs.c_str(), 0700) &&
                    !mkdir(c1_nested_blobs.c_str(), 0700);
    if (ok_bound) {
      if (FILE* f = fopen(c1_hash.c_str(), "w")) {
        fputs("body", f);
        fclose(f);
      } else {
        ok_bound = false;
      }
    }
    char c1_body[path::kMax] = {};
    if (ok_bound) {
      ok_bound = path::link_fallback(c1_hash.c_str(), c1_record.c_str(), EACCES) == 0 &&
                 path::resolve("/WebKitCache/Version 1/Blobs/hash", true, c1_body) == 0;
    }
    const char* c1_body_guest = c1_body + strlen(root);
    if (ok_bound) {
      ok_bound = !symlink(c1_body_guest, c17_link.c_str()) &&
                 !symlink(c1_body_guest, c17_rec_link.c_str()) &&
                 !symlink(c1_body_guest, c1_sub_link.c_str()) &&
                 !symlink(c1_body_guest, c1_nested_link.c_str()) &&
                 !symlink(c1_body_guest, c1_idroid_link.c_str());
    }
    auto check_links = [&](uint32_t want_links) {
      uint32_t got = 0;
      return lgetxattr(c1_body, darwin::kBlobLinks, &got, sizeof got) == sizeof got &&
             got == want_links;
    };
    if (ok_bound) {
      if (path::blob_alias(c17_link.c_str(), alias) ||
          path::blob_alias(c17_rec_link.c_str(), alias) ||
          path::blob_alias(c1_sub_link.c_str(), alias) ||
          path::blob_alias(c1_nested_link.c_str(), alias) ||
          path::blob_alias(c1_idroid_link.c_str(), alias)) {
        fprintf(stderr, "FAIL cross-cache or nested symlink accepted as blob_alias\n");
        ok_bound = false;
      }
      if (path::unlink_file(c17_link.c_str()) || !check_links(2) ||
          path::unlink_file(c17_rec_link.c_str()) || !check_links(2) ||
          path::unlink_file(c1_sub_link.c_str()) || !check_links(2) ||
          path::unlink_file(c1_nested_link.c_str()) || !check_links(2) ||
          path::unlink_file(c1_idroid_link.c_str()) || !check_links(2) ||
          access(c1_body, F_OK) != 0) {
        fprintf(stderr, "FAIL unlinking sibling/nested symlink touched Version 1 blob refcount\n");
        ok_bound = false;
      }
    }
    if (ok_bound) {
      // Legitimate aliases in Version 1 still resolve and decrement to zero cleanly.
      ok_bound = path::blob_alias(c1_hash.c_str(), alias) && strcmp(alias, c1_body) == 0 &&
                 path::unlink_file(c1_record.c_str()) == 0 && check_links(1) &&
                 path::unlink_file(c1_hash.c_str()) == 0 && access(c1_body, F_OK) != 0;
    }
    if (!ok_bound) {
      ++failures;
    } else {
      printf("ok blob_alias and unlink_file enforce cache directory boundary\n");
    }
    unlink(c17_link.c_str());
    unlink(c17_rec_link.c_str());
    unlink(c1_sub_link.c_str());
    unlink(c1_nested_link.c_str());
    unlink(c1_idroid_link.c_str());
    unlink(c1_record.c_str());
    unlink(c1_hash.c_str());
    if (c1_body[0]) unlink(c1_body);
    rmdir(c1_nested_blobs.c_str());
    rmdir(c1_sub_blobs.c_str());
    rmdir(c1_sub.c_str());
    rmdir(c17_rec.c_str());
    rmdir(c17_blobs.c_str());
    rmdir(c17.c_str());
    rmdir((c1_blobs + "/.idroid").c_str());
    rmdir(c1_rec.c_str());
    rmdir(c1_blobs.c_str());
    rmdir(c1.c_str());
    rmdir(wk.c_str());
  }

  // A path through directories: "." and ".." take back what they follow.
  at("/dir/file", want);
  expect("/dir/sub/../file", 0, want);
  expect("/.nofollow/dir/file", 0, want, false);
  expect("/.nofollow//dir/file", 0, want);
  expect("/.nofollow/link/file", darwin::ELOOP_, nullptr, false);
  expect("/.nofollow/link", darwin::ELOOP_);
  at("/link", want);
  expect("/.nofollow/link", 0, want, false);
  at("/.nofollow-other", want);
  expect("/.nofollow-other", 0, want);
  at("/dir", want);
  expect("/dir/../dir", 0, want);
  expect("/dir/sub/../../dir", 0, want);
  // The guest's "/" is the root and a slash: resolve keeps it as root + "/".
  snprintf(want, sizeof want, "%s/", root);
  expect("/..", 0, want);
  expect("/.", 0, want);

  // What ".." follows must be a directory, as XNU's namei checks: a file is ENOTDIR,
  // and a component that is not there is ENOENT, never skipped over.
  expect("/dir/file/..", darwin::ENOTDIR_);
  expect("/dir/file/.", darwin::ENOTDIR_);
  expect("/dir/file/.", darwin::ENOTDIR_, nullptr, false);
  expect("/missing/../dir", darwin::ENOENT_);

  // A symbolic link is resolved first: ".." is the target's.
  at("/dir/file", want);
  expect("/link/../dir/file", 0, want);

  // Relative paths start from the working directory, which is a directory too.
  if (path::chdir("/dir")) {
    fprintf(stderr, "FAIL chdir /dir\n");
    ++failures;
  } else {
    at("/dir/file", want);
    expect("sub/../file", 0, want);
    snprintf(want, sizeof want, "%s/", root);
    expect("..", 0, want);
  }

  // "/.nofollow/" (XNU CN_NOFOLLOW_ANY) forbids traversing any symlink: following calls
  // fail with ELOOP on a link anywhere (last component included), while non-following calls
  // (follow = false, e.g. lstat/unlink/rename/open(O_SYMLINK)) still address a final link
  // itself and fail with ELOOP only when a link lies in the middle.
  at("/dir/file", want);
  expect("/.nofollow/dir/file", 0, want);
  at("/dir", want);  // without the prefix a link is followed
  expect("/link", 0, want);
  expect("/.nofollow/link", darwin::ELOOP_, nullptr, true);
  at("/link", want);
  expect("/.nofollow/link", 0, want, false);
  expect("/.nofollow/link/file", darwin::ELOOP_, nullptr, false);
  expect("/.nofollow/link/../dir", darwin::ELOOP_, nullptr, true);
  at("/dir/file", want);
  expect("/.nofollow/dir/../dir/file", 0, want);
  expect("/.nofollow/missing", 0, nullptr);  // resolve does not look: the host call reports it
  // Explicit no_link_anywhere (FSOPT_NOFOLLOW_ANY): ELOOP on a link in the middle, while
  // follow = false still reaches a link at the end.
  at("/dir/file", want);
  expect("/link/file", 0, want, true, false);
  expect("/link/file", darwin::ELOOP_, nullptr, true, true);
  expect("/link/file", darwin::ELOOP_, nullptr, false, true);
  at("/link", want);
  expect("/link", 0, want, false, true);
  at("/dir/file", want);
  expect("/dir/sub/../file", 0, want, true, true);
  // The name alone is not the prefix: it is an ordinary component, which is not there.
  snprintf(want, sizeof want, "%s/.nofollow", root);
  expect("/.nofollow", 0, want);
  // With the slash after it the prefix is the whole path: the root, as XNU resolves it.
  snprintf(want, sizeof want, "%s/", root);
  expect("/.nofollow/", 0, want);

  // A name is found by any of its canonical spellings, as on APFS, and keeps its own.
  {
    const char *composed = "/dir/caf\u00e9", *decomposed = "/dir/cafe\u0301";
    at(composed, p); mkdir(p, 0755);
    snprintf(want, sizeof want, "%s/file", p);
    if (FILE* f = fopen(want, "w")) fclose(f);
    expect("/dir/cafe\u0301/file", 0, want);
    expect("/dir/caf\u00e9/file", 0, want);
    expect(decomposed, 0, p);
    expect(decomposed, 0, p, false);  // lstat, unlink, rename
    // Two files there by their exact names each stay their own.
    at(decomposed, want); mkdir(want, 0755);
    expect(decomposed, 0, want);
    expect(composed, 0, p);
    at("/dir/\ud55c\uae00", want); mkdir(want, 0755);  // Hangul syllables, asked for by letters
    expect("/dir/\u1112\u1161\u11ab\u1100\u1173\u11af", 0, want);
    at("/dir/\u3099\u304b\u3099", want); mkdir(want, 0755);
    expect("/dir/\u3099\u304c", 0, want);
    at("/dir/a\u0323\u0307", want); mkdir(want, 0755);  // marks in the other order
    expect("/dir/a\u0307\u0323", 0, want);
    at("/dir/\u095c", want); mkdir(want, 0755);  // Hindi, which NFC leaves in two
    expect("/dir/\u0921\u093c", 0, want);
    at("/dir/\u09c7\u09be", want); mkdir(want, 0755);
    expect("/dir/\u09cb", 0, want);
    at("/dir/a\u0301", want);  // another name, and one that is not there, stay as asked for
    expect("/dir/a\u0301", 0, want);
    at("/dir/cafe", want);
    expect("/dir/cafe", 0, want);
    at("/dir/ti\u00ea\u0301ng Vi\u00ea\u0323t", want); mkdir(want, 0755);  // Vietnamese from Windows
    expect("/dir/tie\u0302\u0301ng Vie\u0323\u0302t", 0, want);
    at("/dir/\ufa10\u30ac", want); mkdir(want, 0755);  // Foundation takes only the second apart
    expect("/dir/\ufa10\u30ab\u3099", 0, want);
    // No UTF-8, so no other spelling: a byte, and "..", "/" and "a" written too long.
    for (const char* odd : {"/dir/caf\xe9", "/dir/\xe0\x80\xae\xe0\x80\xae", "/dir/\xe0\x80\xaf", "/dir/\xf0\x80\x81\xa1", "/dir/\xed\xa0\x80"}) {
      at(odd, want);
      expect(odd, 0, want);
    }
    std::string many;  // 80 syllables: letter by letter longer than a host name can be
    for (int i = 0; i < 80; ++i) many += "\uac00";
    at(("/dir/" + many).c_str(), want); mkdir(want, 0755);
    std::string letters;
    for (int i = 0; i < 80; ++i) letters += "\u1100\u1161";
    expect(("/dir/" + letters).c_str(), 0, want);
  }

  // The optional single-lookup path must agree with the walk and must not
  // reuse the previous identity of a writable directory.
  {
    at("/Users", p); mkdir(p, 0755);
    at("/Users/app", p); mkdir(p, 0755);
    at("/Users/app/cache", p); mkdir(p, 0755);
    at("/Users/app/cache/.file", p); if (FILE* f = fopen(p, "w")) fclose(f);
    darwin::g_macos_ssv = true;
    // Match the kernel's opt-in on Android hosts with older syscall filters.
#ifdef __ANDROID__
    path::g_direct_lookup = getenv("IDROID_TEST_DIRECT_LOOKUP") != nullptr;
#else
    path::g_direct_lookup = true;
#endif
    const char* file = "/Users/app/cache/.file";
    char host[path::kMax], guest[path::kMax];
    struct stat st{}, expected{};
    bool have = false;
    if (stat(p, &expected) || path::resolve_stat(file, true, host, &st, &have) || !have ||
        strcmp(host, p) || st.st_ino != expected.st_ino || st.st_dev != expected.st_dev ||
        path::resolve(file, true, host, guest) || strcmp(host, p) || strcmp(guest, file)) {
      fprintf(stderr, "FAIL mutable path spelling or metadata\n");
      ++failures;
    }
    if (path::g_direct_lookup) lookup_race(file, expected);
    expect("/Users/app//cache/./.file", 0, p);
    expect("/Users/app/cache/../cache/.file", 0, p);
    expect("/Users/app/cache/.file/..", darwin::ENOTDIR_);
    at("/Users/app/cache/new", want);
    expect("/Users/app/cache/new", 0, want);
    unlink(p);
    at("/Users/app/cache", p); rmdir(p);
    if (symlink("/dir", p)) { perror("symlink"); ++failures; }
    expect("/Users/app/cache", 0, p, false);
    expect("/Users/app/cache/file", darwin::ELOOP_, nullptr, true, true);
    expect("/.nofollow/Users/app/cache/file", darwin::ELOOP_);
    at("/dir/file", want);
    expect("/Users/app/cache/file", 0, want);
    unlink(p);
    if (symlink("../../other", p)) { perror("symlink"); ++failures; }
    at("/other", want);
    expect("/Users/app/cache", 0, want);
    unlink(p);
    at("/Users/app", p); rmdir(p);
    at("/Users", p); rmdir(p);
    path::g_direct_lookup = false;
    darwin::g_macos_ssv = false;
  }

  // System path cache: writable iOS roots (g_macos_ssv == false) must never cache
  // symlinks across mutations, while sealed macOS roots cache eligible entries, reuse
  // final lstat metadata in resolve_stat, and stay race-free on slot collisions.
  {
    auto mk = [&](const char* rel) {
      at(rel, p);
      mkdir(p, 0755);
    };
    auto touch = [&](const char* rel, const char* body) {
      at(rel, p);
      if (FILE* f = fopen(p, "w")) {
        fputs(body, f);
        fclose(f);
      }
    };
    mk("/usr");
    mk("/usr/lib");
    mk("/usr/local");
    mk("/System");
    mk("/System/Library");
    mk("/System/Library/Caches");
    mk("/System/Volumes");
    mk("/System/Volumes/Data");
    touch("/usr/lib/a", "a");
    touch("/usr/lib/b", "bb");
    touch("/usr/local/a", "a");
    touch("/usr/local/b", "bb");
    at("/usr/lib/link", p);
    symlink("a", p);
    at("/usr/local/link", p);
    symlink("a", p);

    // A Mac's firmlinks: a link of the Data volume to the same path outside it is that folder
    // itself, followed also where no link may be. Any other link there is a link, and on iOS so
    // is this one.
    {
      char link[path::kMax], other[path::kMax], got[path::kMax], guest[path::kMax];
      at("/System/Volumes/Data/usr", p);
      mkdir(p, 0755);
      at("/System/Volumes/Data/usr/local", link);
      symlink("/usr/local", link);
      at("/System/Volumes/Data/other", other);
      symlink("/usr/local", other);
      // The same path on both volumes, but no firmlink of a Mac's: unlink takes the link.
      char plain[path::kMax];
      at("/System/Volumes/Data/usr/lib", plain);
      symlink("/usr/lib", plain);
      at("/usr/local", want);
      const bool was = darwin::g_macos_ssv;
      auto same = [&](const char* path, bool follow, bool no_links, const char* host) {
        return path::resolve(path, follow, got, guest, nullptr, no_links) == 0 && !strcmp(got, host);
      };
      darwin::g_macos_ssv = true;
      const char* firm = "/System/Volumes/Data/usr/local";
      if (!same(firm, false, false, want) || strcmp(guest, "/usr/local") || !same(firm, true, true, want) ||
          !same("/.nofollow/System/Volumes/Data/usr/local", true, false, want) ||
          !same("/System/Volumes/Data/other", false, false, other) ||
          !same("/System/Volumes/Data/usr/lib", false, false, plain) ||
          path::resolve("/System/Volumes/Data/other", true, got, nullptr, nullptr, true) != darwin::ELOOP_) {
        fprintf(stderr, "FAIL firmlinks of a Mac's Data volume\n");
        ++failures;
      }
      darwin::g_macos_ssv = false;
      if (!same(firm, false, false, link)) {
        fprintf(stderr, "FAIL a link of iOS taken for a firmlink\n");
        ++failures;
      }
      darwin::g_macos_ssv = was;
      unlink(link);
      unlink(other);
      unlink(plain);
      rmdir(p);
    }

    // 1. iOS: immutable system prefixes (/System outside Caches/Volumes, /usr outside /usr/local,
    // /bin, /sbin) are cached and invalidated on guest mutation; writable subtrees stay uncached.
    darwin::g_macos_ssv = false;
    at("/usr/lib/a", want);
    expect("/usr/lib/link", 0, want);
    at("/usr/lib/link", p);
    unlink(p);
    symlink("b", p);
    // Still cached until invalidated (simulating guest mutation path via bsd_fs).
    expect("/usr/lib/link", 0, want);
    path::maybe_invalidate_sys_cache_host(p);
    at("/usr/lib/b", want);
    expect("/usr/lib/link", 0, want);
    // Writable subtrees must remain uncached on iOS without invalidation.
    at("/usr/local/a", want);
    expect("/usr/local/link", 0, want);
    at("/usr/local/link", p);
    unlink(p);
    symlink("b", p);
    at("/usr/local/b", want);
    expect("/usr/local/link", 0, want);
    // Reset /usr/local/link back to "a" for the macOS SSV check below.
    unlink(p);
    symlink("a", p);
    // fd_guest_path returns canonical sealed_host only for cacheable system directories on iOS.
    for (const char* dir : {"/usr/lib", "/usr/local", "/System/Library/Caches", "/System/Volumes/Data"}) {
      at(dir, p);
      int fd = open(p, O_RDONLY | O_DIRECTORY);
      char guest[path::kMax], sealed[path::kMax];
      const bool immutable = !strcmp(dir, "/usr/lib");
      if (fd < 0 || path::fd_guest_path(fd, guest, sealed) || strcmp(guest, dir) ||
          strcmp(sealed, immutable ? p : "")) {
        fprintf(stderr, "FAIL iOS fd_guest_path sealed_host for %s\n", dir);
        ++failures;
      }
      if (fd >= 0) close(fd);
    }
    // O_SYMLINK (O_PATH | O_NOFOLLOW) on an iOS system symlink must NOT use the
    // canonical sealed_host shortcut; fchdir must resolve the guest target instead.
    mk("/usr/lib/realdir");
    at("/usr/lib/dirlink", p);
    symlink("/usr/lib/realdir", p);
    {
      const std::string old = path::process_cwd();
      int fd = open(p, O_PATH | O_NOFOLLOW);
      char guest[path::kMax], sealed[path::kMax];
      if (fd < 0 || path::fd_guest_path(fd, guest, sealed) || strcmp(guest, "/usr/lib/dirlink") ||
          sealed[0] != '\0' || path::chdir_fd(fd, true) ||
          strcmp(path::cwd(), "/usr/lib/realdir") || old != path::process_cwd()) {
        fprintf(stderr, "FAIL iOS O_SYMLINK fchdir (guest=%s sealed=%s cwd=%s)\n",
                guest, sealed, path::cwd());
        ++failures;
      } else {
        printf("ok iOS O_SYMLINK fchdir resolves through guest root\n");
      }
      if (fd >= 0) close(fd);
      path::thread_cwd_clear();
    }
    at("/usr/lib/dirlink", p);
    unlink(p);
    at("/usr/lib/realdir", p);
    rmdir(p);

    // Independent ikernel invocations sharing the same root (e.g. --scratch beside a booted
    // guest) share the root-anchored generation page so mutations invalidate across arenas.
    {
      if (!path::init_root_cache_gen()) {
        fprintf(stderr, "FAIL init_root_cache_gen on writable temp root\n");
        ++failures;
      } else {
        // Populate parent's cache with /usr/lib/link -> /usr/lib/b.
        at("/usr/lib/b", want);
        expect("/usr/lib/link", 0, want);
        pid_t child = fork();
        if (child == 0) {
          // Simulate an independent ikernel process initialized from scratch on the same root.
          path::set_root(root);
          if (!path::init_root_cache_gen()) _exit(2);
          char cp[path::kMax];
          at("/usr/lib/link", cp);
          unlink(cp);
          symlink("a", cp);
          path::maybe_invalidate_sys_cache_host(cp);
          _exit(0);
        }
        int st = 0;
        if (child < 0 || waitpid(child, &st, 0) != child || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
          fprintf(stderr, "FAIL cross-invocation cache invalidation child\n");
          ++failures;
        } else {
          at("/usr/lib/a", want);
          expect("/usr/lib/link", 0, want);
          printf("ok cross-invocation root cache invalidation\n");
        }
        // Restore /usr/lib/link -> b for the macOS SSV checks below.
        at("/usr/lib/link", p);
        unlink(p);
        symlink("b", p);
        path::maybe_invalidate_sys_cache_host(p);
        // Remove the root-anchored generation file so temp parent stays clean.
        const char* rcur = path::root();
        const size_t rlen = path::root_len();
        const char* sl = strrchr(rcur, '/');
        if (sl && sl > rcur) {
          uint64_t rh = 14695981039346656037ull;
          for (size_t i = 0; i < rlen; ++i) {
            rh ^= static_cast<uint8_t>(rcur[i]);
            rh *= 1099511628211ull;
          }
          char gp[path::kMax + 64];
          snprintf(gp, sizeof gp, "%.*s/.ikernel-pathgen-%016llx",
                   static_cast<int>(sl - rcur), rcur, static_cast<unsigned long long>(rh));
          path::set_root(root);  // unmaps g_sys_cache_gen_map before unlinking
          unlink(gp);
        }
      }
    }

    // 2. macOS sealed root: verify resolve_stat returns final metadata and exclusions stay uncached.
    darwin::g_macos_ssv = true;
    struct stat rst{};
    bool have_st = false;
    char host_buf[path::kMax];
    if (path::resolve_stat("/usr/lib/b", true, host_buf, &rst, &have_st) != 0 || !have_st ||
        rst.st_size != 2) {
      fprintf(stderr, "FAIL resolve_stat metadata reuse\n");
      ++failures;
    } else {
      printf("ok resolve_stat metadata reuse\n");
    }
    // What is missing from the sealed volume is remembered; elsewhere it is looked up each time.
    for (const char* name : {"/usr/lib/absent", "/usr/lib/absent-dir/x", "/usr/local/absent"}) {
      const bool sealed = strncmp(name, "/usr/local", 10) != 0;
      bool first = false, again = false, there = false;
      path::resolve_stat(name, true, host_buf, &rst, &have_st, nullptr, nullptr, &first);
      path::resolve_stat(name, true, host_buf, &rst, &have_st, nullptr, nullptr, &again);
      std::string made = std::string(root) + name;
      const bool nested = strstr(name, "-dir/") != nullptr;
      const std::string parent = made.substr(0, made.rfind('/'));
      if (nested) mkdir(parent.c_str(), 0755);
      if (int fd = open(made.c_str(), O_CREAT | O_WRONLY, 0644); fd >= 0) close(fd);
      path::resolve_stat(name, true, host_buf, &rst, &have_st, nullptr, nullptr, &there);
      unlink(made.c_str());
      if (nested) rmdir(parent.c_str());
      path::invalidate_sys_cache();
      const bool ok = first && again && there == sealed && !have_st == sealed && made == host_buf;
      printf("%s missing %s\n", ok ? "ok" : "FAIL", name);
      if (!ok) ++failures;
    }
    // fchdir may use the host's canonical directory only inside the sealed
    // tree. Neither a file nor an invalid fd may change the caller's cwd.
    for (const char* dir : {"/usr/lib", "/usr/local", "/System/Library/Caches", "/System/Volumes/Data"}) {
      const std::string old = path::process_cwd();
      at(dir, p);
      int fd = open(p, O_RDONLY | O_DIRECTORY);
      char guest[path::kMax], sealed[path::kMax];
      const bool immutable = !strcmp(dir, "/usr/lib");
      if (fd < 0 || path::fd_guest_path(fd, guest, sealed) || strcmp(guest, dir) ||
          strcmp(sealed, immutable ? p : "") || path::chdir_fd(fd, true) ||
          strcmp(path::cwd(), dir) || old != path::process_cwd()) {
        fprintf(stderr, "FAIL fchdir for %s\n", dir);
        ++failures;
      }
      if (fd >= 0) close(fd);
      path::thread_cwd_clear();
    }
    {
      const std::string old = path::cwd();
      at("/usr/lib/a", p);
      int fd = open(p, O_RDONLY);
      if (fd < 0 || path::chdir_fd(fd) != darwin::ENOTDIR_ || path::chdir_fd(-1) != darwin::EBADF_ ||
          old != path::cwd()) {
        fprintf(stderr, "FAIL fchdir invalid or non-directory fd\n");
        ++failures;
      }
      if (fd >= 0) close(fd);
    }

    // /usr/local is Data's (a firmlink): writable, as the rest of /usr is not.
    if (!darwin::is_macos_sealed_guest_path("/usr/lib/a") || darwin::is_macos_sealed_guest_path("/usr/local/share") ||
        darwin::is_macos_sealed_guest_path("/usr/local") || !darwin::is_macos_sealed_guest_path("/usr/localx")) {
      fprintf(stderr, "FAIL /usr/local writable on a sealed system\n");
      ++failures;
    } else {
      printf("ok /usr/local writable on a sealed system\n");
    }
    // Excluded writable subtree (/usr/local) must reflect symlink replacement even when ssv=true.
    at("/usr/local/a", want);
    expect("/usr/local/link", 0, want);
    at("/usr/local/link", p);
    unlink(p);
    symlink("b", p);
    at("/usr/local/b", want);
    expect("/usr/local/link", 0, want);

    // A cached link does not take a lookup that may pass through none past it: with
    // /usr/lib/link resolved (and cached) above, "/.nofollow/" and FSOPT_NOFOLLOW_ANY
    // still answer ELOOP for it, the last component (when followed) and the middle of a path alike.
    {
      char through[path::kMax];
      // Resolved the way most callers do (no nofollow asked for), which caches the link.
      at("/usr/lib/b", want);
      if (path::resolve("/usr/lib/link", true, through) != 0 || strcmp(through, want) != 0) {
        fprintf(stderr, "FAIL /usr/lib/link before the cached-link checks\n");
        ++failures;
      }
      if (path::resolve("/.nofollow/usr/lib/link", true, through) != darwin::ELOOP_) {
        fprintf(stderr, "FAIL /.nofollow/ past a cached link\n");
        ++failures;
      }
      struct stat lst{};
      bool got = false;
      if (path::resolve_stat("/.nofollow/usr/lib/link", true, through, &lst, &got) !=
              darwin::ELOOP_ || got) {
        fprintf(stderr, "FAIL resolve_stat /.nofollow/ past a cached link\n");
        ++failures;
      }
      at("/usr/lib/link", want);
      if (path::resolve("/.nofollow/usr/lib/link", false, through) != 0 ||
          strcmp(through, want) != 0) {
        fprintf(stderr, "FAIL /.nofollow/ non-following on a cached link\n");
        ++failures;
      }
      at("/usr/lib/linkdir", p);
      symlink(".", p);
      if (path::resolve("/usr/lib/linkdir/b", true, through) != 0) {  // caches the link on the way
        fprintf(stderr, "FAIL /usr/lib/linkdir/b\n");
        ++failures;
      }
      if (path::resolve("/usr/lib/linkdir/b", true, through, nullptr, nullptr, true) !=
          darwin::ELOOP_) {
        fprintf(stderr, "FAIL no link anywhere past a cached link\n");
        ++failures;
      }
      at("/usr/lib/linkdir", p);
      unlink(p);
    }

    // 3. Concurrent lookups and replacements across colliding hash slots (TSan-safe).
    auto fnv1a_test = [](const char* s, size_t n) {
      uint64_t h = 14695981039346656037ull;
      for (size_t i = 0; i < n; ++i) {
        h ^= static_cast<uint8_t>(s[i]);
        h *= 1099511628211ull;
      }
      return h;
    };
    struct Entry {
      std::string guest;
      std::string host;
    };
    std::vector<Entry> entries;
    // Build 8 distinct /usr/lib/<name> entries hashing to the same slot so threads churn it.
    const uint64_t target_slot = fnv1a_test("/usr/lib/c0", 11) & 1023;
    for (int i = 0; entries.size() < 8 && i < 100000; ++i) {
      std::string g = "/usr/lib/c" + std::to_string(i);
      if ((fnv1a_test(g.c_str(), g.size()) & 1023) == target_slot) {
        std::string tg = "/usr/lib/t" + std::to_string(entries.size());
        at(tg.c_str(), p);
        if (FILE* f = fopen(p, "w")) fclose(f);
        at(g.c_str(), p);
        symlink(tg.c_str() + 9, p);
        at(tg.c_str(), want);
        entries.push_back({g, want});
      }
    }
    std::atomic<int> bad{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
      workers.emplace_back([&, t]() {
        char h[path::kMax];
        for (int iter = 0; iter < 4000; ++iter) {
          const Entry& e = entries[(iter + t) % entries.size()];
          struct stat st_local{};
          bool got_st = false;
          if (path::resolve_stat(e.guest.c_str(), true, h, &st_local, &got_st) != 0 || !got_st ||
              e.host != h) {
            bad.fetch_add(1, std::memory_order_relaxed);
            break;
          }
        }
      });
    }
    for (auto& w : workers) w.join();
    if (bad.load() != 0) {
      fprintf(stderr, "FAIL concurrent path cache collision stress (%d)\n", bad.load());
      ++failures;
    } else {
      printf("ok concurrent path cache collision stress\n");
    }

    // Cleanup temporary trees.
    darwin::g_macos_ssv = false;
    for (size_t i = 0; i < entries.size(); ++i) {
      unlink((std::string(root) + entries[i].guest).c_str());
      unlink((std::string(root) + "/usr/lib/t" + std::to_string(i)).c_str());
    }
    for (const char* f : {"/usr/lib/a", "/usr/lib/b", "/usr/lib/link",
                          "/usr/local/a", "/usr/local/b", "/usr/local/link"}) {
      at(f, p);
      unlink(p);
    }
    for (const char* d : {"/usr/lib", "/usr/local", "/usr",
                          "/System/Library/Caches", "/System/Library",
                          "/System/Volumes/Data", "/System/Volumes", "/System"}) {
      at(d, p);
      rmdir(p);
    }
  }

  // Rootless /private/var/jb SELinux hardlink fallback (EACCES -> atomic copy preserving mode & owner).
  {
    char jb1[path::kMax], jb2[path::kMax], jbsym[path::kMax], jbsym2[path::kMax];
    at("/private", jb1); mkdir(jb1, 0755);
    at("/private/var", jb1); mkdir(jb1, 0755);
    at("/private/var/jb", jb1); mkdir(jb1, 0755);
    at("/private/var/jb/status", jb1);
    at("/private/var/jb/status-old", jb2);
    int sfd = open(jb1, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (sfd >= 0) {
      (void)write(sfd, "Package: dpkg\n", 14);
      close(sfd);
    }
    (void)darwin::set_guest_mode(jb1, -1, 04755);
    (void)darwin::set_owner(jb1, -1, 501, 501);
    int r1 = path::link_fallback(jb1, jb2, EACCES);
    int r_dup = path::link_fallback(jb1, jb2, EACCES);
    struct stat st2{};
    bool ok_jb = (r1 == 0 && r_dup == EEXIST && stat(jb2, &st2) == 0);
    if (ok_jb) {
      darwin::apply_guest_mode(st2, jb2, -1);
      ok_jb = ((st2.st_mode & 07777) == 04755 && st2.st_uid == 501 && st2.st_gid == 501 && st2.st_size == 14);
    }
    at("/private/var/jb/sym", jbsym);
    at("/private/var/jb/sym-copy", jbsym2);
    (void)symlink("status", jbsym);
    int r_sym = path::link_fallback(jbsym, jbsym2, EACCES);
    struct stat lsym{};
    ok_jb = ok_jb && (r_sym == 0 && lstat(jbsym2, &lsym) == 0 && S_ISLNK(lsym.st_mode));
    if (!ok_jb) {
      fprintf(stderr, "FAIL /private/var/jb link_fallback (r1=%d r_dup=%d r_sym=%d)\n", r1, r_dup, r_sym);
      ++failures;
    } else {
      printf("ok /private/var/jb link_fallback\n");
    }
    unlink(jbsym2); unlink(jbsym); unlink(jb2); unlink(jb1);
    at("/private/var/jb", jb1); rmdir(jb1);
    at("/private/var", jb1); rmdir(jb1);
    at("/private", jb1); rmdir(jb1);
  }

  // Same-directory target-derived `.tmp` staged publication fallback vs ordinary hard links.
  {
    std::string stage_dir = std::string(root) + "/dir/stage";
    mkdir(stage_dir.c_str(), 0755);
    auto write_file_str = [](const std::string& path, const char* data, size_t len) -> bool {
      int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
      if (fd < 0) return false;
      bool ok = write(fd, data, len) == static_cast<ssize_t>(len);
      return close(fd) == 0 && ok;
    };
    auto read_file_str = [](const std::string& path, std::string& out) -> bool {
      int fd = open(path.c_str(), O_RDONLY);
      if (fd < 0) return false;
      char buf[64];
      ssize_t n = read(fd, buf, sizeof buf);
      close(fd);
      if (n < 0) return false;
      out.assign(buf, static_cast<size_t>(n));
      return true;
    };

    // 1. Target-derived `<dst>.<suffix>.tmp` -> `<dst>` publishes atomically with metadata,
    //    guest extended attributes, and non-clobber EEXIST.
    std::string pub = stage_dir + "/session.v4.jsonl.zstd";
    std::string tmp_hex = pub + ".d0f78981b36e.tmp";
    bool ok_stage = write_file_str(tmp_hex, "zstd-payload", 12);
    if (ok_stage) {
      (void)darwin::set_guest_mode(tmp_hex.c_str(), -1, 0640);
      (void)darwin::set_owner(tmp_hex.c_str(), -1, 501, 20);
      const bool have_xattr =
          setxattr(tmp_hex.c_str(), "user.com.apple.quarantine", "0081;staged", 11, 0) == 0;
      if (have_xattr) {
        ok_stage = ok_stage &&
                   setxattr(tmp_hex.c_str(), "user.com.example.empty", "", 0, 0) == 0 &&
                   darwin::set_guest_crtime(tmp_hex.c_str(), -1, 1699999000, 123, false) == 0 &&
                   darwin::set_guest_flags(tmp_hex.c_str(), -1, 0x20, false) == 0;
      } else if (errno != ENOTSUP && errno != EOPNOTSUPP) {
        ok_stage = false;
      }
      struct timespec ts[2] = {{1700000100, 0}, {1700000200, 0}};
      (void)utimensat(AT_FDCWD, tmp_hex.c_str(), ts, AT_SYMLINK_NOFOLLOW);
      int r1 = path::link_fallback(tmp_hex.c_str(), pub.c_str(), EACCES);
      std::string tmp_dup = pub + ".deadbeef.tmp";
      int r_dup = write_file_str(tmp_dup, "overwrite", 9)
                      ? path::link_fallback(tmp_dup.c_str(), pub.c_str(), EACCES)
                      : -1;
      unlink(tmp_dup.c_str());
      unlink(tmp_hex.c_str());
      struct stat pst{};
      std::string body;
      ok_stage = ok_stage && (r1 == 0 && r_dup == EEXIST && stat(pub.c_str(), &pst) == 0 &&
                  read_file_str(pub, body) && body == "zstd-payload");
      if (ok_stage) {
        darwin::apply_guest_mode(pst, pub.c_str(), -1);
        ok_stage = ((pst.st_mode & 07777) == 0640 && pst.st_uid == 501 && pst.st_gid == 20 &&
                    pst.st_mtim.tv_sec == 1700000200);
      }
      if (ok_stage && have_xattr) {
        char qbuf[32] = {};
        ssize_t qn = getxattr(pub.c_str(), "user.com.apple.quarantine", qbuf, sizeof qbuf);
        ssize_t en = getxattr(pub.c_str(), "user.com.example.empty", qbuf, sizeof qbuf);
        int64_t cr_s = 0, cr_ns = 0;
        ok_stage = (qn == 11 && memcmp(qbuf, "0081;staged", 11) == 0 && en == 0 &&
                    darwin::get_guest_crtime(pub.c_str(), -1, false, &cr_s, &cr_ns) &&
                    cr_s == 1699999000 && cr_ns == 123 &&
                    darwin::get_guest_flags(pub.c_str(), -1, false) == 0x20);
      }
      unlink(pub.c_str());
    }

    // 1b. Metadata restoration failure aborts publication with a Linux errno and cleans up temp files.
    {
      std::string fail_dir = stage_dir + "/meta-fail";
      mkdir(fail_dir.c_str(), 0755);
      std::string fail_dst = fail_dir + "/report.txt";
      std::string fail_tmp = fail_dst + ".1.tmp";
      ok_stage = ok_stage && write_file_str(fail_tmp, "important", 9);
      auto saved_ro = darwin::g_on_attached_volume;
      darwin::g_on_attached_volume = [](const char* hp) -> bool {
        return hp && strstr(hp, "/.idroid-link-") != nullptr;
      };
      int r_fail = path::link_fallback(fail_tmp.c_str(), fail_dst.c_str(), EACCES);
      darwin::g_on_attached_volume = saved_ro;
      struct stat absent{};
      ok_stage = ok_stage && r_fail == EROFS && lstat(fail_dst.c_str(), &absent) != 0 &&
                 errno == ENOENT;
      unlink(fail_tmp.c_str());
      ok_stage = ok_stage && rmdir(fail_dir.c_str()) == 0;
    }

    // 1c. Restrictive umask (0222) still restores guest xattrs and preserves implicit crtime.
    {
      std::string um_dst = stage_dir + "/masked.dat";
      std::string um_tmp = um_dst + ".1.tmp";
      ok_stage = ok_stage && write_file_str(um_tmp, "umask-data", 10);
      bool um_xattr = false;
      if (ok_stage) {
        if (setxattr(um_tmp.c_str(), "user.com.apple.quarantine", "0081;umask", 10, 0) == 0) {
          um_xattr = true;
        } else if (errno != ENOTSUP && errno != EOPNOTSUPP) {
          ok_stage = false;
        }
      }
      struct stat src_st{};
      ok_stage = ok_stage && lstat(um_tmp.c_str(), &src_st) == 0;
      mode_t saved_umask = umask(0222);
      int r_um = ok_stage ? path::link_fallback(um_tmp.c_str(), um_dst.c_str(), EACCES) : -1;
      umask(saved_umask);
      unlink(um_tmp.c_str());
      std::string got;
      ok_stage = ok_stage && r_um == 0 && read_file_str(um_dst, got) && got == "umask-data";
      if (ok_stage && um_xattr) {
        char qbuf[32] = {};
        ssize_t qn = getxattr(um_dst.c_str(), "user.com.apple.quarantine", qbuf, sizeof qbuf);
        int64_t cr_s = 0, cr_ns = 0;
        ok_stage = (qn == 10 && memcmp(qbuf, "0081;umask", 10) == 0 &&
                    darwin::get_guest_crtime(um_dst.c_str(), -1, false, &cr_s, &cr_ns) &&
                    cr_s == src_st.st_ctim.tv_sec && cr_ns == src_st.st_ctim.tv_nsec);
      }
      unlink(um_dst.c_str());
    }
    // 2. Direct `<dst>.tmp`, hidden `.<dst>.<suffix>.tmp`, and dotfile `.env.<suffix>.tmp` also publish.
    auto check_pub = [&](const std::string& s, const std::string& d) {
      if (!write_file_str(s, "ok", 2)) return false;
      int rc = path::link_fallback(s.c_str(), d.c_str(), EACCES);
      std::string got;
      bool ok = (rc == 0 && read_file_str(d, got) && got == "ok");
      unlink(s.c_str());
      unlink(d.c_str());
      return ok;
    };
    ok_stage = ok_stage &&
               check_pub(stage_dir + "/state.json.tmp", stage_dir + "/state.json") &&
               check_pub(stage_dir + "/.config.json.42.tmp", stage_dir + "/config.json") &&
               check_pub(stage_dir + "/.env.9f8a.tmp", stage_dir + "/.env") &&
               check_pub(stage_dir + "/.codex-profile.926aee0f-9066-4acb-b91d-1c10d57a6649",
                         stage_dir + "/.codex-profile") &&
               check_pub(stage_dir + "/state.json.0141A7CB-DB86-459C-8C8F-C36D9E8B43E4",
                         stage_dir + "/state.json") &&
               check_pub(stage_dir + "/media-item_partial", stage_dir + "/media-item");

    // 3. Ordinary, non-matching `.tmp`, cross-dir, malformed, symlink, dir, out-of-root, WebKit,
    //    and multi-linked sources must NOT silently copy.
    std::string plain_a = stage_dir + "/plain-a";
    std::string plain_b = stage_dir + "/plain-b";
    ok_stage = ok_stage && write_file_str(plain_a, "v1", 2) &&
               path::link_fallback(plain_a.c_str(), plain_b.c_str(), EACCES) == EACCES;

    // When the host permits real hard links, verify ordinary links share identity and write visibility,
    // and verify a multi-linked `.tmp` file (st_nlink > 1) is refused by link_fallback.
    if (link(plain_a.c_str(), plain_b.c_str()) == 0) {
      struct stat sa{}, sb{};
      std::string seen_a, seen_b;
      ok_stage = ok_stage && stat(plain_a.c_str(), &sa) == 0 && stat(plain_b.c_str(), &sb) == 0 &&
                 sa.st_ino == sb.st_ino && sa.st_nlink == 2 &&
                 write_file_str(plain_b, "v2", 2) && read_file_str(plain_a, seen_a) && seen_a == "v2" &&
                 write_file_str(plain_a, "v3", 2) && read_file_str(plain_b, seen_b) && seen_b == "v3";
      unlink(plain_b.c_str());

      std::string shared_tmp = stage_dir + "/shared.123.tmp";
      std::string shared_alias = stage_dir + "/shared-alias";
      std::string shared_dst = stage_dir + "/shared";
      ok_stage = ok_stage && write_file_str(shared_tmp, "x", 1) &&
                 link(shared_tmp.c_str(), shared_alias.c_str()) == 0 &&
                 path::link_fallback(shared_tmp.c_str(), shared_dst.c_str(), EACCES) == EACCES &&
                 lstat(shared_dst.c_str(), &sa) != 0;
      unlink(shared_alias.c_str());
      unlink(shared_tmp.c_str());
    }
    unlink(plain_a.c_str());

    std::string other_tmp = stage_dir + "/other.tmp";
    std::string bad_dots = stage_dir + "/target..tmp";
    std::string tmp_to_tmp = stage_dir + "/target.tmp.tmp";
    std::string partial_to_partial = stage_dir + "/target_partial_partial";
    std::string bad_uuid_short = stage_dir + "/target.926aee0f-9066-4acb-b91d-1c10d57a664";
    std::string bad_uuid_hex = stage_dir + "/target.926aee0f-9066-4acb-b91d-1c10d57a664g";
    std::string bad_uuid_dash = stage_dir + "/target.926aee0f_9066-4acb-b91d-1c10d57a6649";
    std::string sym_tmp = stage_dir + "/sym.1.tmp";
    std::string dir_tmp = stage_dir + "/sub.1.tmp";
    std::string cross_tmp = stage_dir + "/xdir.1.tmp";
    ok_stage = ok_stage && write_file_str(other_tmp, "a", 1) && write_file_str(bad_dots, "a", 1) &&
               write_file_str(tmp_to_tmp, "a", 1) && write_file_str(partial_to_partial, "a", 1) &&
               write_file_str(bad_uuid_short, "a", 1) &&
               write_file_str(bad_uuid_hex, "a", 1) && write_file_str(bad_uuid_dash, "a", 1) &&
               write_file_str(cross_tmp, "a", 1) &&
               symlink("other.tmp", sym_tmp.c_str()) == 0 && mkdir(dir_tmp.c_str(), 0755) == 0;
    ok_stage = ok_stage &&
               path::link_fallback(other_tmp.c_str(), (stage_dir + "/target").c_str(), EACCES) == EACCES &&
               path::link_fallback(bad_dots.c_str(), (stage_dir + "/target").c_str(), EACCES) == EACCES &&
               path::link_fallback(tmp_to_tmp.c_str(), (stage_dir + "/target.tmp").c_str(), EACCES) == EACCES &&
               path::link_fallback(partial_to_partial.c_str(), (stage_dir + "/target_partial").c_str(), EACCES) == EACCES &&
               path::link_fallback(bad_uuid_short.c_str(), (stage_dir + "/target").c_str(), EACCES) == EACCES &&
               path::link_fallback(bad_uuid_hex.c_str(), (stage_dir + "/target").c_str(), EACCES) == EACCES &&
               path::link_fallback(bad_uuid_dash.c_str(), (stage_dir + "/target").c_str(), EACCES) == EACCES &&
               path::link_fallback(sym_tmp.c_str(), (stage_dir + "/sym").c_str(), EACCES) == EACCES &&
               path::link_fallback(dir_tmp.c_str(), (stage_dir + "/sub").c_str(), EACCES) == EPERM &&
               path::link_fallback(cross_tmp.c_str(), (std::string(root) + "/other/xdir").c_str(), EACCES) == EACCES &&
               path::link_fallback(cross_tmp.c_str(), (std::string(root) + "-outside").c_str(), EACCES) == EACCES;
    unlink(other_tmp.c_str());
    unlink(bad_dots.c_str());
    unlink(tmp_to_tmp.c_str());
    unlink(partial_to_partial.c_str());
    unlink(bad_uuid_short.c_str());
    unlink(bad_uuid_hex.c_str());
    unlink(bad_uuid_dash.c_str());
    unlink(sym_tmp.c_str());
    rmdir(dir_tmp.c_str());
    unlink(cross_tmp.c_str());

    // WebKit cache paths stay excluded even if named like a staged temp file.
    at("/NetworkCache", p); mkdir(p, 0700);
    at("/NetworkCache/Blobs", p); mkdir(p, 0700);
    std::string wk_tmp = std::string(root) + "/NetworkCache/Blobs/hash.1.tmp";
    std::string wk_dst = std::string(root) + "/NetworkCache/Blobs/hash";
    ok_stage = ok_stage && write_file_str(wk_tmp, "b", 1) &&
               path::link_fallback(wk_tmp.c_str(), wk_dst.c_str(), EACCES) == EACCES;
    unlink(wk_tmp.c_str());
    at("/NetworkCache/Blobs", p); rmdir(p);
    at("/NetworkCache", p); rmdir(p);

    // Ensure no leftover `.idroid-link-*` files prevent clean directory removal.
    ok_stage = ok_stage && rmdir(stage_dir.c_str()) == 0;
    if (!ok_stage) {
      fprintf(stderr, "FAIL staged .tmp link_fallback checks\n");
      ++failures;
    } else {
      printf("ok staged .tmp link_fallback checks\n");
    }
  }

  // An app stages a completed file in its container's tmp/ and publishes it with a hard link
  // (#4336, WhatsApp media). Android SELinux denies link on app_data_file; copy only the
  // staging publications that stay in the app's tmp/ or go to Shared/AppGroup. Links from tmp/
  // into the rest of the container, between two app containers, AppGroup links, non-tmp,
  // malformed-container, symlink, multi-linked, directory and existing-name links keep the
  // original result.
  {
    static constexpr char kAppData[] = "/private/var/mobile/Containers/Data/Application";
    static constexpr char kPlugins[] = "/private/var/mobile/Containers/Data/PluginKitPlugin";
    static constexpr char kAppGroup[] = "/private/var/mobile/Containers/Shared/AppGroup";
    const std::string mobile = std::string(root) + "/private/var/mobile";
    const std::string app_a = mobile + "/Containers/Data/Application"
        "/5B2C9F1E-1111-4A2B-9C3D-1A2B3C4D5E6F";
    const std::string app_b = mobile + "/Containers/Data/Application"
        "/7E4D0A2F-2222-4B3C-8D4E-2B3C4D5E6F70";
    const std::string plugin_a = mobile + "/Containers/Data/PluginKitPlugin"
        "/6C3D8A1F-3333-4C4D-9E5F-3C4D5E6F7081";
    const std::string group_a = mobile + "/Containers/Shared/AppGroup"
        "/3A1B2C3D-4444-4E5F-8A9B-0C1D2E3F4A5B";
    auto make = [](const std::string& dir) {
      return mkdir(dir.c_str(), 0755) == 0 || errno == EEXIST;
    };
    const std::string recipient = "000000000000000@lid";
    const std::string app_tmp = app_a + "/tmp";
    const std::string app_cache = app_tmp + "/NetworkCache";
    const std::string app_cache_blobs = app_cache + "/Blobs";
    const std::string send_dir = app_tmp + "/documents/ChatMediaSend";
    const std::string plugin_tmp = plugin_a + "/tmp/documents";
    const std::string group_media = group_a + "/Message/Media/" + recipient + "/5/a";
    const std::string group_cache = group_media + "/NetworkCache";
    const std::string app_lib = app_a + "/Library/Media";
    const std::string app_docs = app_a + "/Documents";
    const std::string app_b_lib = app_b + "/Library/Media";
    const std::string group_tmp = group_a + "/tmp";
    bool made = make(std::string(root) + "/private") &&
                make(std::string(root) + "/private/var") && make(mobile) &&
                make(mobile + "/Containers") && make(mobile + "/Containers/Data") &&
                make(mobile + "/Containers/Shared") &&
                make(std::string(root) + kAppData) &&
                make(std::string(root) + kPlugins) &&
                make(std::string(root) + kAppGroup) &&
                make(app_a) && make(app_tmp) && make(app_cache) && make(app_cache_blobs) &&
                make(app_tmp + "/documents") &&
                make(send_dir) && make(app_a + "/Library") && make(app_lib) && make(app_docs) &&
                make(app_b) && make(app_b + "/Library") && make(app_b_lib) &&
                make(plugin_a) && make(plugin_a + "/tmp") && make(plugin_tmp) &&
                make(group_a) && make(group_tmp) &&
                make(group_a + "/Message") && make(group_a + "/Message/Media") &&
                make(group_a + "/Message/Media/" + recipient) &&
                make(group_a + "/Message/Media/" + recipient + "/5") &&
                make(group_media) && make(group_cache);
    auto write_at = [](const std::string& path, const char* data, size_t len) {
      int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
      if (fd < 0) return false;
      bool ok = write(fd, data, len) == static_cast<ssize_t>(len);
      return close(fd) == 0 && ok;
    };
    auto read_at = [](const std::string& path, std::string& out) {
      int fd = open(path.c_str(), O_RDONLY);
      if (fd < 0) return false;
      char buf[64];
      ssize_t n = read(fd, buf, sizeof buf);
      close(fd);
      if (n < 0) return false;
      out.assign(buf, static_cast<size_t>(n));
      return true;
    };
    // What WhatsApp does: a completed JPEG in the app container's tmp/documents/ChatMediaSend/
    // is published into the AppGroup media library.
    const std::string staged = send_dir +
        "/5a147c63-27a2-4243-b813-bbb9b2667087-D3852DE8-3C71-41EE-81E3-0810B527C434.jpg";
    const std::string published =
        group_media + "/5a147c63-27a2-4243-b813-bbb9b2667087.jpg";
    bool ok_app = made && write_at(staged, "jpeg-bytes", 10);
    if (ok_app) (void)darwin::set_guest_mode(staged.c_str(), -1, 0640);
    int r = ok_app ? path::link_fallback(staged.c_str(), published.c_str(), EACCES) : -1;
    int r_dup = ok_app ? path::link_fallback(staged.c_str(), published.c_str(), EACCES) : -1;
    struct stat src_st{}, dst_st{};
    std::string body;
    ok_app = ok_app && r == 0 && r_dup == EEXIST && lstat(staged.c_str(), &src_st) == 0 &&
             src_st.st_nlink == 1 && stat(published.c_str(), &dst_st) == 0 &&
             S_ISREG(dst_st.st_mode) && read_at(published, body) && body == "jpeg-bytes";
    if (ok_app) {
      darwin::apply_guest_mode(dst_st, published.c_str(), -1);
      ok_app = (dst_st.st_mode & 07777) == 0640;
    }
    // A PluginKitPlugin (extension) app container's tmp/ publication into the same AppGroup.
    const std::string plugin_staged = plugin_tmp + "/thumb.mmsthumb";
    const std::string plugin_published = group_media + "/thumb.mmsthumb";
    int r_plugin = write_at(plugin_staged, "thumb", 5)
        ? path::link_fallback(plugin_staged.c_str(), plugin_published.c_str(), EACCES)
        : -1;
    // WebKit cache files nested beneath app tmp stay excluded from both copy matchers.
    const std::string cache_src = app_cache_blobs + "/hash.1.tmp";
    const std::string cache_normal_src = app_tmp + "/documents/cache-normal.jpg";
    const std::string cache_same_dst = app_cache_blobs + "/hash";
    const std::string cache_same_plain_dst = app_tmp + "/documents/cache-same-out.jpg";
    const std::string cache_group_plain_dst = group_media + "/from-cache.jpg";
    const std::string cache_group_dst = group_cache + "/from-normal.jpg";
    bool cache_ok = write_at(cache_src, "cache", 5) && write_at(cache_normal_src, "normal", 6);
    int r_cache_same_src = cache_ok
        ? path::link_fallback(cache_src.c_str(), cache_same_plain_dst.c_str(), EACCES)
        : -1;
    int r_cache_same_dst = cache_ok
        ? path::link_fallback(cache_normal_src.c_str(), cache_same_dst.c_str(), EACCES)
        : -1;
    int r_cache_group_src = cache_ok
        ? path::link_fallback(cache_src.c_str(), cache_group_plain_dst.c_str(), EACCES)
        : -1;
    int r_cache_group_dst = cache_ok
        ? path::link_fallback(cache_normal_src.c_str(), cache_group_dst.c_str(), EACCES)
        : -1;
    // Same-container publication is not the demonstrated cross-container shape.
    const std::string same_src = app_tmp + "/documents/same.jpg";
    const std::string same_dst = app_lib + "/same.jpg";
    int r_same = write_at(same_src, "same", 4)
        ? path::link_fallback(same_src.c_str(), same_dst.c_str(), EACCES)
        : -1;
    // Same-container staging publications under tmp/: outgoing media is staged from
    // tmp/documents/<uuid>/ into tmp/documents/ChatMediaSend/, and sticker `.was` temp files
    // are linked beside themselves in tmp/documents/.
    const std::string stage_src = app_tmp + "/documents/stage.jpg";
    const std::string stage_dst = send_dir + "/stage-out.jpg";
    bool stage_ok = write_at(stage_src, "stage", 5);
    if (stage_ok) (void)darwin::set_guest_mode(stage_src.c_str(), -1, 0640);
    int r_stage = stage_ok ? path::link_fallback(stage_src.c_str(), stage_dst.c_str(), EACCES) : -1;
    int r_stage_dup = stage_ok ? path::link_fallback(stage_src.c_str(), stage_dst.c_str(), EACCES) : -1;
    struct stat stage_src_st{}, stage_dst_st{};
    std::string stage_body;
    stage_ok = stage_ok && r_stage == 0 && r_stage_dup == EEXIST &&
               lstat(stage_src.c_str(), &stage_src_st) == 0 && stage_src_st.st_nlink == 1 &&
               stat(stage_dst.c_str(), &stage_dst_st) == 0 && S_ISREG(stage_dst_st.st_mode) &&
               read_at(stage_dst, stage_body) && stage_body == "stage";
    if (stage_ok) {
      darwin::apply_guest_mode(stage_dst_st, stage_dst.c_str(), -1);
      stage_ok = (stage_dst_st.st_mode & 07777) == 0640;
    }
    const std::string was_src = app_tmp + "/documents/11111111-2222-3333-4444-555555555555.was";
    const std::string was_dst = app_tmp + "/documents/66666666-7777-8888-9999-AAAAAAAAAAAA.was";
    const std::string cross_tmp_src = app_tmp + "/documents/cross-tmp.jpg";
    int r_was = write_at(was_src, "was", 3)
        ? path::link_fallback(was_src.c_str(), was_dst.c_str(), EACCES)
        : -1;
    std::string was_body;
    const bool was_ok = r_was == 0 && read_at(was_dst, was_body) && was_body == "was";
    int r_cross_tmp = write_at(cross_tmp_src, "cross", 5)
        ? path::link_fallback(cross_tmp_src.c_str(), (plugin_tmp + "/cross.jpg").c_str(), EACCES)
        : -1;
    // App to another app container, AppGroup to AppGroup, AppGroup to app, and outside Containers.
    const std::string other_src = app_tmp + "/documents/other.jpg";
    int r_other_app = write_at(other_src, "other", 5)
        ? path::link_fallback(other_src.c_str(), (app_b_lib + "/other.jpg").c_str(), EACCES)
        : -1;
    const std::string group_src = group_tmp + "/group.jpg";
    const std::string group_dst = group_media + "/group.jpg";
    const bool group_src_ok = write_at(group_src, "group", 5);
    int r_group = group_src_ok
        ? path::link_fallback(group_src.c_str(), group_dst.c_str(), EACCES)
        : -1;
    int r_group_to_app = group_src_ok
        ? path::link_fallback(group_src.c_str(), (app_lib + "/from-group.jpg").c_str(), EACCES)
        : -1;
    const std::string outside_src = app_tmp + "/documents/outside.jpg";
    int r_outside = write_at(outside_src, "out", 3)
        ? path::link_fallback(outside_src.c_str(),
                              (mobile + "/Media/DCIM/outside.jpg").c_str(), EACCES)
        : -1;
    // A source outside tmp/ is an ordinary hard link, even to AppGroup.
    const std::string doc_src = app_docs + "/photo.jpg";
    const std::string doc_dst = group_media + "/photo.jpg";
    int r_doc = write_at(doc_src, "doc", 3)
        ? path::link_fallback(doc_src.c_str(), doc_dst.c_str(), EACCES)
        : -1;
    // Malformed container UUIDs and container roots / trailing slashes are not publications.
    const std::string bad_app_src = std::string(root) + kAppData + "/not-a-uuid/tmp/a.jpg";
    const std::string bad_group_dst =
        std::string(root) + kAppGroup + "/not-a-uuid/Message/Media/a.jpg";
    int r_bad_uuid = ok_app
        ? path::link_fallback(staged.c_str(), bad_group_dst.c_str(), EACCES)
        : -1;
    int r_bad_src = ok_app
        ? path::link_fallback(bad_app_src.c_str(), group_dst.c_str(), EACCES)
        : -1;
    int r_group_root = ok_app
        ? path::link_fallback(staged.c_str(), group_a.c_str(), EACCES)
        : -1;
    int r_group_slash = ok_app
        ? path::link_fallback(staged.c_str(), (group_a + "/").c_str(), EACCES)
        : -1;
    int r_tmp_root = ok_app
        ? path::link_fallback((app_tmp + "/").c_str(),
                              (group_media + "/tmp-root.jpg").c_str(), EACCES)
        : -1;
    // A symlink source, a multi-linked source and a directory inside tmp/ are refused.
    const std::string sym_src = app_tmp + "/sym.jpg";
    int r_sym = ok_app && symlink("documents/same.jpg", sym_src.c_str()) == 0
        ? path::link_fallback(sym_src.c_str(), (group_media + "/sym.jpg").c_str(), EACCES)
        : -1;
    const std::string two_src = app_tmp + "/two.jpg";
    const std::string two_alias = app_tmp + "/two-alias.jpg";
    int r_two = -1;
    if (write_at(two_src, "x", 1) && link(two_src.c_str(), two_alias.c_str()) == 0) {
      r_two = path::link_fallback(two_src.c_str(), (group_media + "/two.jpg").c_str(), EACCES);
    } else {
      r_two = EACCES;  // A host that refuses hard links cannot set the case up.
    }
    const std::string dir_src = app_tmp + "/sub";
    int r_dir = mkdir(dir_src.c_str(), 0755) == 0
        ? path::link_fallback(dir_src.c_str(), (group_media + "/sub").c_str(), EACCES)
        : -1;
    // An existing destination keeps EEXIST and its content.
    const std::string existing_src = app_tmp + "/documents/existing.jpg";
    const std::string existing_dst = group_media + "/existing.jpg";
    bool existing_ok = write_at(existing_src, "new", 3) && write_at(existing_dst, "old", 3);
    int r_existing = existing_ok
        ? path::link_fallback(existing_src.c_str(), existing_dst.c_str(), EACCES)
        : -1;
    std::string existing_body;
    existing_ok = existing_ok && r_existing == EEXIST && read_at(existing_dst, existing_body) &&
                  existing_body == "old";
    ok_app = ok_app && r_plugin == 0 && stage_ok && r_was == 0 && was_ok &&
             r_cache_same_src == EACCES && r_cache_same_dst == EACCES &&
             r_cache_group_src == EACCES && r_cache_group_dst == EACCES &&
             r_cross_tmp == EACCES && r_same == EACCES && r_other_app == EACCES &&
             r_group == EACCES && r_group_to_app == EACCES && r_outside == EACCES &&
             r_doc == EACCES && r_bad_uuid == EACCES && r_bad_src == EACCES &&
             r_group_root == EACCES && r_group_slash == EACCES && r_tmp_root == EACCES &&
             r_sym == EACCES && r_two == EACCES && r_dir == EPERM && existing_ok;
    unlink(staged.c_str()); unlink(published.c_str()); unlink(plugin_staged.c_str());
    unlink(plugin_published.c_str()); unlink(same_src.c_str()); unlink(same_dst.c_str());
    unlink(stage_src.c_str()); unlink(stage_dst.c_str()); unlink(was_src.c_str());
    unlink(was_dst.c_str()); unlink(cross_tmp_src.c_str());
    unlink(cache_src.c_str()); unlink(cache_normal_src.c_str());
    unlink(cache_same_plain_dst.c_str()); unlink(cache_same_dst.c_str());
    unlink(cache_group_plain_dst.c_str()); unlink(cache_group_dst.c_str());
    unlink((plugin_tmp + "/cross.jpg").c_str());
    unlink(other_src.c_str()); unlink((app_b_lib + "/other.jpg").c_str());
    unlink(group_src.c_str()); unlink(group_dst.c_str());
    unlink((app_lib + "/from-group.jpg").c_str()); unlink(outside_src.c_str());
    unlink(doc_src.c_str()); unlink(doc_dst.c_str()); unlink(sym_src.c_str());
    unlink(two_src.c_str()); unlink(two_alias.c_str()); unlink(existing_src.c_str());
    unlink(existing_dst.c_str());
    rmdir(dir_src.c_str());
    bool cleaned = true;
    for (const std::string& d : {send_dir, app_cache_blobs, app_cache,
                                 app_tmp + "/documents", app_tmp, app_lib, app_docs,
                                 app_a + "/Library", app_a,
                                 app_b_lib, app_b + "/Library", app_b,
                                 plugin_tmp, plugin_a + "/tmp", plugin_a,
                                 group_cache, group_media,
                                 group_a + "/Message/Media/" + recipient + "/5",
                                 group_a + "/Message/Media/" + recipient,
                                 group_a + "/Message/Media", group_a + "/Message", group_tmp, group_a,
                                 mobile + "/Containers/Data/Application",
                                 mobile + "/Containers/Data/PluginKitPlugin",
                                 mobile + "/Containers/Shared/AppGroup",
                                 mobile + "/Containers/Data", mobile + "/Containers/Shared",
                                 mobile + "/Containers", mobile,
                                 std::string(root) + "/private/var", std::string(root) + "/private"}) {
      cleaned = rmdir(d.c_str()) == 0 && cleaned;
    }
    ok_app = ok_app && cleaned;
    if (!ok_app) {
      fprintf(stderr, "FAIL app tmp link_fallback (r=%d r_dup=%d r_plugin=%d stage_ok=%d "
              "r_stage=%d r_stage_dup=%d r_was=%d was_ok=%d "
              "r_cache_same_src=%d r_cache_same_dst=%d r_cache_group_src=%d "
              "r_cache_group_dst=%d r_cross_tmp=%d r_same=%d "
              "r_other_app=%d r_group=%d r_group_to_app=%d r_outside=%d r_doc=%d "
              "r_bad_uuid=%d r_bad_src=%d r_group_root=%d r_group_slash=%d r_tmp_root=%d "
              "r_sym=%d r_two=%d r_dir=%d r_existing=%d existing_ok=%d made=%d cleaned=%d)\n",
              r, r_dup, r_plugin, static_cast<int>(stage_ok), r_stage, r_stage_dup, r_was,
              static_cast<int>(was_ok), r_cache_same_src, r_cache_same_dst, r_cache_group_src,
              r_cache_group_dst, r_cross_tmp, r_same, r_other_app, r_group,
              r_group_to_app, r_outside, r_doc, r_bad_uuid, r_bad_src, r_group_root,
              r_group_slash, r_tmp_root, r_sym, r_two, r_dir, r_existing,
              static_cast<int>(existing_ok), static_cast<int>(made), static_cast<int>(cleaned));
      ++failures;
    } else {
      printf("ok app tmp link_fallback\n");
    }
  }
  // macOS BOMCopier SELinux linkat(2) fallback: same-directory ".BC.*" staged symlinks and
  // single-link regular files only; arbitrary hard links, cross-directory links, and out-of-root
  // destinations still return the original error.
  {
    darwin::g_macos_ssv = true;
    char appdir[path::kMax], tmpdir[path::kMax], bc[path::kMax], dst[path::kMax];
    char bc_reg[path::kMax], reg_dst[path::kMax], cross_bc[path::kMax], cross_dst[path::kMax];
    char plain1[path::kMax], plain2[path::kMax];
    at("/Applications", appdir); mkdir(appdir, 0755);
    at("/tmp", tmpdir); mkdir(tmpdir, 0755);
    at("/Applications/.BC.D_bBaj15", bc);
    at("/Applications/Electron Framework", dst);
    const char* want_target = "Versions/Current/Electron Framework";
    (void)symlink(want_target, bc);
    int r_sym = path::link_fallback(bc, dst, EACCES);
    int r_sym_dup = path::link_fallback(bc, dst, EACCES);
    struct stat lst{};
    char got_target[path::kMax] = {};
    ssize_t tlen = readlink(dst, got_target, sizeof got_target - 1);
    bool ok_mac = (r_sym == 0 && r_sym_dup == EEXIST && lstat(dst, &lst) == 0 &&
                   S_ISLNK(lst.st_mode) && tlen > 0 && strcmp(got_target, want_target) == 0);

    at("/Applications/.BC.T_123456", bc_reg);
    at("/Applications/tool", reg_dst);
    int fd = open(bc_reg, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
      (void)write(fd, "bin", 3);
      close(fd);
    }
    (void)darwin::set_guest_mode(bc_reg, -1, 0755);
    (void)darwin::set_owner(bc_reg, -1, 501, 20);
    static constexpr char kGuestAttr[] = "user.com.apple.quarantine";
    static constexpr char kGuestVal[] = "0081;65a1b2c3;Safari;";
    const bool xattr_seeded =
        setxattr(bc_reg, kGuestAttr, kGuestVal, sizeof kGuestVal - 1, 0) == 0;
    int r_reg = path::link_fallback(bc_reg, reg_dst, EACCES);
    int r_reg_dup = path::link_fallback(bc_reg, reg_dst, EACCES);
    // Simulate BOMCopier unlinking the staged source after publication.
    unlink(bc_reg);
    struct stat st2{};
    if (ok_mac) {
      ok_mac = (r_reg == 0 && r_reg_dup == EEXIST && stat(reg_dst, &st2) == 0);
      if (ok_mac) {
        darwin::apply_guest_mode(st2, reg_dst, -1);
        ok_mac = ((st2.st_mode & 07777) == 0755 && st2.st_uid == 501 && st2.st_gid == 20 && st2.st_size == 3);
      }
      if (ok_mac && xattr_seeded) {
        char got_val[64] = {};
        ssize_t vlen = getxattr(reg_dst, kGuestAttr, got_val, sizeof got_val);
        ok_mac = (vlen == static_cast<ssize_t>(sizeof kGuestVal - 1) &&
                  memcmp(got_val, kGuestVal, sizeof kGuestVal - 1) == 0);
      }
    }

    // Non-staged hard link in the same directory must NOT be converted to a copy.
    at("/Applications/plain", plain1);
    at("/Applications/plain-link", plain2);
    fd = open(plain1, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { (void)write(fd, "x", 1); close(fd); }
    int r_plain = path::link_fallback(plain1, plain2, EACCES);

    // Cross-directory ".BC.*" publication must NOT fall back to copying.
    at("/tmp/.BC.T_cross", cross_bc);
    at("/Applications/cross-dst", cross_dst);
    fd = open(cross_bc, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { (void)write(fd, "y", 1); close(fd); }
    int r_cross = path::link_fallback(cross_bc, cross_dst, EACCES);

    // Multi-link staged regular file (st_nlink > 1) must NOT be copied independently.
    char bc_shared[path::kMax], bc_shared_alias[path::kMax], bc_shared_dst[path::kMax];
    at("/Applications/.BC.T_shared", bc_shared);
    at("/Applications/.BC.T_shared_alias", bc_shared_alias);
    at("/Applications/shared-dst", bc_shared_dst);
    fd = open(bc_shared, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) { (void)write(fd, "z", 1); close(fd); }
    int r_shared = EACCES;
    if (link(bc_shared, bc_shared_alias) == 0) {
      r_shared = path::link_fallback(bc_shared, bc_shared_dst, EACCES);
    }

    char outside[path::kMax];
    snprintf(outside, sizeof outside, "%s-outside", root);
    ok_mac = ok_mac && r_plain == EACCES && r_cross == EACCES && r_shared == EACCES &&
             (path::link_fallback(bc, outside, EACCES) == EACCES);
    darwin::g_macos_ssv = false;
    if (!ok_mac) {
      fprintf(stderr,
              "FAIL macOS link_fallback (r_sym=%d r_sym_dup=%d r_reg=%d r_reg_dup=%d r_plain=%d r_cross=%d r_shared=%d)\n",
              r_sym, r_sym_dup, r_reg, r_reg_dup, r_plain, r_cross, r_shared);
      ++failures;
    } else {
      printf("ok macOS link_fallback\n");
    }
    unlink(bc_shared_dst); unlink(bc_shared_alias); unlink(bc_shared);
    unlink(cross_dst); unlink(cross_bc);
    unlink(plain2); unlink(plain1);
    unlink(reg_dst); unlink(bc_reg);
    unlink(dst); unlink(bc);
    rmdir(tmpdir); rmdir(appdir);
  }

  {
    char stripped[path::kMax] = {};
    char sibling[path::kMax] = {};
    snprintf(sibling, sizeof sibling, "%s-sibling/file", root);
    bool ok_strip = path::strip_root(root, stripped) && strcmp(stripped, "/") == 0;
    snprintf(p, sizeof p, "%s/dir/file", root);
    ok_strip = ok_strip && path::strip_root(p, stripped) && strcmp(stripped, "/dir/file") == 0;
    ok_strip = ok_strip && !path::strip_root(sibling, stripped);
    if (!ok_strip) {
      fprintf(stderr, "FAIL path::strip_root root-boundary check\n");
      ++failures;
    } else {
      printf("ok path::strip_root root-boundary check\n");
    }
  }

  // "/.vol/FSID/OBJID[/NAME...]" (XNU CONFIG_VOLFS): the name of the object takes its place.
  path::g_path_of_id = [](int32_t fsid, uint64_t ino, char* out, size_t cap) {
    const char* name = fsid != 5 ? nullptr : ino == 2 ? "/" : ino == 7 ? "/dir" : ino == 8 ? "/dir/file" : ino == 9 ? "/link" : ino == 10 ? "/.vol/5/10" : nullptr;
    // The kernel checks a name it kept, which can look like an id itself.
    char real[path::kMax];
    if (name && path::resolve_real(name, false, real)) return false;
    if (!name || strlen(name) >= cap) return false;
    strcpy(out, name);
    return true;
  };
  at("/dir/file", want);
  expect("/.vol/5/8", 0, want);
  expect("/.vol/5/7/file", 0, want);
  expect("/.vol/5//7//file", 0, want);
  expect("/.vol/5/7/../dir/file", 0, want);
  expect("/.vol/5/2/dir/file", 0, want);
  expect("/.vol/5/9/file", 0, want);
  expect("/.nofollow/.vol/5/8", 0, want);
  expect("/.nofollow/.vol/5/9/file", darwin::ELOOP_);
  expect("/.vol/5/8/..", darwin::ENOTDIR_);
  at("/link", want);
  expect("/.vol/5/9", 0, want, false);
  at("/dir/absent", want);
  expect("/.vol/5/7/absent", 0, want);  // the host call reports it
  snprintf(want, sizeof want, "%s/", root);
  expect("/.vol/5/2", 0, want);
  expect("/.vol/5/@", 0, want);
  // Any other path that begins so is looked up as it is, in a folder ".vol" if there is one.
  at("/.vol", want); mkdir(want, 0755);
  expect("/.vol", 0, want);
  expect("/.vol/", 0, want);
  for (const char* bad : {"/.vol/5/6", "/.vol/6/8", "/.vol/5", "/.vol/5/", "/.vol/abc", "/.vol/5/8x", "/.vol/5/x", "/.vol/5/@/dir",
                          "/.vol/-5/8", "/.vol/ 5/8", "/.vol/+5/8", "/.vol/5/-8", "/.vol/0/8", "/.vol/4294967301/8",
                          "/.vol/18446744073709551621/8", "/.vol/5/18446744073709551624"}) {
    char found[path::kMax];
    if (path::resolve(bad, true, found) == 0 && access(found, F_OK) == 0) {
      fprintf(stderr, "FAIL %s names %s\n", bad, found);
      ++failures;
    }
  }
  at("/.vol/5", p); mkdir(p, 0755);
  at("/.vol/5/10", want);
  expect("/.vol/5/10", 0, want);
  rmdir(p);
  at("/.vol", p); rmdir(p);
  expect(("/.vol/5/7/" + std::string(path::kMax - 12, 'x')).c_str(), darwin::ENAMETOOLONG_);

  // chroot(2): absolute names, ".." and absolute link targets stop at the new root.
  {
    at("/jail", p); mkdir(p, 0755);
    at("/jail/in", p); mkdir(p, 0755);
    at("/jail/in/file", p); if (FILE* f = fopen(p, "w")) fclose(f);
    at("/jail/dir", p); mkdir(p, 0755);
    at("/jail/dir/file", p); if (FILE* f = fopen(p, "w")) fclose(f);
    at("/jail/up", p); if (symlink("..", p) != 0) ++failures;
    at("/jail/abs", p); if (symlink("/dir/file", p) != 0) ++failures;
    const pid_t pid = fork();
    if (pid == 0) {
      int failed = 0;
      auto check = [&](int step, bool cond) {
        if (!cond && !failed) failed = step;
        return cond;
      };
      char host[path::kMax], fdpath[path::kMax], expect[path::kMax];
      int fd;
      // A file and a missing name are not roots: ENOTDIR and ENOENT.
      check(1, path::chroot("/dir/file") == darwin::ENOTDIR_);
      check(2, path::chroot("/missing") == darwin::ENOENT_);
      // The root moves while an id is looked up: the name it has is used as seen from the root
      // the lookup began with.
      path::g_path_of_id = [](int32_t, uint64_t, char* out, size_t) {
        strcpy(out, "/jail/in/file");
        return path::chroot("/jail") == 0;
      };
      snprintf(expect, sizeof expect, "%s/jail/in/file", root);
      check(3, path::resolve("/.vol/5/7", true, host) == 0 && !strcmp(host, expect) && path::chrooted());
      // An absolute name is inside the root; ".." at the root is the root itself.
      snprintf(expect, sizeof expect, "%s/jail/in/file", root);
      check(4, path::resolve("/in/file", true, host) == 0 && !strcmp(host, expect));
      check(5, path::resolve("/../in/file", true, host) == 0 && !strcmp(host, expect));
      check(6, path::resolve("/in/../../in/file", true, host) == 0 && !strcmp(host, expect));
      snprintf(expect, sizeof expect, "%s/jail", root);
      check(7, path::resolve("/up/..", true, host) == 0 && !strcmp(host, expect));
      snprintf(expect, sizeof expect, "%s/jail/in", root);
      check(8, path::resolve("/up/../in", true, host) == 0 && !strcmp(host, expect));
      // An object by id is named from the new root, and one outside it is not found.
      path::g_path_of_id = [](int32_t, uint64_t ino, char* out, size_t) {
        strcpy(out, ino == 7 ? "/jail/in" : ino == 8 ? "/dir/file" : "/jail");
        return true;
      };
      snprintf(expect, sizeof expect, "%s/jail/in/file", root);
      check(40, path::resolve("/.vol/5/7/file", true, host) == 0 && !strcmp(host, expect));
      check(41, path::resolve("/.vol/5/6/in/file", true, host) == 0 && !strcmp(host, expect));
      check(42, path::resolve("/.vol/5/8", true, host) != 0 || access(host, F_OK) != 0);
      // An absolute link target names a path inside the root as well.
      snprintf(expect, sizeof expect, "%s/jail/dir/file", root);
      check(9, path::resolve("/abs", true, host) == 0 && !strcmp(host, expect));
      // Relative names start from the working directory, inside the root.
      snprintf(expect, sizeof expect, "%s/jail/in/file", root);
      check(10, path::chdir("/in") == 0);
      check(11, path::resolve("file", true, host) == 0 && !strcmp(host, expect));
      check(12, path::resolve("../in/file", true, host) == 0 && !strcmp(host, expect));
      // An open file and directory have real names, which to_process_name() turns into what
      // the process sees, and a lookup under that directory stays inside the root.
      snprintf(expect, sizeof expect, "%s/jail/in/file", root);
      fd = open(expect, O_RDONLY);
      check(13, fd >= 0 && path::fd_guest_path(fd, fdpath) == 0 && !strcmp(fdpath, "/jail/in/file") &&
                    path::resolve_real(fdpath, true, host) == 0 && !strcmp(host, expect) &&
                    path::to_process_name(fdpath) && !strcmp(fdpath, "/in/file"));
      if (fd >= 0) close(fd);
      snprintf(expect, sizeof expect, "%s/jail/in", root);
      fd = open(expect, O_RDONLY | O_DIRECTORY);
      check(14, fd >= 0 && path::fd_guest_path(fd, fdpath) == 0 && !strcmp(fdpath, "/jail/in"));
      snprintf(expect, sizeof expect, "%s/jail/in/file", root);
      check(15, path::resolve("file", true, host, nullptr, fdpath) == 0 && !strcmp(host, expect));
      check(16, path::resolve("../../in/file", true, host, nullptr, fdpath) == 0 && !strcmp(host, expect));
      // What resolve() found has a real name too, and a file outside the root no other.
      char real[path::kMax];
      check(17, path::resolve("/abs", true, host, real) == 0 && !strcmp(real, "/jail/dir/file"));
      strcpy(real, "/jailed");
      check(18, !path::to_process_name(real) && !strcmp(real, "/jailed"));
      if (fd >= 0) close(fd);
      if (failed) {
        fprintf(stderr, "FAIL chroot path resolution (step %d)\n", failed);
        _exit(1);
      }
      _exit(0);
    }
    int status = 0;
    const bool child_ok = pid >= 0 && waitpid(pid, &status, 0) == pid &&
                          WIFEXITED(status) && WEXITSTATUS(status) == 0;
    if (!child_ok) {
      if (pid < 0) fprintf(stderr, "FAIL chroot path resolution (fork)\n");
      ++failures;
    } else {
      printf("ok chroot keeps absolute names, \"..\" and link targets inside the root\n");
    }
    at("/jail/in/file", p); unlink(p);
    at("/jail/dir/file", p); unlink(p);
    at("/jail/up", p); unlink(p);
    at("/jail/abs", p); unlink(p);
    at("/jail/in", p); rmdir(p);
    at("/jail/dir", p); rmdir(p);
    at("/jail", p); rmdir(p);
  }

  // Clean up.
  at("/dir/file", p); unlink(p);
  at("/dir/sub", p); rmdir(p);
  std::error_code gone;
  at("/dir", p); std::filesystem::remove_all(p, gone);
  at("/link", p); unlink(p);
  at("/other", p); rmdir(p);
  if (rmdir(root) != 0) {
    perror("pathtest: rmdir root");
    ++failures;
  }

  if (failures) {
    fprintf(stderr, "pathtest: %d failed\n", failures);
    return 1;
  }
  printf("pathtest: all ok\n");
  return 0;
}
