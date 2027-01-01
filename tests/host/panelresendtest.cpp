// SPDX-License-Identifier: GPL-3.0-or-later
// The panel link sends no picture twice in a row. A client that does not take the pictures the
// GPU's host shows (IDNP) lets go of the link's last one while those are on the screen, so the
// link's next one must come although it is the same: a paused video put together by the CPU,
// before and after Control Center was drawn over it by the GPU.
// Build with kernel/hostlink.cpp and -ffunction-sections -fdata-sections -Wl,--gc-sections.
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../../kernel/hostlink.h"

namespace idroid {
namespace identity { bool mac() { return false; } }
void logf(const char*, ...) {}
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(t, attr, fn, arg);
}
namespace proc {
void set_panel_visible(bool) {}
void notify_panel_resume(int) {}
}  // namespace proc
}  // namespace idroid

using namespace idroid::hostlink;

static void check(bool ok, const char* what) {
  if (!ok) {
    fprintf(stderr, "FAIL: %s\n", what);
    exit(1);
  }
}

static constexpr uint32_t kFrame = 0x42464449, kPower = 0x57504449, kNoPictures = 0x504e4449;
static uint8_t pixels[4 * 4 * 4];

static bool lock_picture(Picture* out) {
  *out = {pixels, 4, 4, 16, false};
  return true;
}
static void unlock_picture() {}

// Android can let the shell make files in a directory but no pathname sockets. Tried apart from the
// panel link, whose own failure to listen still fails the test.
static bool can_bind(const std::string& path) {
  sockaddr_un at{};
  at.sun_family = AF_UNIX;
  check(path.size() < sizeof at.sun_path, "socket path length");
  strcpy(at.sun_path, path.c_str());
  const int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  check(probe >= 0, "probe socket");
  const bool bound = bind(probe, reinterpret_cast<sockaddr*>(&at), sizeof at) == 0;
  check(bound || errno == EACCES || errno == EPERM, "probe bind");
  close(probe);
  check(!bound || unlink(path.c_str()) == 0, "remove probe socket");
  return bound;
}

static int connect_client(const char* path, bool pictures_of_host) {
  sockaddr_un at{};
  at.sun_family = AF_UNIX;
  snprintf(at.sun_path, sizeof at.sun_path, "%s", path);
  for (int tries = 0; tries < 200; ++tries) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (connect(fd, reinterpret_cast<sockaddr*>(&at), sizeof at) == 0) {
      const uint32_t record[5] = {kNoPictures, pictures_of_host ? 0u : 1u, 0, 0, 0};
      check(write(fd, record, sizeof record) == sizeof record, "opt out");
      return fd;
    }
    close(fd);
    usleep(10000);
  }
  check(false, "connect");
  return -1;
}

// Whether a frame comes within `ms`; other records are passed over.
static bool frame_within(int fd, int ms) {
  for (;;) {
    pollfd p{fd, POLLIN, 0};
    if (poll(&p, 1, ms) <= 0) return false;
    uint32_t header[4];
    check(recv(fd, header, sizeof header, MSG_WAITALL) == sizeof header, "header");
    if (header[0] != kFrame) {
      check(header[0] == kPower, "a record the test does not expect");
      continue;
    }
    uint8_t got[sizeof pixels];
    check(header[1] == 4 && header[2] == 4, "size");
    check(recv(fd, got, sizeof got, MSG_WAITALL) == sizeof got, "pixels");
    return true;
  }
}

int main() {
  const char* tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  std::string dir = std::string(tmp) + "/panelresend-XXXXXX";
  check(mkdtemp(dir.data()) != nullptr, "private directory");
  const std::string path = dir + "/panel.sock";
  if (!can_bind(path)) {
    check(rmdir(dir.c_str()) == 0, "probe cleanup");
    puts("panelresendtest: skipped, pathname sockets denied in the test directory");
    return 0;
  }
  g_port = 0;
  g_panel_socket = path.c_str();
  memset(pixels, 0x40, sizeof pixels);
  set_scanout(lock_picture, unlock_picture);
  changed();
  const int app = connect_client(path.c_str(), false), tool = connect_client(path.c_str(), true);
  check(frame_within(app, 3000) && frame_within(tool, 3000), "the picture on connecting");
  usleep(100000);  // the opt-out is taken

  changed();
  check(!frame_within(app, 300) && !frame_within(tool, 300), "the same picture again is not sent");

  // Pictures of the host's come between, whether or not the link woke for them meanwhile.
  for (int pause_us : {100000, 0}) {
    changed(true);
    usleep(pause_us);
    changed();
    check(frame_within(app, 3000), "the same picture after the host's is sent to a client without those");
    check(!frame_within(tool, 300), "and not to one that took them");
  }
  changed();
  check(!frame_within(app, 300), "once");

  pixels[0] = 1;
  changed();
  check(frame_within(app, 3000) && frame_within(tool, 3000), "a new picture");
  check(unlink(path.c_str()) == 0 && unlink((path + ".lock").c_str()) == 0 && rmdir(dir.c_str()) == 0, "cleanup");
  puts("panelresendtest: ok");
  return 0;
}
