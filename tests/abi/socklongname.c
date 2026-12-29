// SPDX-License-Identifier: GPL-3.0-or-later

// The names of local sockets whose paths are as long as sockaddr_un holds: getsockname,
// getpeername and recvfrom give back the path that was bound, as it was written. Go's
// net.UnixListener reads its own name so, and takes a socket with a path to have one.
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#include "abi.h"

#define ROOM sizeof(((struct sockaddr_un*)0)->sun_path)

static const char* g_case;

static void rec(const char* what, const char* value) {
  char key[128];
  snprintf(key, sizeof key, "%s, %s", g_case, what);
  REC(key, "%s", value);
}

static struct sockaddr_un address(const char* path) {
  struct sockaddr_un un;
  memset(&un, 0, sizeof un);
  un.sun_family = AF_UNIX;
  size_t n = strlen(path);
  memcpy(un.sun_path, path, n < ROOM ? n : ROOM);
  un.sun_len = sizeof un;
  return un;
}

// What an address says of the path that was bound.
static const char* told(int r, const struct sockaddr_un* un, socklen_t len, const char* path) {
  static char text[32];
  if (r < 0) {
    snprintf(text, sizeof text, "errno %d", errno);
    return text;
  }
  size_t at = offsetof(struct sockaddr_un, sun_path);
  size_t room = len > at ? len - at : 0;
  size_t n = strnlen(un->sun_path, room < ROOM ? room : ROOM);
  if (!n) return "no name";
  return n == strlen(path) && !memcmp(un->sun_path, path, n) ? "as bound" : "another name";
}

static const char* own_name(int fd, const char* path) {
  struct sockaddr_un un;
  socklen_t len = sizeof un;
  return told(getsockname(fd, (struct sockaddr*)&un, &len), &un, len, path);
}

static const char* peer_name(int fd, const char* path) {
  struct sockaddr_un un;
  socklen_t len = sizeof un;
  return told(getpeername(fd, (struct sockaddr*)&un, &len), &un, len, path);
}

// How many names the directory of `path` has: a socket is one, by whatever it was bound.
static int entries(const char* path) {
  char dir[PATH_MAX];
  snprintf(dir, sizeof dir, "%s", path);
  char* slash = strrchr(dir, '/');
  if (slash) *slash = 0;
  DIR* d = opendir(slash ? dir : ".");
  if (!d) return -1;
  int n = 0;
  for (struct dirent* e; (e = readdir(d));) n += strcmp(e->d_name, ".") && strcmp(e->d_name, "..");
  closedir(d);
  return n;
}

static void names(const char* what, const char* path) {
  g_case = what;
  struct sockaddr_un un = address(path);

  int s = socket(AF_UNIX, SOCK_STREAM, 0);
  int r = bind(s, (struct sockaddr*)&un, sizeof un);
  if (r) {
    rec("bind", told(r, &un, 0, path));
    close(s);
    return;
  }
  rec("listener", own_name(s, path));
  int over = socket(AF_UNIX, SOCK_STREAM, 0);
  r = bind(over, (struct sockaddr*)&un, sizeof un);
  rec("bind over it", r ? told(r, &un, 0, path) : "ok");
  close(over);
  rec("its directory", entries(path) == 1 ? "one name" : "another number of names");
  listen(s, 4);
  int c = socket(AF_UNIX, SOCK_STREAM, 0);
  r = connect(c, (struct sockaddr*)&un, sizeof un);
  rec("connect", r ? told(r, &un, 0, path) : "ok");
  int a = r ? -1 : accept(s, 0, 0);
  rec("client's peer", peer_name(c, path));
  rec("accepted", own_name(a, path));

  // Another process, which did not bind it.
  fflush(stdout);
  pid_t pid = fork();
  if (!pid) {
    rec("listener in a child", own_name(s, path));
    int other = socket(AF_UNIX, SOCK_STREAM, 0);
    r = connect(other, (struct sockaddr*)&un, sizeof un);
    rec("peer of a child's client", r ? told(r, &un, 0, path) : peer_name(other, path));
    _exit(0);
  }
  waitpid(pid, 0, 0);

  unlink(path);
  rec("listener after unlink", own_name(s, path));
  close(a);
  close(c);
  close(s);

  // The same path again, for datagrams: the receiver is told the sender's.
  int from = socket(AF_UNIX, SOCK_DGRAM, 0);
  r = bind(from, (struct sockaddr*)&un, sizeof un);
  rec("bind again", r ? told(r, &un, 0, path) : "ok");
  char to_path[ROOM + 8];
  snprintf(to_path, sizeof to_path, "/tmp/abi-socklongname-%d", (int)getpid());
  struct sockaddr_un to = address(to_path);
  int in = socket(AF_UNIX, SOCK_DGRAM, 0);
  bind(in, (struct sockaddr*)&to, sizeof to);
  sendto(from, "x", 1, 0, (struct sockaddr*)&to, sizeof to);
  struct sockaddr_un src;
  socklen_t len = sizeof src;
  char byte;
  ssize_t n = recvfrom(in, &byte, 1, MSG_DONTWAIT, (struct sockaddr*)&src, &len);
  rec("sender of a datagram", told((int)n, &src, len, path));
  r = (int)sendto(in, "x", 1, 0, (struct sockaddr*)&un, sizeof un);
  rec("datagram to it", r == 1 && recv(from, &byte, 1, MSG_DONTWAIT) == 1 ? "ok" : told(-1, &un, 0, path));
  close(in);
  close(from);
  unlink(to_path);
  unlink(path);
}

