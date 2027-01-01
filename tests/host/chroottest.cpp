// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of chroot(2) through the system calls that follow it: names, open directories and
// the working directory keep meaning the same files, attributes and descriptors name a file
// the same way, and a program inside the new root can be started.
//   scripts/test-host.sh
#include <sys/wait.h>

#include <atomic>
#include <string>
#include <thread>

#include "../../kernel/diskimage.h"
#include "syscalls.h"

namespace {

constexpr uint64_t kCwd = static_cast<uint64_t>(-2);  // AT_FDCWD
uint64_t g_page;                                      // names at 0, answers at 0x1000, the rest above

std::string host(const char* name) { return std::string(path::root()) + name; }
void dir(const char* name) { mkdir(host(name).c_str(), 0755); }
void file(const char* name, const char* text, mode_t mode) {
  const std::string h = host(name);
  FILE* f = fopen(h.c_str(), "w");
  if (!f) {
    perror(h.c_str());
    exit(1);
  }
  fputs(text, f);
  fclose(f);
  chmod(h.c_str(), mode);
}

uint64_t name(const char* text) { return put_text(g_page, text); }
std::string g_long_visible;
void expect_text(const char* what, const char* got, const char* want) {
  if (!strcmp(got, want)) return;
  printf("FAIL %s: %s, not %s\n", what, got, want);
  ++g_failures;
}

// Opens a file and gives the number, after checking which file it is.
int open_is(const char* what, uint64_t dirfd, const char* guest, const char* want) {
  const long long fd = result(call(B_openat, dirfd, name(guest), 0, 0));
  struct stat got{}, st{};
  if (fd < 0) {
    printf("FAIL %s: %lld\n", what, fd);
    ++g_failures;
    return -1;
  }
  stat(host(want).c_str(), &st);
  expect(what, fstat(static_cast<int>(fd), &got) == 0 && got.st_ino == st.st_ino && got.st_dev == st.st_dev, 1);
  return static_cast<int>(fd);
}
void fd_name(const char* what, int fd, const char* want) {
  constexpr uint64_t kGetPath = 50;
  expect(what, result(call(B_fcntl, static_cast<uint64_t>(fd), kGetPath, g_page + 0x1000)), 0);
  expect_text(what, reinterpret_cast<const char*>(g_page + 0x1000), want);
}
// ATTR_CMN_FULLPATH, by name or by descriptor.
void full_path(const char* what, const char* guest, int fd, const char* want) {
  const uint32_t list[6] = {5, 0x08000000u, 0, 0, 0, 0};
  memcpy(reinterpret_cast<void*>(g_page + 0x2000), list, sizeof list);
  const trap::Sys r = guest ? call(B_getattrlist, name(guest), g_page + 0x2000, g_page + 0x1000, 0x800, 0)
                            : call(B_fgetattrlist, static_cast<uint64_t>(fd), g_page + 0x2000, g_page + 0x1000, 0x800, 0);
  expect(what, result(r), 0);
  int32_t at;
  memcpy(&at, reinterpret_cast<void*>(g_page + 0x1004), sizeof at);
  expect_text(what, reinterpret_cast<const char*>(g_page + 0x1004 + at), want);
}

// ATTR_CMN_FSID | ATTR_CMN_FILEID, which also makes the file's name known by its number.
struct Id { int32_t fsid[2]; uint64_t ino; };
Id id_of(const char* guest) {
  const uint32_t list[6] = {5, 0x02000004u, 0, 0, 0, 0};
  memcpy(reinterpret_cast<void*>(g_page + 0x2000), list, sizeof list);
  expect("the id of a file", result(call(B_getattrlist, name(guest), g_page + 0x2000, g_page + 0x1000, 0x800, 0)), 0);
  Id id{};
  memcpy(&id, reinterpret_cast<void*>(g_page + 0x1004), sizeof id);
  return id;
}
long long path_of(const Id& id, uint64_t size) {
  memcpy(reinterpret_cast<void*>(g_page + 0x2000), id.fsid, sizeof id.fsid);
  return result(call(B_fsgetpath, g_page + 0x1000, size, g_page + 0x2000, id.ino));
}
long long open_id(const Id& id, int flags) {
  char text[64];
  snprintf(text, sizeof text, "/.vol/%d/%llu", id.fsid[0], static_cast<unsigned long long>(id.ino));
  return result(call(B_open, name(text), static_cast<uint64_t>(flags), 0644));
}

const char* g_image;  // the real name the exec under way must have
long long exec(const char* guest) {
  auto* argv = reinterpret_cast<uint64_t*>(g_page + 0x3000);
  argv[0] = put_text(g_page + 0x3800, "tool");
  argv[1] = 0;
  return result(call(B_execve, name(guest), g_page + 0x3000, g_page + 0x3008));
}

template <class F>
void in_child(const char* what, F run) {
  fflush(stdout);
  const pid_t pid = fork();
  if (pid == 0) {
    g_failures = 0;
    proc::sync_root();
    run();
    fflush(stdout);
    _exit(g_failures != 0);
  }
  int status = 0;
  waitpid(pid, &status, 0);
  expect(what, status, 0);
}

}  // namespace

