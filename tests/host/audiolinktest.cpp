// SPDX-License-Identifier: GPL-3.0-or-later
// The retiring speaker listener can still own the port when audiomxd opens
// its replacement. Use real record and loopback sockets, no guest or audio device.
// Build with kernel/hostlink.cpp and -ffunction-sections -fdata-sections -Wl,--gc-sections.
#include <arpa/inet.h>
#include <poll.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../../kernel/hostlink.h"

namespace idroid {
namespace identity { bool mac() { return false; } }
void logf(const char*, ...) {}

// Join each link thread in the test instead of detaching it.
pthread_t link_thread;
pthread_t volume_thread;
bool capture_volume_thread = false;
int create_host_thread(pthread_t* t, const pthread_attr_t*, void* (*fn)(void*), void* arg) {
  int err = pthread_create(t, nullptr, fn, arg);
  if (!err) {
    if (capture_volume_thread) volume_thread = *t;
    else link_thread = *t;
  }
  return err;
}
}  // namespace idroid

namespace {
// Deterministic fault injection for volume_main()'s send() calls (works under -static).
std::atomic<bool> g_inject_volume_send{false};
std::atomic<int> g_inject_step{0};
std::atomic<int> g_inject_hits{0};
std::atomic<int> g_inbound_fd{-1};
std::atomic<int> g_inject_inbound_mode{0};  // 0: off, 1: one EINTR, 2: EAGAIN
std::atomic<int> g_inject_inbound_hits{0};
}  // namespace

extern "C" ssize_t send(int fd, const void* buf, size_t len, int flags) {
  const int saved_errno = errno;
  int inbound_mode = g_inject_inbound_mode.load(std::memory_order_acquire);
  if (inbound_mode != 0 && buf != nullptr && len > 0) {
    int sock_type = -1;
    socklen_t sock_type_len = sizeof sock_type;
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &sock_type, &sock_type_len) == 0 &&
        sock_type == SOCK_SEQPACKET && fd != g_inbound_fd.load(std::memory_order_acquire)) {
      if (inbound_mode == 1) {
        if (g_inject_inbound_hits.fetch_add(1, std::memory_order_acq_rel) == 0) {
          errno = EINTR;
          return -1;
        }
      } else if (inbound_mode == 2) {
        g_inject_inbound_hits.fetch_add(1, std::memory_order_acq_rel);
        errno = EAGAIN;
        return -1;
      }
    }
  }
  errno = saved_errno;
  if (g_inject_volume_send.load(std::memory_order_acquire) && buf != nullptr && len > 0) {
    int step = g_inject_step.fetch_add(1, std::memory_order_acq_rel);
    if (step == 0) {
      g_inject_hits.fetch_add(1, std::memory_order_acq_rel);
      errno = EINTR;
      return -1;
    }
    if (step == 1 && len > 3) {
      g_inject_hits.fetch_add(1, std::memory_order_acq_rel);
      return syscall(SYS_sendto, fd, buf, static_cast<size_t>(3), flags, nullptr, 0);
    }
    if (step == 2) {
      g_inject_hits.fetch_add(1, std::memory_order_acq_rel);
      errno = EAGAIN;
      return -1;
    }
    if (step == 3) {
      g_inject_hits.fetch_add(1, std::memory_order_acq_rel);
      errno = EINTR;
      return -1;
    }
    if (step == 4 && len > 2) {
      g_inject_hits.fetch_add(1, std::memory_order_acq_rel);
      return syscall(SYS_sendto, fd, buf, static_cast<size_t>(2), flags, nullptr, 0);
    }
  }
  return syscall(SYS_sendto, fd, buf, len, flags, nullptr, 0);
}

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL: %s\n", what);
    exit(1);
  }
}

static constexpr uint32_t format[] = {0x55414449, 48000, 2, 16};

