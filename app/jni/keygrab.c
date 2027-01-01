// SPDX-License-Identifier: GPL-3.0-or-later

// libidroidkeygrab.so: a program named as a library (so that the package unpacks it), run
// through Shizuku as the shell user or through su (app/src/.../KeyboardCapture.java).
//
// Android's window manager acts on some keys before any app sees them: Meta and its chords,
// Alt+Tab, Ctrl+Space and the like. The only way to hand all of a keyboard to the guest is
// below Android's input reader: take the keyboard's evdev node for ourselves (EVIOCGRAB)
// while the app is in front, so that no other reader, Android included, gets its events.
//
// The keyboards are taken for capture sessions, which the app numbers. stdin, one line a
// command, each carried out before the next is read and before any keyboard event:
//   "g N"  start session N (N > 0) and take the keyboards;
//   "r"    end the session and give the keyboards back.
// End of input (the app is gone) gives them back too, as closing a grabbed node does.
// stdout, one line each:
//   "n COUNT"         the keyboards held, at start and after a change;
//   "s N"             session N has started: what follows tagged N belongs to it;
//   "k N CODE VALUE"  in session N a Linux key code was pressed (1) or released (0): the
//                     keyboards count as one, a key held on two of them being up only once
//                     both have let it go.
// A session's keys are exactly the events its keyboards produced while it held them, by the
// events' own (monotonic) time: what queued before a grab was Android's, and what was queued
// at the release is still the session's.
//
// A keyboard is taken only with no key down on it, before the grab and right after it: Android
// saw the presses of keys held at that moment and would never see their releases.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <time.h>
#include <unistd.h>

#define MAX_DEVICES 16
#define BITS(n) (((n) + 7) / 8)
#define TEST(bits, n) (((bits)[(n) / 8] >> ((n) % 8)) & 1)

struct device {
  int fd;
  char node[32];
  int grabbed;
  int dropped;  // events lost: skip to the next SYN_REPORT, then read the key state
  long tag;     // the session it is or was last held for
  long long since, until;  // held from, until (0: still held), in event time
  unsigned char down[BITS(KEY_CNT)];  // keys reported down in that session
};

static struct device devices[MAX_DEVICES];
static long session;  // the current session, 0 between sessions
static int reported = -1;

static int has_keys(int fd) {
  unsigned char ev[BITS(EV_CNT)] = {0}, keys[BITS(KEY_CNT)] = {0};
  if (ioctl(fd, EVIOCGBIT(0, sizeof ev), ev) < 0 || !TEST(ev, EV_KEY)) return 0;
  // A mouse, touchpad or stylus behind the same node would go with the keyboard.
  if (TEST(ev, EV_REL) || TEST(ev, EV_ABS)) return 0;
  if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) < 0) return 0;
  return TEST(keys, KEY_A) && TEST(keys, KEY_Z) && TEST(keys, KEY_SPACE) && TEST(keys, KEY_ENTER);
}

// The M367FC exposes its detachable keyboard on BUS_VIRTUAL. Only the
// keyboard interface has this product ID. Still require the normal key set.
static int keyboard_bus(struct input_id id) {
  return id.bustype != BUS_VIRTUAL || (id.vendor == 0x15d9 && id.product == 0x00a3);
}

static int is_keyboard(int fd) {
  struct input_id id;
  if (ioctl(fd, EVIOCGID, &id) < 0 || !keyboard_bus(id)) return 0;
  return has_keys(fd);
}

static int any_down(int fd) {
  unsigned char state[BITS(KEY_CNT)] = {0};
  if (ioctl(fd, EVIOCGKEY(sizeof state), state) < 0) return 1;  // cannot tell
  for (size_t i = 0; i < sizeof state; ++i)
    if (state[i]) return 1;
  return 0;
}

static long long now_us(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000LL + t.tv_nsec / 1000;
}

