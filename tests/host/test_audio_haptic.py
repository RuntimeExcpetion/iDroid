# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the haptic descriptor's lifetime rules out of the audio HAL, on this machine."""
from pathlib import Path
import subprocess
import tempfile
import unittest

SOURCE = (Path(__file__).resolve().parents[2] / "guest/audio/idroid_audio.c").read_text()


def body(name):
    start = SOURCE.index("static void %s(" % name)
    depth = 0
    for i in range(SOURCE.index("{", start), len(SOURCE)):
        if SOURCE[i] == "{":
            depth += 1
        elif SOURCE[i] == "}":
            depth -= 1
            if depth == 0:
                return SOURCE[start:i + 1]
    raise AssertionError(name)


def writer():
    """The statements the real-time cycle runs to write a haptic record, as they stand in the file."""
    start = SOURCE.index("atomic_fetch_add(&gHapticWriters, 1);")
    end = SOURCE.index("atomic_fetch_sub(&gHapticWriters, 1);") + len("atomic_fetch_sub(&gHapticWriters, 1);")
    return SOURCE[start:end]


HARNESS = r"""
#define _GNU_SOURCE
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <sys/types.h>
#include <unistd.h>

static atomic_int gHaptic = -1;
static atomic_bool gHapticGone = true;
static atomic_int gHapticWriters = 0;
static int gHapticRetired[4];
static int gHapticRetiredCount;

static void (*retire_hook)(void);  // the HAL's own retire, set in main once it is defined
static int opened, closed_count, closed_fds[16], next_fd = 100;
static int written_fds[16], written_count, write_saw_writers = -1, retire_in_write;
static int fake_open(const char *path, int flags, ...) { (void)path; (void)flags; ++opened; return next_fd++; }
static int fake_close(int fd) { closed_fds[closed_count++] = fd; return 0; }
static ssize_t fake_write(int fd, const void *buf, size_t n) {
  (void)buf;
  written_fds[written_count++] = fd;              // which descriptor the cycle actually loaded
  write_saw_writers = atomic_load(&gHapticWriters);  // and whether it counted itself in first
  if (retire_in_write) { retire_in_write = 0; retire_hook(); }
  return (ssize_t)n;
}
#define open fake_open
#define close fake_close
#define write fake_write

static char mainBuffer[64];
static unsigned frames = 4;
typedef struct { int mBytesPerFrame; } ASBD;
static const ASBD kActuatorFormat = { 4 };

FUNCTIONS

static void cycle(void) {
CYCLE
}

int main(void) {
  retire_hook = haptic_retire;
  // 1. A write in flight keeps the descriptor it loaded open, and it is closed once that write ends.
  atomic_store(&gHaptic, 7);
  atomic_fetch_add(&gHapticWriters, 1);
  atomic_store(&gHaptic, -1);
  gHapticRetired[gHapticRetiredCount++] = 7;
  haptic_retire();
  assert(closed_count == 0);
  atomic_fetch_sub(&gHapticWriters, 1);
  haptic_retire();
  assert(closed_count == 1 && closed_fds[0] == 7);

  // 2. A full list with a write in flight neither replaces the published descriptor nor closes one.
  atomic_store(&gHaptic, 8);
  atomic_fetch_add(&gHapticWriters, 1);
  gHapticRetiredCount = 0;
  for (int i = 0; i < 4; ++i) gHapticRetired[gHapticRetiredCount++] = 50 + i;
  int before = opened;
  haptic_open();
  assert(opened == before);
  assert(atomic_load(&gHaptic) == 8);
  assert(closed_count == 1);
  atomic_fetch_sub(&gHapticWriters, 1);
  haptic_retire();
  assert(closed_count == 5);
  // 3. The same restart once the writer has left: the withdrawn descriptor is closed there and then.
  haptic_open();
  assert(opened == before + 1);
  assert(atomic_load(&gHaptic) == next_fd - 1);
  assert(closed_count == 6 && closed_fds[5] == 8);
  assert(gHapticRetiredCount == 0);

  // 4. An ordinary restart, with no writer at all, closes the old descriptor immediately.
  atomic_store(&gHaptic, 31);
  gHapticRetiredCount = 0;
  int restarted = closed_count;
  haptic_open();
  assert(closed_count == restarted + 1 && closed_fds[restarted] == 31);
  assert(atomic_load(&gHaptic) == next_fd - 1);

  // 5. The cycle writes the descriptor it loaded, counted in before the load.
  atomic_store(&gHaptic, -1);
  atomic_store(&gHapticGone, true);
  written_count = 0;
  cycle();
  assert(written_count == 0);
  assert(atomic_load(&gHapticWriters) == 0);
  atomic_store(&gHaptic, 21);
  cycle();
  assert(written_count == 1 && written_fds[0] == 21);
  assert(write_saw_writers == 1);
  assert(atomic_load(&gHapticWriters) == 0);

  // 6. A retirement that runs inside that write leaves the descriptor alone until the write ends.
  atomic_store(&gHaptic, 41);
  gHapticRetiredCount = 0;
  int during = closed_count;
  atomic_store(&gHaptic, 42);
  gHapticRetired[gHapticRetiredCount++] = 41;
  written_count = 0;
  retire_in_write = 1;
  cycle();
  assert(written_count == 1 && written_fds[0] == 42);
  assert(closed_count == during);  // the writer is counted, so the retire inside it does nothing
  haptic_retire();
  assert(closed_count == during + 1 && closed_fds[during] == 41);
  return 0;
}
"""


class HapticDescriptorTest(unittest.TestCase):
    def test_descriptor_lifetime(self):
        source = HARNESS.replace("FUNCTIONS", body("haptic_retire") + "\n" + body("haptic_open"))
        source = source.replace("CYCLE", writer())  # the cycle is the file's own statements, compiled
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "haptic.c"
            path.write_text(source)
            subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", "-o", str(Path(folder) / "haptic"), str(path)],
                           check=True)
            subprocess.run([str(Path(folder) / "haptic")], check=True, timeout=5)


if __name__ == "__main__":
    unittest.main()
