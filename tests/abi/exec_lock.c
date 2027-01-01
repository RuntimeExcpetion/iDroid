// SPDX-License-Identifier: GPL-3.0-or-later

// A record lock on a program survives that the program is started: whatever the kernel opens to look
// at it, the lock's owner still has it.
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include "abi.h"

static const char kProgram[] = "/bin/df";

static void owner(const char *key, pid_t expected) {
  int status;
  pid_t child = fork();
  if (child == 0) {
    struct flock l = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    int fd = open(kProgram, O_RDONLY);
    if (fd < 0 || fcntl(fd, F_GETLK, &l)) _exit(2);
    _exit(l.l_type != F_UNLCK && l.l_pid == expected);
  }
  if (child < 0 || waitpid(child, &status, 0) != child) status = -1;
  REC(key, "owner %d", WIFEXITED(status) ? WEXITSTATUS(status) : -1);
}

int main(void) {
  struct flock l = {.l_type = F_RDLCK, .l_whence = SEEK_SET};
  int fd = open(kProgram, O_RDONLY);
  if (fd < 0) return 1;
  owner("no lock", getpid());
  REC("lock", "%d", fcntl(fd, F_SETLK, &l));
  owner("locked", getpid());
  posix_spawn_file_actions_t quiet;
  posix_spawn_file_actions_init(&quiet);
  posix_spawn_file_actions_addopen(&quiet, 1, "/dev/null", O_WRONLY, 0);
  posix_spawn_file_actions_addopen(&quiet, 2, "/dev/null", O_WRONLY, 0);
  char *argv[] = {(char *)kProgram, 0}, *envp[] = {0};
  pid_t child;
  int e = posix_spawn(&child, kProgram, &quiet, 0, argv, envp), status;
  REC("spawn", "%d", e);
  if (!e) waitpid(child, &status, 0);
  owner("after the spawn", getpid());
  ABI_END();
  return 0;
}