// Ends the children there are. A fork that failed is none of them: -1 is every process.
static void end(pid_t* pids, int n) {
  for (int i = 0; i < n; ++i) kill(pids[i], SIGKILL);
  for (int i = 0; i < n; ++i) waitpid(pids[i], 0, 0);
}

// Processes that bind one path at the same time: one gets it, and the sockets of the others
// are as they were, free to be bound to another. Every other one has many descriptors open:
// ikernel's name for the socket has the number of one in it, and its length decides how a
// long path is bound.
static void race(const char* what, const char* path) {
  enum { ROUNDS = 30, BINDERS = 8, OPEN = 120 };
  g_case = what;
  struct sockaddr_un un = address(path);
  int won = 0, free_to_bind = 0;
  fflush(stdout);
  for (int round = 0; round < ROUNDS; ++round) {
    int gate[2];
    if (pipe(gate)) return rec("pipe", "failed");
    pid_t pids[BINDERS];
    for (int i = 0; i < BINDERS; ++i) {
      pids[i] = fork();
      if (pids[i] < 0) {
        end(pids, i);
        return rec("fork", "failed");
      }
      if (pids[i]) continue;
      int s = socket(AF_UNIX, SOCK_STREAM, 0);
      for (int n = 0; i % 2 && n < OPEN; ++n) dup(s);
      char byte, other[16];
      snprintf(other, sizeof other, "other-%d", i);
      struct sockaddr_un second = address(other);
      close(gate[1]);
      read(gate[0], &byte, 1);  // until the parent lets all of them go
      if (!bind(s, (struct sockaddr*)&un, sizeof un)) _exit(1);
      // XNU has either, by how far the other one was.
      if ((errno != EADDRINUSE && errno != EEXIST) || strcmp(own_name(s, path), "no name")) _exit(0);
      int r = bind(s, (struct sockaddr*)&second, sizeof second);
      unlink(other);
      _exit(r ? 0 : 2);
    }
    close(gate[0]);
    close(gate[1]);
    for (int i = 0; i < BINDERS; ++i) {
      int status = 0;
      waitpid(pids[i], &status, 0);
      if (WIFEXITED(status)) won += WEXITSTATUS(status) == 1, free_to_bind += WEXITSTATUS(status) == 2;
    }
    unlink(path);
  }
  rec("bound", won == ROUNDS ? "once each time" : "another number of times");
  rec("the others", free_to_bind == ROUNDS * (BINDERS - 1) ? "free to be bound" : "not all free to be bound");
  rec("left behind", entries(path) ? "something" : "nothing");
}

// Makes a listener or a plain file at `path`, and says whether it is there after `meanwhile`:
// 1, 0, or -1 where the name was not to be had.
static int made_stays(const char* path, int listener, void (*meanwhile)(const char*)) {
  struct sockaddr_un un = address(path);
  int c = socket(AF_UNIX, SOCK_STREAM, 0), there = -1;
  if (listener) {
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (!bind(s, (struct sockaddr*)&un, sizeof un) && !listen(s, 1)) {
      if (meanwhile) meanwhile(path);
      there = !connect(c, (struct sockaddr*)&un, sizeof un);
    }
    close(s);
  } else {
    int f = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (f >= 0) {
      if (meanwhile) meanwhile(path);
      connect(c, (struct sockaddr*)&un, sizeof un);  // as long as above
      struct stat made, now;
      there = !fstat(f, &made) && !lstat(path, &now) && made.st_ino == now.st_ino;
      close(f);
    }
  }
  close(c);
  return there;
}

