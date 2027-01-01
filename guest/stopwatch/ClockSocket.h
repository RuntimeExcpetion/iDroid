// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#import <Foundation/Foundation.h>
#include "clock_socket_io.h"
#include <errno.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

enum { kClockSocketTimeoutMs = 8000 };

static BOOL transfer(int fd, void *msg, size_t size, BOOL sending) {
  return clock_socket_transfer_all(fd, msg, size, sending != NO,
                                   kClockSocketTimeoutMs)
             ? YES
             : NO;
}

static void serve(const char *path, void (^session)(int)) {
  int server = socket(AF_UNIX, SOCK_STREAM, 0);
  if (server < 0)
    return;
  struct sockaddr_un addr = {.sun_family = AF_UNIX};
  strlcpy(addr.sun_path, path, sizeof(addr.sun_path));
  unlink(path);
  if (bind(server, (void *)&addr, sizeof(addr)) || chmod(path, 0600) ||
      listen(server, 1)) {
    close(server);
    return;
  }
  for (;;) {
    int fd = accept(server, NULL, NULL);
    if (fd < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    @autoreleasepool {
      int one = 1;
      struct timeval tv = {.tv_sec = kClockSocketTimeoutMs / 1000};
      @try {
        if (!setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) &&
            !setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) &&
            !setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv))) {
          session(fd);
        }
      } @catch (NSException *exception) {
        // A changed framework interface ends this session.
      }
    }
    close(fd);
  }
  close(server);
}
