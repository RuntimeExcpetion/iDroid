// SPDX-License-Identifier: GPL-3.0-or-later

// libSystem's acl_set_* and acl_get_*: an owner gives its folder an ACL (iCloud Drive's bird
// does, as mobile), the ACL is read back, and nothing else of the file changes.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

// <sys/acl.h> and <membership.h>, of which not every SDK has the second.
typedef void *acl_t, *acl_entry_t, *acl_permset_t;
enum { kExtended = 0x100, kExtendedDeny = 2, kDelete = 1 << 4 };
acl_t acl_init(int);
int acl_create_entry(acl_t*, acl_entry_t*);
int acl_set_tag_type(acl_entry_t, int);
int acl_set_qualifier(acl_entry_t, const void*);
int acl_get_permset(acl_entry_t, acl_permset_t*);
int acl_add_perm(acl_permset_t, int);
int acl_set_fd(int, acl_t);
int acl_set_file(const char*, int, acl_t);
acl_t acl_get_fd(int);
acl_t acl_get_file(const char*, int);
ssize_t acl_size(acl_t);
ssize_t acl_copy_ext(void*, acl_t, ssize_t);
int mbr_gid_to_uuid(gid_t, unsigned char*);

static int same(acl_t a, acl_t b) {
  char x[512] = {0}, y[512] = {0};
  if (!a || !b) return 0;
  const ssize_t n = acl_size(a);
  return n > 0 && n <= (ssize_t)sizeof x && acl_size(b) == n && acl_copy_ext(x, a, sizeof x) == n &&
         acl_copy_ext(y, b, sizeof y) == n && !memcmp(x, y, (size_t)n);
}

// "everyone deny delete"
static acl_t make_acl(void) {
  unsigned char everyone[16];
  acl_t acl = acl_init(1);
  acl_entry_t entry;
  acl_permset_t perms;
  assert(acl && !acl_create_entry(&acl, &entry) && !acl_set_tag_type(entry, kExtendedDeny));
  assert(!mbr_gid_to_uuid(12, everyone) && !acl_set_qualifier(entry, everyone));
  assert(!acl_get_permset(entry, &perms) && !acl_add_perm(perms, kDelete));
  return acl;
}

// Two files that change places, by name and in the descriptor `slot`, until `stop`.
static struct {
  const char *a, *b;
  int fd_a, fd_b, slot;
  atomic_int stop;
} swapped;

static void* swap(void* unused) {
  (void)unused;
  while (!swapped.stop) {
    assert(!renamex_np(swapped.a, swapped.b, RENAME_SWAP));
    assert(dup2(swapped.fd_a, swapped.slot) >= 0 && dup2(swapped.fd_b, swapped.slot) >= 0);
  }
  return NULL;
}

// The file whose owner is looked at is the one that gets the ACL, whatever its name or its
// descriptor leads to meanwhile: root's file never gets mobile's.
static void swap_files(const char* roots, const char* own) {
  acl_t acl = make_acl();
  swapped.a = roots;
  swapped.b = own;
  swapped.fd_a = open(roots, O_RDONLY);
  swapped.fd_b = open(own, O_RDONLY | O_CREAT, 0644);
  swapped.slot = dup(swapped.fd_b);
  assert(swapped.fd_a >= 0 && swapped.fd_b >= 0 && swapped.slot >= 0);
  pthread_t thread;
  assert(!pthread_create(&thread, NULL, swap, NULL));
  for (int i = 0; i < 1000; ++i) {
    assert(!acl_set_file(own, kExtended, acl) || errno == EPERM);
    assert(!acl_get_fd(swapped.fd_a));
    assert(!acl_set_fd(swapped.slot, acl) || errno == EPERM);
    assert(!acl_get_fd(swapped.fd_a));
  }
  swapped.stop = 1;
  assert(!pthread_join(thread, NULL));
  assert(same(acl, acl_get_fd(swapped.fd_b)));
}