// An exec that found its program and looks at the image (-Wl,--wrap in scripts/test-host.sh):
// there is none to start here.
extern "C" bool __wrap__ZN6idroid9diskimage9plan_execEPKcPKS2_RNS0_11ExecRequestE(const char* image,
                                                                                  const char* const*,
                                                                                  diskimage::ExecRequest&) {
  expect_text("the image of an exec", image, g_image ? g_image : "(none)");
  fflush(stdout);
  _exit(g_failures != 0);
}

int main() {
  start("chroottest");
  trap::init_ino_cache();  // names by number, as main.cpp does
  for (const char* d : {"/jail", "/jail/bin", "/jail/in", "/jail/in/bulk", "/out", "/System", "/System/Library", "/System/Library/Fonts"})
    dir(d);
  file("/jail/in/file", "in", 0644);
  file("/jail/in/unlinked", "u", 0644);
  file("/jail/in/bulk/child", "c", 0644);
  {
    std::string host_long = "/jail";
    g_long_visible.clear();
    for (int i = 0; i < 5; ++i) {
      const std::string part(200, static_cast<char>('a' + i));
      host_long += "/" + part;
      g_long_visible += "/" + part;
      dir(host_long.c_str());
    }
    const std::string leaf = "filename123456";
    host_long += "/" + leaf;
    g_long_visible += "/" + leaf;
    file(host_long.c_str(), "long", 0644);
  }
  file("/out/file", "out", 0644);
  file("/out/tool", "tool", 0755);
  file("/jail/bin/tool", "tool", 0755);
  file("/jail/bin/plain", "plain", 0644);
  file("/jail/bin/script", "#!/bin/plain\n", 0755);
  {
    std::string nested = "/jail";
    for (int i = 0; i < 32; ++i) {
      nested += "/a";
      dir(nested.c_str());
    }
  }
  g_page = guest_pages(0x4000);

  in_child("chroot", [] {
    const int out = open_is("a directory outside", kCwd, "/out", "/out");
    const Id in_file = id_of("/jail/in/file"), out_file = id_of("/out/file"), jail = id_of("/jail");
    expect("fsgetpath", path_of(out_file, 0x400), static_cast<long long>(sizeof "/out/file"));
    expect_text("fsgetpath", reinterpret_cast<const char*>(g_page + 0x1000), "/out/file");
    // open(2) of a directory with O_CREAT, by name and by id.
    constexpr int kCreat = 0x200, kExcl = 0x800;
    expect("O_CREAT of a directory", result(call(B_open, name("/jail"), kCreat, 0644)), -darwin::EISDIR_);
    expect("O_CREAT of a directory by id", open_id(jail, kCreat), -darwin::EISDIR_);
    expect("O_EXCL of a directory by id", open_id(jail, kCreat | kExcl), -darwin::EEXIST_);
    expect("chroot of a file", result(call(B_chroot, name("/out/file"))), -darwin::ENOTDIR_);
    expect("chroot", result(call(B_chroot, name("/jail"))), 0);
    char shared_root[path::kMax];
    expect("the shared root of a chrooted process",
           proc::root_of(proc::self_pid(), shared_root, sizeof shared_root) &&
               strcmp(shared_root, "/jail") == 0,
           1);

    // By number: a file is named from the new root, and one outside it is not found. The
    // buffer has to hold no more than the name given.
    expect("fsgetpath inside", path_of(in_file, sizeof "/in/file"), static_cast<long long>(sizeof "/in/file"));
    expect_text("fsgetpath inside", reinterpret_cast<const char*>(g_page + 0x1000), "/in/file");
    expect("fsgetpath into a short buffer", path_of(in_file, sizeof "/in/file" - 1), -darwin::ENOSPC_);
    expect("fsgetpath outside", path_of(out_file, 0x400), -darwin::ENOENT_);
    expect("fsgetpath of the root", path_of(jail, 0x400), static_cast<long long>(sizeof "/"));
    expect_text("fsgetpath of the root", reinterpret_cast<const char*>(g_page + 0x1000), "/");

    open_is("an absolute name", kCwd, "/in/file", "/jail/in/file");
    expect("a name outside", result(call(B_open, name("/out/file"), 0, 0)), -darwin::ENOENT_);
    const int in = open_is("a directory", kCwd, "/in", "/jail/in");
    const int fd = open_is("a name under an open directory", static_cast<uint64_t>(in), "file", "/jail/in/file");
    open_is("a name above one", static_cast<uint64_t>(in), "../../in/file", "/jail/in/file");
    open_is("a name under a directory outside", static_cast<uint64_t>(out), "file", "/out/file");
    expect("fstatat", result(call(B_fstatat64, static_cast<uint64_t>(in), name("file"), g_page + 0x1000, 0)), 0);

    fd_name("the name of a file", fd, "/in/file");
    fd_name("the name of a directory", in, "/in");
    full_path("the full path by name", "/in/file", -1, "/in/file");
    full_path("the full path by descriptor", nullptr, fd, "/in/file");

    // An unlinked open file: the name is the process's, without the host's deletion marker.
    {
      const int ufd = open_is("a file to unlink", kCwd, "/in/unlinked", "/jail/in/unlinked");
      unlink(host("/jail/in/unlinked").c_str());
      fd_name("an unlinked file's name", ufd, "/in/unlinked");
      close(ufd);
    }

    // A visible name that fits the 1024-byte fcntl buffer stays whole even when its
    // canonical name, with the process root in front, is longer.
    {
      const std::string long_host = "/jail" + g_long_visible;
      const int lfd = open_is("a long visible name", kCwd, g_long_visible.c_str(), long_host.c_str());
      fd_name("the name of a long file", lfd, g_long_visible.c_str());
      close(lfd);
    }

    // Bulk enumeration looks up each entry under the directory itself, not under a second
    // copy of the root, and reports the directory's actual parent inode.
    {
      const int dirfd = open_is("a directory to list", kCwd, "/in/bulk", "/jail/in/bulk");
      const uint32_t list[6] = {5, 0x84000001u, 0, 0, 0, 0};  // RETURNED | NAME | PARENTID
      memcpy(reinterpret_cast<void*>(g_page + 0x2000), list, sizeof list);
      memset(reinterpret_cast<void*>(g_page + 0x1000), 0, 0x800);
      expect("bulk entries",
             result(call(B_getattrlistbulk, static_cast<uint64_t>(dirfd), g_page + 0x2000, g_page + 0x1000, 0x800, 0)), 1);
      struct stat parent{};
      stat(host("/jail/in/bulk").c_str(), &parent);
      const uint8_t* rec = reinterpret_cast<const uint8_t*>(g_page + 0x1000);
      uint64_t parent_ino = 0;
      memcpy(&parent_ino, rec + 32, 8);
      expect("the parent inode of a listed entry", parent_ino == static_cast<uint64_t>(parent.st_ino), 1);
      int32_t at = 0;
      memcpy(&at, rec + 24, sizeof at);
      expect_text("the name of a listed entry", reinterpret_cast<const char*>(rec + 24 + at), "child");
      close(dirfd);
    }

    expect("fchdir", result(call(B_fchdir, static_cast<uint64_t>(in))), 0);
    open_is("a relative name", kCwd, "file", "/jail/in/file");
    expect_text("the working directory", path::process_cwd(), "/jail/in");
    expect("chdir", result(call(B_chdir, name("/"))), 0);
    open_is("a relative name from the root", kCwd, "in/file", "/jail/in/file");

    // At the new root the working directory and the root record are the same directory.
    {
      memset(reinterpret_cast<void*>(g_page + 0x1000), 0, 1176 * 2);
      const trap::Sys r = call(B_proc_info, 2, static_cast<uint64_t>(proc::self_pid()), 9, 0, g_page + 0x1000, 1176 * 2);
      expect("vnodepathinfo", result(r), 1176 * 2);
      const uint8_t* b = reinterpret_cast<const uint8_t*>(g_page + 0x1000);
      struct stat jail{};
      stat(host("/jail").c_str(), &jail);
      uint64_t cwd_ino = 0, root_ino = 0;
      memcpy(&cwd_ino, b + 8, 8);
      memcpy(&root_ino, b + 1176 + 8, 8);
      expect("the cwd and root inodes agree", cwd_ino == static_cast<uint64_t>(jail.st_ino) && root_ino == cwd_ino, 1);
      expect_text("the cwd's name at the root", reinterpret_cast<const char*>(b + 152), "/");
      expect_text("the root's name", reinterpret_cast<const char*>(b + 1176 + 152), "/");
    }
  });

  // A sealed system directory's name is taken from its descriptor as it is.
  in_child("chroot into the system", [] {
    expect("chroot", result(call(B_chroot, name("/System"))), 0);
    const int fd = open_is("a system directory", kCwd, "/Library", "/System/Library");
    expect("fchdir", result(call(B_fchdir, static_cast<uint64_t>(fd))), 0);
    open_is("a relative name", kCwd, "Fonts", "/System/Library/Fonts");
  });

  // A child starts with the root it inherited, not a shared record left by an earlier child.
  in_child("a child reports its inherited root", [] {
    char shared_root[path::kMax];
    expect("the inherited root",
           proc::root_of(proc::self_pid(), shared_root, sizeof shared_root) &&
               strcmp(shared_root, path::process_root()) == 0,
           1);
    expect_text("the inherited root name", shared_root, "/");
  });

  // Two threads changing the root at once must leave the shared record on the root that
  // actually won, never a snapshot taken before the other thread published its change.
  in_child("concurrent chroot root updates", [] {
    expect("chroot", result(call(B_chroot, name("/jail"))), 0);
    put_text(g_page + 0x2000, "/.");
    put_text(g_page + 0x2100, "/a");
    std::atomic<int> ready{0};
    std::atomic<bool> go{false};
    for (int i = 0; i < 16; ++i) {
      trap::Sys stay{}, descend{};
      ready.store(0);
      go.store(false);
      std::thread settle([&] {
        ready.fetch_add(1);
        while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
        stay = call(B_chroot, g_page + 0x2000);
      });
      std::thread child([&] {
        ready.fetch_add(1);
        while (!go.load(std::memory_order_acquire)) std::this_thread::yield();
        descend = call(B_chroot, g_page + 0x2100);
      });
      while (ready.load() != 2) std::this_thread::yield();
      go.store(true, std::memory_order_release);
      settle.join();
      child.join();
      expect("chroot while another thread changes it", result(stay), 0);
      expect("nested chroot while another thread changes it", result(descend), 0);
      char shared_root[path::kMax];
      const bool have = proc::root_of(proc::self_pid(), shared_root, sizeof shared_root);
      expect("the shared root matches the current root",
             have && strcmp(shared_root, path::process_root()) == 0, 1);
      if (have && strcmp(shared_root, path::process_root()) != 0)
        printf("FAIL shared root: %s, current %s\n", shared_root, path::process_root());
    }
  });

  in_child("execve", [] {
    expect("chroot", result(call(B_chroot, name("/jail"))), 0);
    // Its interpreter is there and may not be executed: the script itself has been read.
    expect("execve of a script", exec("/bin/script"), -darwin::EACCES_);
    g_image = "/jail/bin/tool";
    expect("execve came back", exec("/bin/tool"), 0);
  });
  in_child("execve from a directory outside", [] {
    expect("chdir", result(call(B_chdir, name("/out"))), 0);
    expect("chroot", result(call(B_chroot, name("/jail"))), 0);
    g_image = "/out/tool";
    expect("execve came back", exec("tool"), 0);
  });
  // posix_spawn(pid, path, desc, argv, envp), which looks at the program before it makes a process.
  in_child("posix_spawn of a script", [] {
    expect("chroot", result(call(B_chroot, name("/jail"))), 0);
    memset(reinterpret_cast<void*>(g_page + 0x3000), 0, 16);
    expect("posix_spawn of a script",
           result(call(B_posix_spawn, g_page + 0x2000, name("/bin/script"), 0, g_page + 0x3000, g_page + 0x3000)),
           -darwin::EACCES_);
  });
  // A program that exists: spawn hands exec the canonical name it validated, not the
  // invoked name, which here would be looked up outside the root. SETEXEC runs the spawn
  // in this process, as there is no child to wait for in the test.
  in_child("posix_spawn with SETEXEC", [] {
    expect("chroot", result(call(B_chroot, name("/jail"))), 0);
    uint16_t* attr = reinterpret_cast<uint16_t*>(g_page + 0x2800);
    memset(attr, 0, 72);
    *attr = 0x40;  // POSIX_SPAWN_SETEXEC
    uint64_t* desc = reinterpret_cast<uint64_t*>(g_page + 0x2000);
    memset(desc, 0, 112);
    desc[0] = 256;
    desc[1] = g_page + 0x2800;
    auto* argv = reinterpret_cast<uint64_t*>(g_page + 0x3000);
    argv[0] = put_text(g_page + 0x3800, "tool");
    argv[1] = 0;
    g_image = "/jail/bin/tool";
    expect("posix_spawn came back",
           result(call(B_posix_spawn, 0, name("/bin/tool"), g_page + 0x2000, g_page + 0x3000, g_page + 0x3008)), 0);
  });
  return finish();
}
