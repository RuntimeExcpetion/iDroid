// SPDX-License-Identifier: GPL-3.0-or-later
//
// The keyboards of a capture session count as one (app/jni/keygrab.c): a key is down in the
// guest from its first press on any of them until none holds it. Pipes stand in for evdev nodes.
#define _GNU_SOURCE  // pipe2
#define main keygrab_main
#include "../../app/jni/keygrab.c"
#undef main
#include <assert.h>

static int out;  // what the helper prints

static int plug(int slot) {
  int p[2];
  assert(pipe2(p, O_NONBLOCK | O_CLOEXEC) == 0);
  devices[slot] = (struct device){.fd = p[0], .grabbed = 1, .tag = 7, .since = 1};
  return p[1];
}

static void key(int slot, int to, int code, int value) {
  struct input_event e = {.type = EV_KEY, .code = (unsigned short)code, .value = value};
  e.input_event_sec = 1;
  assert(write(to, &e, sizeof e) == sizeof e);
  readable(&devices[slot]);
}

static void expect(const char *want) {
  char got[256];
  fflush(stdout);
  ssize_t n = read(out, got, sizeof got - 1);
  got[n > 0 ? n : 0] = 0;
  if (strcmp(got, want) == 0) return;
  fprintf(stderr, "keygrabtest: got \"%s\", want \"%s\"\n", got, want);
  exit(1);
}

int main(void) {
  assert(keyboard_bus((struct input_id){.bustype = BUS_USB}));
  assert(keyboard_bus((struct input_id){.bustype = BUS_VIRTUAL, .vendor = 0x15d9, .product = 0x00a3}));
  assert(!keyboard_bus((struct input_id){.bustype = BUS_VIRTUAL, .vendor = 0x15d9, .product = 0x00a4}));
  assert(!keyboard_bus((struct input_id){.bustype = BUS_VIRTUAL, .vendor = 0x0001, .product = 0x00a3}));
  assert(!keyboard_bus((struct input_id){.bustype = BUS_VIRTUAL}));

  int p[2];
  assert(pipe2(p, O_NONBLOCK) == 0 && dup2(p[1], 1) == 1);
  out = p[0];
  for (int i = 0; i < MAX_DEVICES; ++i) devices[i].fd = -1;
  int a = plug(0), b = plug(1);

  key(0, a, KEY_LEFTCTRL, 1);
  expect("k 7 29 1\n");
  key(1, b, KEY_LEFTCTRL, 1);
  key(0, a, KEY_LEFTCTRL, 0);
  expect("");  // still held on the other
  key(1, b, KEY_C, 1);
  expect("k 7 46 1\n");
  key(0, a, KEY_LEFTCTRL, 1);
  drop(&devices[1]);  // unplugged: only what it alone held is up
  expect("k 7 46 0\n");
  key(0, a, KEY_LEFTCTRL, 0);
  expect("k 7 29 0\n");

  b = plug(1);
  key(0, a, KEY_LEFTSHIFT, 1);
  key(1, b, KEY_LEFTSHIFT, 1);
  expect("k 7 42 1\n");
  session = 0;  // the session ends: one release, whatever the number of keyboards
  apply_grabs();
  expect("k 7 42 0\nn 0\n");
  fprintf(stderr, "keygrabtest: ok\n");
  return 0;
}
