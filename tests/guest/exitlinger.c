// SPDX-License-Identifier: GPL-3.0-or-later

// The end of a process with a socket that lingers (SO_LINGER) and has data its peer does not take:
// the parent has the status without waiting for the socket. (No ABI test: XNU waits now and then,
// one time in fifteen on macOS 26, when an acknowledgement of the peer's comes at the wrong time.)
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static double now(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec + t.tv_nsec / 1e9;
}

static int run(const char* key, int seconds) {
  struct sockaddr_in in;
  memset(&in, 0, sizeof in);
  in.sin_family = AF_INET;
  in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  socklen_t n = sizeof in;
  int listener = socket(AF_INET, SOCK_STREAM, 0), full[2];
  if (listener < 0 || bind(listener, (struct sockaddr*)&in, sizeof in) || listen(listener, 1) ||
      getsockname(listener, (struct sockaddr*)&in, &n) || pipe(full))
    return 1;
  pid_t child = fork();
  if (child == 0) {
    static char data[65536];
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0 || connect(s, (struct sockaddr*)&in, sizeof in)) _exit(1);
    fcntl(s, F_SETFL, O_NONBLOCK);
    while (write(s, data, sizeof data) > 0) {}
    fcntl(s, F_SETFL, 0);
    struct linger l = {seconds > 0, seconds};
    if (setsockopt(s, SOL_SOCKET, SO_LINGER_SEC, &l, sizeof l)) _exit(1);
    _exit(write(full[1], "x", 1) != 1);
  }
  close(full[1]);
  if (child < 0) return 1;
  struct pollfd ready = {listener, POLLIN, 0};
  int peer = poll(&ready, 1, 10000) == 1 ? accept(listener, NULL, NULL) : -1, status = -1;
  char c;
  if (peer < 0 || read(full[0], &c, 1) != 1) {
    printf("FAIL %s: the child did not get ready\n", key);
    kill(child, SIGKILL);
    waitpid(child, NULL, 0);
    return 1;
  }
  double from = now();
  if (waitpid(child, &status, 0) != child) return 1;
  const double waited = now() - from;
  printf("%s %s: status %d after %.2f s\n", !status && waited < 2 ? "ok" : "FAIL", key, status, waited);
  close(peer);
  close(listener);
  close(full[0]);
  return status || waited >= 2;
}

int main(void) {
  if (run("no linger", 0) || run("five seconds", 5)) return 1;
  puts("done");
  return 0;
}