enum { REPLACERS = 3 };

// Children that bind `path` `times` times each, or until they are ended (0). Returns how many.
static int bind_all_the_time(const char* path, int times, pid_t* pids) {
  struct sockaddr_un un = address(path);
  fflush(stdout);
  for (int i = 0; i < REPLACERS; ++i) {
    pids[i] = fork();
    if (pids[i] < 0) return i;
    if (pids[i]) continue;
    for (int n = 0; !times || n < times; ++n) {
      int s = socket(AF_UNIX, SOCK_STREAM, 0);
      bind(s, (struct sockaddr*)&un, sizeof un);
      close(s);
      if (!times) {
        if (getppid() == 1) _exit(0);
        usleep(20u << i);  // or the parent may hardly ever find the name free
      }
    }
    _exit(0);
  }
  return REPLACERS;
}

static void others_bind(const char* path) {
  pid_t pids[REPLACERS];
  int n = bind_all_the_time(path, 50, pids);
  for (int i = 0; i < n; ++i) waitpid(pids[i], 0, 0);
  if (n < REPLACERS) rec("fork", "failed");
}

// What has the name stays while others bind it: made before they begin, and made anew by a
// process that removes what is there while they are at it. How often that one gets the name
// is chance and no record, only that nothing it made was lost.
static void replace(const char* what, const char* path) {
  g_case = what;
  rec("a listener", made_stays(path, 1, others_bind) == 1 ? "stays" : "does not stay");
  unlink(path);
  rec("a file", made_stays(path, 0, others_bind) == 1 ? "stays" : "does not stay");
  unlink(path);

  pid_t pids[REPLACERS];
  int n = bind_all_the_time(path, 0, pids), made[2] = {0, 0}, lost = 0;
  if (n < REPLACERS) {
    end(pids, n);
    return rec("fork", "failed");
  }
  for (int round = 0; round < 3000; ++round) {
    unlink(path);
    int there = made_stays(path, round % 2, 0);
    made[round % 2] += there >= 0;
    lost += there == 0;
  }
  end(pids, n);
  unlink(path);
  printf("made anew: %d listeners, %d files; %d lost\n", made[1], made[0], lost);
  rec("made anew", lost ? "does not always stay" : "stays");
}

// `dir`/ddd…/s, `size` bytes in all; makes the directory between.
static void fill(char* out, const char* dir, size_t size) {
  size_t n = strlen(dir);
  memcpy(out, dir, n);
  out[n] = '/';
  memset(out + n + 1, 'd', size - n - 3);
  out[size - 2] = 0;
  mkdir(out, 0700);
  out[size - 2] = '/';
  out[size - 1] = 's';
  out[size] = 0;
}

static void remove_parent(char* path) {
  *strrchr(path, '/') = 0;
  rmdir(path);
}

int main(void) {
  // /tmp is a symbolic link, on macOS as on iOS: its own path is the longer one.
  char dir[] = "/tmp/abi-socklongname-XXXXXX";
  char real[PATH_MAX], path[ROOM + 1];
  if (!mkdtemp(dir) || !realpath(dir, real)) return 1;

  snprintf(path, sizeof path, "%s/s", real);
  names("short", path);

  fill(path, real, ROOM - 1);
  names("longest", path);
  remove_parent(path);

  fill(path, real, ROOM);
  names("no room for its end", path);
  remove_parent(path);

  fill(path, dir, ROOM - 1);
  names("through a link", path);
  remove_parent(path);

  memset(path, 's', ROOM - 1);
  path[ROOM - 1] = 0;
  memcpy(path, real, strlen(real));
  path[strlen(real)] = '/';
  names("long last component", path);

  // A name relative to a directory that is itself too deep for sun_path.
  int home = open(".", O_RDONLY);
  char deep[101];
  memset(deep, 'd', sizeof deep - 1);
  deep[sizeof deep - 1] = 0;
  if (chdir(real) || mkdir(deep, 0700) || chdir(deep)) return 1;
  names("relative", "s");
  memset(path, 'r', sizeof path);
  path[80] = 0;
  names("long relative", path);
  race("bound at the same time", path);
  replace("while others bind it", path);
  path[80] = 'r';
  path[70] = 0;
  race("70 bytes at the same time", path);
  path[70] = 'r';
  path[71] = 0;
  race("71 bytes at the same time", path);
  path[71] = 'r';
  path[ROOM - 1] = 0;
  names("longest relative", path);
  if (chdir(real) || rmdir(deep) || fchdir(home)) return 1;

  rmdir(dir);
  ABI_END();
  return 0;
}