static int owned(const struct device *d, const struct input_event *e) {
  long long t = e->input_event_sec * 1000000LL + e->input_event_usec;
  return d->since && t >= d->since && (!d->until || t < d->until);
}

static void emit(struct device *d, int code, int value) {
  int was = TEST(d->down, code);
  if (was == !!value) return;
  d->down[code / 8] ^= 1 << (code % 8);
  for (int i = 0; i < MAX_DEVICES; ++i)
    if (&devices[i] != d && devices[i].fd >= 0 && TEST(devices[i].down, code)) return;  // held there too
  printf("k %ld %d %d\n", d->tag, code, value);
}

static void release_held(struct device *d) {
  for (int code = 0; code < KEY_CNT; ++code)
    if (TEST(d->down, code)) emit(d, code, 0);
}

static void report(void) {
  int n = 0;
  for (int i = 0; i < MAX_DEVICES; ++i) n += devices[i].fd >= 0 && devices[i].grabbed;
  if (n != reported) printf("n %d\n", n);
  reported = n;
}

static void drop(struct device *d) {
  if (d->since) release_held(d);
  close(d->fd);
  d->fd = -1;
  d->grabbed = 0;
}

// After SYN_DROPPED the kernel's key state is the truth: report what changed.
static void resync(struct device *d) {
  unsigned char state[BITS(KEY_CNT)] = {0};
  if (ioctl(d->fd, EVIOCGKEY(sizeof state), state) < 0) return;
  for (int code = 0; code < KEY_CNT; ++code) emit(d, code, TEST(state, code));
}

// Reads what the keyboard has queued. Only events of the time the session held it are the
// session's; Android owns the others. Repeats are the guest's to make.
static void readable(struct device *d) {
  struct input_event ev[64];
  for (;;) {
    ssize_t n = read(d->fd, ev, sizeof ev);
    if (n < 0) {
      if (errno == ENODEV) drop(d);  // unplugged
      return;
    }
    for (size_t i = 0; i < (size_t)n / sizeof *ev; ++i) {
      if (ev[i].type == EV_SYN && ev[i].code == SYN_DROPPED) {
        d->dropped = 1;
        continue;
      }
      if (d->dropped) {
        if (ev[i].type != EV_SYN || ev[i].code != SYN_REPORT) continue;
        d->dropped = 0;
        if (owned(d, &ev[i])) resync(d);
        continue;
      }
      if (!owned(d, &ev[i]) || ev[i].type != EV_KEY || ev[i].value == 2 || ev[i].code >= KEY_CNT) continue;
      emit(d, ev[i].code, ev[i].value);
    }
  }
}

// Take what the session wants and is free (no key down); give back what it no longer wants.
static void apply_grabs(void) {
  for (int i = 0; i < MAX_DEVICES; ++i) {
    struct device *d = &devices[i];
    if (d->fd < 0) continue;
    if (session && !d->grabbed && !any_down(d->fd)) {
      if (ioctl(d->fd, EVIOCGRAB, 1) != 0) continue;
      long long since = now_us();
      if (any_down(d->fd)) {  // pressed between the check and the grab: Android's, tried again
        ioctl(d->fd, EVIOCGRAB, 0);
        continue;
      }
      d->grabbed = 1;
      d->tag = session;
      d->since = since;
      d->until = 0;
      d->dropped = 0;
      memset(d->down, 0, sizeof d->down);
    } else if (!session && d->grabbed) {
      ioctl(d->fd, EVIOCGRAB, 0);
      d->grabbed = 0;
      d->until = now_us();
      readable(d);  // the ending session's own queued keys
      if (d->fd < 0) continue;
      release_held(d);
      d->since = 0;
    }
  }
  report();
}

static void command(const char *line) {
  if (line[0] == 'g' && line[1] == ' ') {
    long n = strtol(line + 2, NULL, 10);
    if (n <= 0) return;
    if (session) {  // a new session without a release: end the old one first
      session = 0;
      apply_grabs();
    }
    session = n;
    printf("s %ld\n", session);
    apply_grabs();
  } else if (line[0] == 'r') {
    session = 0;
    apply_grabs();
  }
}