static void round_trip(const char* dir) {
  acl_t acl = make_acl();
  assert(!mkdir(dir, 0750));
  struct stat before, after;
  const int fd = open(dir, O_RDONLY);
  assert(fd >= 0 && !fstat(fd, &before));
  assert(!acl_get_fd(fd) && errno == ENOENT);
  assert(!acl_set_fd(fd, acl));
  assert(same(acl, acl_get_fd(fd)) && same(acl, acl_get_file(dir, kExtended)));
  // Only the ACL goes when only that is removed, here through a descriptor for events.
  filesec_t only_acl = filesec_init();
  assert(only_acl && !filesec_set_property(only_acl, FILESEC_ACL, _FILESEC_REMOVE_ACL));
  const int event_fd = open(dir, O_EVTONLY);
  assert(event_fd >= 0 && !fchmodx_np(event_fd, only_acl) && !acl_get_fd(fd) && errno == ENOENT);
  close(event_fd);
  assert(!acl_set_file(dir, kExtended, acl) && same(acl, acl_get_fd(fd)));
  assert(!fstat(fd, &after) && after.st_uid == before.st_uid && after.st_gid == before.st_gid &&
         after.st_mode == before.st_mode);
  // Not while the folder may not change.
  acl_t none = acl_init(1);
  assert(!chflags(dir, UF_IMMUTABLE));
  assert(acl_set_fd(fd, none) == -1 && errno == EPERM && same(acl, acl_get_fd(fd)));
  assert(!chflags(dir, 0));
  assert(!fchmodx_np(fd, only_acl) && !acl_get_fd(fd) && errno == ENOENT);
  assert(!fstat(fd, &after) && after.st_uid == before.st_uid && after.st_mode == before.st_mode);
  close(fd);
  assert(!rmdir(dir));
}

int main(void) {
  const char* base = "/private/var/tmp/acltest";
  char dir[64], own[64], roots_file[64], own_file[64];
  snprintf(dir, sizeof dir, "%s/root", base);
  snprintf(own, sizeof own, "%s/mobile", base);
  snprintf(roots_file, sizeof roots_file, "%s/root.txt", base);
  snprintf(own_file, sizeof own_file, "%s/mobile.txt", base);
  rmdir(dir);
  rmdir(own);
  unlink(roots_file);
  unlink(own_file);
  unlink("/private/var/tmp/acltest/link");
  rmdir(base);
  assert(!mkdir(base, 0777) && !chmod(base, 0777));
  round_trip(dir);
  // A folder of root's is not mobile's to give an ACL.
  assert(!mkdir(dir, 0755));
  close(open(roots_file, O_CREAT | O_RDWR, 0644));
  // A name that ends in a slash is a folder's, or a link's to one.
  char slash[64], link[64];
  snprintf(slash, sizeof slash, "%s/", roots_file);
  snprintf(link, sizeof link, "%s/link", base);
  acl_t acl = make_acl();
  errno = 0;
  assert(acl_set_file(slash, kExtended, acl) == -1 && errno == ENOTDIR);
  assert(!acl_get_file(roots_file, kExtended));
  assert(!symlink(dir, link));
  snprintf(slash, sizeof slash, "%s/", link);
  assert(!acl_set_file(slash, kExtended, acl) && same(acl, acl_get_file(dir, kExtended)));
  assert(!unlink(link));
  const pid_t pid = fork();
  if (!pid) {
    if (setgid(501) || setuid(501)) _exit(2);
    round_trip(own);
    const int fd = open(dir, O_RDONLY);
    acl_t none = acl_init(1);
    errno = 0;
    assert(fd >= 0 && acl_set_fd(fd, none) == -1 && errno == EPERM);
    swap_files(roots_file, own_file);
    _exit(0);
  }
  int status = -1;
  assert(waitpid(pid, &status, 0) == pid && status == 0);
  assert(!unlink(roots_file) && !unlink(own_file) && !rmdir(dir) && !rmdir(base));
  puts("done");
  return 0;
}
