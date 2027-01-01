// SPDX-License-Identifier: GPL-3.0-or-later
// On macOS: clang tests/host/CameraEncoderTest.m -framework Foundation -framework CoreMedia
//   -framework CoreVideo -framework VideoToolbox -o /tmp/camera-encoder && /tmp/camera-encoder
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

static int fake_peer = -1;
static int fake_open_fd = -1;

static int test_open(const char *path, int flags, ...) {
  (void)path;
  (void)flags;
  int fd = fake_open_fd;
  fake_open_fd = -1;
  return fd;
}

#define open test_open
#import "../../guest/camera/encoder.m"
#undef open

static struct Encoder g_enc;
static OSStatus g_set_attrs_status = 0;

void *CMBaseObjectGetDerivedStorage(CFTypeRef obj) {
  (void)obj;
  return &g_enc;
}
int CMDerivedObjectCreate(CFAllocatorRef alloc, const void *table, const void *cls, CFTypeRef *out) {
  (void)alloc;
  (void)table;
  (void)cls;
  *out = CFRetain(CFSTR("test-encoder"));
  return 0;
}

static OSStatus mock_set_attrs(void *session, CFDictionaryRef attrs) {
  (void)session;
  (void)attrs;
  return g_set_attrs_status;
}

static bool peer_closed(int fd) {
  struct pollfd p = {fd, POLLIN | POLLHUP | POLLERR, 0};
  int rc = poll(&p, 1, 50);
  if (rc <= 0) return false;
  char buf[1];
  ssize_t n = recv(fd, buf, 1, MSG_DONTWAIT);
  return n == 0 || (p.revents & POLLHUP);
}

static void reset_enc(bool screen) {
  memset(&g_enc, 0, sizeof(g_enc));
  g_enc.socket = -1;
  g_enc.screen = screen;
  g_enc.rate = 60;
  g_enc.bitrate = 10 * 1000 * 1000;
  atomic_init(&g_enc.failure, 0);
  atomic_init(&g_enc.newBitrate, 0);
  g_set_attrs_status = 0;
}

static void test_screen_ready_eof_closes_socket(void) {
  int fds[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
  reset_enc(true);
  fake_open_fd = fds[0];
  fake_peer = fds[1];
  // Keep the peer open so peer_closed() can observe the client closing: write 2 bytes then EOF.
  uint8_t partial[2] = {0, 1};
  assert(send(fake_peer, partial, sizeof(partial), 0) == 2);
  assert(shutdown(fake_peer, SHUT_WR) == 0);

  int rc = start(CFSTR("enc"), NULL, (CMVideoDimensions){1280, 720});
  assert(rc == kVTVideoEncoderNotAvailableNowErr);
  assert(g_enc.socket == -1);
  assert(peer_closed(fake_peer));
  close(fake_peer);
  printf("ok screen ready EOF closes socket\n");
}

static void test_camera_configure_fail_closes_socket(void) {
  int fds[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
  reset_enc(false);
  fake_open_fd = fds[0];
  fake_peer = fds[1];
  // Respond with invalid zero SPS/PPS lengths so configure() fails.
  uint32_t bad[2] = {0, 0};
  assert(send(fake_peer, bad, sizeof(bad), 0) == sizeof(bad));

  int rc = start(CFSTR("enc"), NULL, (CMVideoDimensions){640, 480});
  assert(rc == kVTVideoEncoderNotAvailableNowErr);
  assert(g_enc.socket == -1);
  assert(peer_closed(fake_peer));
  close(fake_peer);
  printf("ok camera configure failure closes socket\n");
}

static void test_set_attributes_fail_closes_socket(void) {
  int fds[2];
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
  reset_enc(true);
  fake_open_fd = fds[0];
  fake_peer = fds[1];
  uint32_t ready = htonl(1);
  assert(send(fake_peer, &ready, sizeof(ready), 0) == sizeof(ready));
  g_set_attrs_status = kVTParameterErr;

  int rc = start(CFSTR("enc"), NULL, (CMVideoDimensions){1280, 720});
  assert(rc == kVTParameterErr);
  assert(g_enc.socket == -1);
  assert(peer_closed(fake_peer));
  finalize(CFSTR("enc"));
  close(fake_peer);
  printf("ok setAttributes failure closes socket\n");
}

static void test_open_fail_keeps_invalid_socket(void) {
  reset_enc(true);
  fake_open_fd = -1;
  int rc = start(CFSTR("enc"), NULL, (CMVideoDimensions){1280, 720});
  assert(rc == kVTVideoEncoderNotAvailableNowErr);
  assert(g_enc.socket == -1);
  // stdin (fd 0) must still be valid if open() failed.
  assert(fcntl(0, F_GETFD) != -1 || errno != EBADF);
  printf("ok open failure keeps socket -1\n");
}

int main(void) {
  setAttributes = mock_set_attrs;
  test_open_fail_keeps_invalid_socket();
  test_screen_ready_eof_closes_socket();
  test_camera_configure_fail_closes_socket();
  test_set_attributes_fail_closes_socket();
  printf("ALL PASSED\n");
  return 0;
}
