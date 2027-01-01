// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

namespace idroid::trap {

// Both ends are private descriptors, tracked alongside pending opens so a
// guest fork drops them before the child can run or wait on the parent.
struct VideoFence {
  int reader = -1, writer = -1;
  VideoFence();
  ~VideoFence();
  VideoFence(const VideoFence&) = delete;
  VideoFence& operator=(const VideoFence&) = delete;
  void drop_reader();
};

}  // namespace idroid::trap

namespace idroid::avc {

// A shutdown of the command socket cannot revoke an already mapped RAM
// range. Give the writer and the cancelling thread a single byte to race
// for. Whichever reads it owns the range. A late reader gets EAGAIN or EOF.
// If Android claimed it first, the last read end closes after the final
// plane write (also on exception or process death), independently of the
// socket. The guest keeps its pixel buffer locked until this function exits.
enum class Transfer { Fallback, Complete, Failed };

inline Transfer write_surface(int socket, int ram, uint32_t start, uint32_t uv) {
  trap::VideoFence fence;
  uint8_t mode = 1;
  if (fence.writer < 0) return Transfer::Fallback;
  ssize_t tok;
  do {
    tok = write(fence.writer, &mode, 1);
  } while (tok < 0 && errno == EINTR);
  if (tok != 1) return Transfer::Fallback;

  uint32_t offsets[] = {__builtin_bswap32(start), __builtin_bswap32(uv)};
  iovec io[] = {{&mode, 1}, {offsets, sizeof offsets}};
  int rights[] = {fence.reader, ram};
  alignas(cmsghdr) char data[CMSG_SPACE(sizeof rights)]{};
  msghdr message{};
  message.msg_iov = io;
  message.msg_iovlen = 2;
  message.msg_control = data;
  message.msg_controllen = sizeof data;
  cmsghdr* hdr = CMSG_FIRSTHDR(&message);
  hdr->cmsg_level = SOL_SOCKET;
  hdr->cmsg_type = SCM_RIGHTS;
  hdr->cmsg_len = CMSG_LEN(sizeof rights);
  memcpy(CMSG_DATA(hdr), rights, sizeof rights);
  ssize_t sent;
  do {
    sent = sendmsg(socket, &message, MSG_NOSIGNAL);
  } while (sent < 0 && errno == EINTR);
  if (sent <= 0) return Transfer::Fallback;
  // On AF_UNIX SOCK_STREAM, complete any partial payload write without re-sending SCM_RIGHTS.
  uint8_t wire[1 + sizeof offsets];
  memcpy(wire, &mode, 1);
  memcpy(wire + 1, offsets, sizeof offsets);
  size_t total_sent = static_cast<size_t>(sent);
  while (total_sent < sizeof wire) {
    ssize_t more = send(socket, wire + total_sent, sizeof wire - total_sent, MSG_NOSIGNAL);
    if (more < 0 && errno == EINTR) continue;
    if (more <= 0) break;
    total_sent += static_cast<size_t>(more);
  }
  uint32_t ack = 0;
  size_t got = 0;
  if (total_sent == sizeof wire) {
    timeval orig_tv{};
    socklen_t tv_len = sizeof orig_tv;
    bool has_deadline = false;
    bool tv_modified = false;
    int64_t deadline_ns = 0;
    auto monotonic_ns = []() -> int64_t {
      timespec ts{};
      clock_gettime(CLOCK_MONOTONIC, &ts);
      return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000LL + ts.tv_nsec;
    };
    if (getsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &orig_tv, &tv_len) == 0 &&
        tv_len == sizeof orig_tv && (orig_tv.tv_sec > 0 || orig_tv.tv_usec > 0)) {
      has_deadline = true;
      deadline_ns = monotonic_ns() +
                    static_cast<int64_t>(orig_tv.tv_sec) * 1'000'000'000LL +
                    static_cast<int64_t>(orig_tv.tv_usec) * 1'000LL;
    }
    auto update_timeout = [&]() -> bool {
      if (!has_deadline) return true;
      int64_t rem_ns = deadline_ns - monotonic_ns();
      if (rem_ns <= 0) {
        errno = EAGAIN;
        return false;
      }
      timeval rem_tv{
          static_cast<time_t>(rem_ns / 1'000'000'000LL),
          static_cast<suseconds_t>((rem_ns % 1'000'000'000LL + 999LL) / 1'000LL),
      };
      if (rem_tv.tv_usec >= 1'000'000) {
        rem_tv.tv_sec += 1;
        rem_tv.tv_usec -= 1'000'000;
      }
      setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &rem_tv, sizeof rem_tv);
      tv_modified = true;
      return true;
    };
    uint8_t* ack_bytes = reinterpret_cast<uint8_t*>(&ack);
    while (got < sizeof ack) {
      ssize_t r = recv(socket, ack_bytes + got, sizeof ack - got, 0);
      if (r < 0 && errno == EINTR) {
        if (!update_timeout()) break;
        continue;
      }
      if (r <= 0) break;
      got += static_cast<size_t>(r);
      if (got < sizeof ack && !update_timeout()) break;
    }
    if (tv_modified) setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, &orig_tv, sizeof orig_tv);
  }
  bool done = total_sent == sizeof wire && got == sizeof ack && ack == __builtin_bswap32(1u);
  if (!done) {
    uint8_t token;
    ssize_t n;
    do {
      n = read(fence.reader, &token, 1);
    } while (n < 0 && errno == EINTR);
    if (n != 1) {
      // The worker has started copying. A socket timeout or an interrupted
      // poll is not evidence that its independent memory writes stopped.
      fence.drop_reader();
      pollfd writer{fence.writer, 0, 0};
      while (poll(&writer, 1, -1) < 0 && errno == EINTR) {}
    }
  }
  return done ? Transfer::Complete : Transfer::Failed;
}

}  // namespace idroid::avc