static int open_speaker() {
  int speaker = idroid::hostlink::audio_open(true);
  check(speaker >= 0 && write(speaker, format, sizeof format) == sizeof format, "speaker format");
  // Wait until the server has consumed the format, hence tried its first bind.
  int queued;
  do {
    check(ioctl(speaker, TIOCOUTQ, &queued) == 0, "speaker queue");
    if (queued) usleep(1000);
  } while (queued);
  return speaker;
}

static void close_speaker(int speaker) {
  close(speaker);
  check(pthread_join(idroid::link_thread, nullptr) == 0, "speaker shutdown");
}

static void check_format(int client) {
  uint32_t header[4];
  check(recv(client, header, sizeof header, MSG_WAITALL) == sizeof header && !memcmp(header, format, sizeof format),
        "format on connect");
}

static void check_record(int speaker, int client, uint32_t tag) {
  uint32_t samples[1024] = {tag}, received[1024];
  check(write(speaker, samples, sizeof samples) == sizeof samples, "guest write");
  check(recv(client, received, sizeof received, MSG_WAITALL) == sizeof received &&
            !memcmp(received, samples, sizeof samples), "PCM");
}

// The app's private connection must stay usable across TCP retries.
static void check_private_connection() {
  using namespace idroid::hostlink;
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  std::string dir = tmp;
  dir += "/audiolink-XXXXXX";
  check(mkdtemp(dir.data()) != nullptr, "private directory");
  const std::string path = dir + "/audio.sock";
  sockaddr_un un{};
  un.sun_family = AF_UNIX;
  check(path.size() < sizeof un.sun_path, "private socket path");
  strcpy(un.sun_path, path.c_str());
  // Android can allow shell to create files here but deny pathname sockets.
  // Probe independently so a failure in the actual listener still fails the test.
  int probe = socket(AF_UNIX, SOCK_STREAM, 0);
  check(probe >= 0, "private probe socket");
  if (bind(probe, reinterpret_cast<sockaddr*>(&un), sizeof un) != 0) {
    check(errno == EACCES || errno == EPERM, "private probe bind");
    close(probe);
    check(rmdir(dir.c_str()) == 0, "probe cleanup");
    puts("skip private audio: pathname sockets denied in test directory");
    return;
  }
  close(probe);
  check(unlink(path.c_str()) == 0, "remove probe socket");
  g_audio_socket = path.c_str();
  int speaker = open_speaker();
  int local = socket(AF_UNIX, SOCK_STREAM, 0);
  check(local >= 0 && connect(local, reinterpret_cast<sockaddr*>(&un), sizeof un) == 0, "private connect");
  check_format(local);
  check_record(speaker, local, 1);
  usleep(600000);  // Keep the old port occupied through one more attempt.
  check_record(speaker, local, 2);
  close(local);
  close_speaker(speaker);
  g_audio_socket = nullptr;
  check(unlink(path.c_str()) == 0 && unlink((path + ".lock").c_str()) == 0 && rmdir(dir.c_str()) == 0, "cleanup");

  puts("private audio across TCP retries: ok");
}