static void add(const char *name) {
  if (strncmp(name, "event", 5) != 0) return;
  char node[32];
  snprintf(node, sizeof node, "/dev/input/%s", name);
  for (int i = 0; i < MAX_DEVICES; ++i)
    if (devices[i].fd >= 0 && strcmp(devices[i].node, node) == 0) return;
  int fd = open(node, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) return;  // not ours yet: ueventd sets the owner after creating the node
  int clock = CLOCK_MONOTONIC;  // event times comparable with now_us()
  ioctl(fd, EVIOCSCLOCKID, &clock);
  if (!is_keyboard(fd)) {
    close(fd);
    return;
  }
  for (int i = 0; i < MAX_DEVICES; ++i) {
    if (devices[i].fd >= 0) continue;
    memset(&devices[i], 0, sizeof devices[i]);
    devices[i].fd = fd;
    snprintf(devices[i].node, sizeof devices[i].node, "%s", node);
    return;
  }
  close(fd);
}

static void scan(void) {
  DIR *dir = opendir("/dev/input");
  if (!dir) return;
  for (struct dirent *e; (e = readdir(dir));) add(e->d_name);
  closedir(dir);
}

int main(void) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  for (int i = 0; i < MAX_DEVICES; ++i) devices[i].fd = -1;
  int watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  if (watch >= 0) inotify_add_watch(watch, "/dev/input", IN_CREATE | IN_ATTRIB);
  scan();
  report();
  char line[64];
  size_t len = 0;
  for (;;) {
    struct pollfd p[MAX_DEVICES + 2];
    int map[MAX_DEVICES + 2], n = 0;
    p[n] = (struct pollfd){.fd = 0, .events = POLLIN};
    map[n++] = -1;
    if (watch >= 0) {
      p[n] = (struct pollfd){.fd = watch, .events = POLLIN};
      map[n++] = -2;
    }
    int waiting = 0;  // wanted but held down at the time: try again shortly
    for (int i = 0; i < MAX_DEVICES; ++i) {
      if (devices[i].fd < 0) continue;
      waiting |= session && !devices[i].grabbed;
      p[n] = (struct pollfd){.fd = devices[i].fd, .events = POLLIN};
      map[n++] = i;
    }
    if (poll(p, n, waiting ? 20 : -1) < 0 && errno != EINTR) return 1;
    // Commands first, one at a time: each settles the keyboards before the next is read.
    if (p[0].revents) {
      char buf[256];
      ssize_t r = read(0, buf, sizeof buf);
      if (r <= 0) return 0;  // the app is gone; exiting gives the keyboards back
      for (ssize_t j = 0; j < r; ++j) {
        if (buf[j] != '\n') {
          if (len < sizeof line - 1) line[len++] = buf[j];
          continue;
        }
        line[len] = 0;
        len = 0;
        command(line);
      }
    }
    for (int k = 1; k < n; ++k) {
      if (!p[k].revents) continue;
      if (map[k] == -2) {
        char buf[1024] __attribute__((aligned(__alignof__(struct inotify_event))));
        ssize_t r;
        while ((r = read(watch, buf, sizeof buf)) > 0) {
          for (char *q = buf; q < buf + r;) {
            struct inotify_event *e = (struct inotify_event *)q;
            if (e->len) add(e->name);
            q += sizeof *e + e->len;
          }
        }
      } else if (devices[map[k]].fd < 0) {
        continue;  // dropped while carrying out a command
      } else if (p[k].revents & (POLLERR | POLLHUP | POLLNVAL)) {
        drop(&devices[map[k]]);
      } else {
        readable(&devices[map[k]]);
      }
    }
    apply_grabs();
  }
}