// Verify volume_main preserves 8-byte 'IDVL'/'IDVR' framing across reconnects and bursts.
static void check_volume_link() {
  using namespace idroid::hostlink;
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  std::string dir = tmp;
  dir += "/volumelink-XXXXXX";
  check(mkdtemp(dir.data()) != nullptr, "volume directory");
  const std::string path = dir + "/volume.sock";
  sockaddr_un un{};
  un.sun_family = AF_UNIX;
  check(path.size() < sizeof un.sun_path, "volume socket path");
  strcpy(un.sun_path, path.c_str());

  int probe = socket(AF_UNIX, SOCK_STREAM, 0);
  check(probe >= 0, "volume probe socket");
  if (bind(probe, reinterpret_cast<sockaddr*>(&un), sizeof un) != 0) {
    check(errno == EACCES || errno == EPERM, "volume probe bind");
    close(probe);
    check(rmdir(dir.c_str()) == 0, "volume probe cleanup");
    puts("skip volume link: pathname sockets denied in test directory");
    return;
  }
  close(probe);
  check(unlink(path.c_str()) == 0, "remove volume probe socket");

  g_port = 0;
  g_audio_socket = nullptr;
  g_volume_socket = path.c_str();
  int speaker = open_speaker();
  idroid::capture_volume_thread = true;
  int volume = volume_open(true);
  idroid::capture_volume_thread = false;
  check(volume >= 0, "volume_open");

  auto connect_client = [&]() {
    int fd = -1;
    for (int i = 0; i < 150; ++i) {
      fd = socket(AF_UNIX, SOCK_STREAM, 0);
      check(fd >= 0, "volume client socket");
      if (connect(fd, reinterpret_cast<sockaddr*>(&un), sizeof un) == 0) return fd;
      check(errno == ENOENT || errno == ECONNREFUSED, "volume connect");
      close(fd);
      usleep(10000);
    }
    check(false, "volume listener did not start");
    return -1;
  };
  auto send_rec = [&](uint32_t magic, float level) {
    uint8_t rec[8];
    memcpy(rec, &magic, 4);
    memcpy(rec + 4, &level, 4);
    check(write(volume, rec, sizeof rec) == sizeof rec, "guest volume write");
  };
  auto recv_rec = [&](int fd, uint32_t* magic, float* level) {
    uint8_t rec[8];
    check(recv(fd, rec, sizeof rec, MSG_WAITALL) == sizeof rec, "client volume recv");
    memcpy(magic, rec, 4);
    memcpy(level, rec + 4, 4);
  };

  // Synchronize the initial volume update by observing it live on a probe client before
  // verifying replay framing on a subsequent connection (no sleep-based race).
  int c0 = connect_client();
  send_rec(kVolumeMagic, 0.25f);
  uint32_t m = 0;
  float v = -1.f;
  recv_rec(c0, &m, &v);
  check(m == kVolumeMagic && v == 0.25f, "initial live record before replay");
  close(c0);

  int c1 = connect_client();
  recv_rec(c1, &m, &v);
  check(m == kVolumeReplayMagic && v == 0.25f, "volume replay record");

  // Exercise EINTR, short writes, and EAGAIN across one 8-byte outbound record; the client
  // must still receive the complete, aligned record followed by the next live record.
  g_inject_step.store(0, std::memory_order_release);
  g_inject_hits.store(0, std::memory_order_release);
  g_inject_volume_send.store(true, std::memory_order_release);
  send_rec(kVolumeMagic, 0.50f);
  recv_rec(c1, &m, &v);
  g_inject_volume_send.store(false, std::memory_order_release);
  check(g_inject_hits.load(std::memory_order_acquire) == 5, "fault injection steps exercised");
  check(m == kVolumeMagic && v == 0.50f, "volume live record across EINTR/short-write/EAGAIN");

  send_rec(kVolumeMagic, 0.75f);
  recv_rec(c1, &m, &v);
  check(m == kVolumeMagic && v == 0.75f, "aligned record after fragmented send");

  // Reconnect with a fresh client; the previous update must replay cleanly.
  close(c1);
  int c2 = connect_client();
  recv_rec(c2, &m, &v);
  check(m == kVolumeReplayMagic && v == 0.75f, "volume replay after reconnect");

  // Inbound client -> guest updates (volume fd is O_NONBLOCK, so wait with poll()):
  // an EAGAIN drop must leave replay at the last delivered level, and a single EINTR
  // must retry and deliver the update to both the guest and subsequent replays.
  g_inbound_fd.store(volume, std::memory_order_release);
  auto send_client_rec = [&](int fd, uint32_t magic, float level) {
    uint8_t rec[8];
    memcpy(rec, &magic, 4);
    memcpy(rec + 4, &level, 4);
    check(syscall(SYS_sendto, fd, rec, sizeof rec, MSG_NOSIGNAL, nullptr, 0) ==
              static_cast<long>(sizeof rec),
          "client volume send");
  };
  auto recv_guest_rec = [&](uint32_t* magic, float* level, int timeout_ms) {
    pollfd pfd{volume, POLLIN, 0};
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr <= 0) return false;
    uint8_t rec[8];
    ssize_t gn = recv(volume, rec, sizeof rec, 0);
    if (gn != static_cast<ssize_t>(sizeof rec)) return false;
    memcpy(magic, rec, 4);
    memcpy(level, rec + 4, 4);
    return true;
  };

  g_inject_inbound_hits.store(0, std::memory_order_release);
  g_inject_inbound_mode.store(2, std::memory_order_release);
  send_client_rec(c2, kVolumeMagic, 0.15f);
  for (int i = 0; i < 200 && g_inject_inbound_hits.load(std::memory_order_acquire) == 0; ++i) {
    usleep(5000);
  }
  check(g_inject_inbound_hits.load(std::memory_order_acquire) == 1,
        "inbound EAGAIN fault injected");
  g_inject_inbound_mode.store(0, std::memory_order_release);
  check(!recv_guest_rec(&m, &v, 50), "dropped inbound update must not reach guest");
  close(c2);

  int c3 = connect_client();
  recv_rec(c3, &m, &v);
  check(m == kVolumeReplayMagic && v == 0.75f,
        "volume replay must stay at last delivered level after inbound EAGAIN");

  g_inject_inbound_hits.store(0, std::memory_order_release);
  g_inject_inbound_mode.store(1, std::memory_order_release);
  send_client_rec(c3, kVolumeMagic, 0.35f);
  check(recv_guest_rec(&m, &v, 1000), "guest received retried inbound volume");
  g_inject_inbound_mode.store(0, std::memory_order_release);
  check(g_inject_inbound_hits.load(std::memory_order_acquire) == 2,
        "inbound send retried after EINTR");
  check(m == kVolumeMagic && v == 0.35f, "guest inbound volume payload");
  close(c3);

  int c4 = connect_client();
  recv_rec(c4, &m, &v);
  check(m == kVolumeReplayMagic && v == 0.35f, "volume replay after retried inbound update");
  close(c4);

  close(volume);
  check(pthread_join(idroid::volume_thread, nullptr) == 0, "volume shutdown");
  close_speaker(speaker);
  g_volume_socket = nullptr;
  unlink(path.c_str());
  unlink((path + ".lock").c_str());
  check(rmdir(dir.c_str()) == 0, "volume cleanup");
  puts("volume link replay and framing: ok");
}

int main() {
  using namespace idroid::hostlink;
  alarm(8);
  unsetenv("IDROID_PANEL_BIND");
  check_volume_link();
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  auto* addr = reinterpret_cast<sockaddr*>(&sa);
  socklen_t len = sizeof sa;
  int old = socket(AF_INET, SOCK_STREAM, 0);
  check(old >= 0 && bind(old, addr, len) == 0 && listen(old, 1) == 0 && getsockname(old, addr, &len) == 0,
        "old listener");
  g_port = 0;
  close_speaker(open_speaker());
  g_port = ntohs(sa.sin_port) - 1;
  close_speaker(open_speaker());  // EOF during a pending retry must still end the link.
  check_private_connection();

  int speaker = open_speaker();
  close(old);

  for (int round = 0; round < 2; ++round) {
    int client = -1;
    for (int i = 0; i < 150; ++i) {
      client = socket(AF_INET, SOCK_STREAM, 0);
      check(client >= 0, "client socket");
      if (connect(client, addr, len) == 0) break;
      check(errno == ECONNREFUSED, "connect");
      close(client);
      client = -1;
      usleep(10000);
    }
    check(client >= 0, "speaker did not recover after the old listener closed");
    check_format(client);
    check_record(speaker, client, round + 3);
    close(client);
  }
  close_speaker(speaker);
  puts("speaker handoff and reconnect: ok");
}
