# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the provider's torch readback logic with delayed Camera2 confirmations."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


PROVIDER = Path(__file__).resolve().parents[2] / "guest/camera/provider.m"


class CameraTorchTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which(os.environ.get("CC", "cc")), "requires a C compiler")
    def test_delayed_confirmation_and_cancellation(self):
        provider = PROVIDER.read_text()
        flags = provider[provider.index("#define TORCH_STATUS_MAGIC"):
                         provider.index("#define CAMERA_CMD_STILL_FLASH_OFF")]
        status = provider[provider.index("struct __attribute__((packed)) TorchStatus"):
                          provider.index("extern const void *FigCaptureDeviceGetClassID")]
        fields = provider[provider.index("  int torchFd;"):
                          provider.index("  uint64_t torchGen;")]
        functions = provider[provider.index("static bool torch_retains_request"):
                             provider.index("static bool torch_status_supports_flash")]
        on_start = provider.index("  state->torchLevel = level;")
        on = provider[on_start:provider.index("  pthread_mutex_unlock", on_start)]
        off_start = provider.index("    state->torchLevel = 0.0f;",
                                   provider.index("static int torch_set_level"))
        off = provider[off_start:provider.index("    pthread_mutex_unlock", off_start)]
        restart_start = provider.index("  if (state->torchFd) torch_drain_locked",
                                       provider.index("static int start_stream"))
        restart = provider[restart_start:provider.index("  if (state->requestedMaxFps", restart_start)]
        source = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#include <string.h>
#include <sys/types.h>
""" + flags + status + "struct StreamState {\n" + fields + r"""
};
static uint64_t now_ns;
static uint64_t torch_now_ns(void) { return now_ns; }
static struct TorchStatus queued;
static bool has_status, disconnected;
static ssize_t fake_read(int fd, void *out, size_t n) {
  (void)fd;
  assert(n == sizeof queued);
  if (disconnected) return 0;
  if (!has_status) { errno = EAGAIN; return -1; }
  memcpy(out, &queued, n);
  has_status = false;
  return n;
}
#define read fake_read
""" + functions + r"""
static void request_on(struct StreamState *state, float level) {
""" + on + r"""
}
static void request_off(struct StreamState *state) {
""" + off + r"""
}
static int sent_on;
static bool torch_send_request(int fd, uint32_t on, float level) {
  (void)fd; (void)level;
  assert(on == TORCH_REQUEST_ON);
  sent_on++;
  return true;
}
static void restart_stream(struct StreamState *state) {
""" + restart + r"""
}
static void status_at(struct StreamState *state, uint64_t ms, uint32_t flags) {
  now_ns = ms * 1000000ULL;
  queued = (struct TorchStatus){TORCH_STATUS_MAGIC,
      flags | TORCH_FLAG_HAS_FLASH | TORCH_FLAG_KNOWN, 5, 1.0f};
  has_status = true;
  torch_drain_locked(state, 1);
}
static void owned_at(struct StreamState *state, uint64_t ms, uint32_t flags) {
  status_at(state, ms, flags | TORCH_FLAG_OWNERSHIP_KNOWN | TORCH_FLAG_REQUEST_OWNED);
}
static void pending(struct StreamState *state) {
  memset(state, 0, sizeof *state);
  now_ns = 0;
  disconnected = false;
  state->torchFd = 2;
  status_at(state, 0, TORCH_FLAG_AVAILABLE | TORCH_FLAG_OWNERSHIP_KNOWN);
  request_on(state, 0.6f);
  owned_at(state, 10, TORCH_FLAG_AVAILABLE);
}
int main(void) {
  struct StreamState state;
  pending(&state);
  owned_at(&state, 600, TORCH_FLAG_AVAILABLE);
  assert(state.torchLevel == 0 && !state.torchConfirmedOn);
  owned_at(&state, 900, TORCH_FLAG_AVAILABLE | TORCH_FLAG_ON);
  assert(state.torchLevel == 0.6f && state.torchConfirmedOn);
  owned_at(&state, 950, TORCH_FLAG_AVAILABLE);
  assert(state.torchLevel == 0 && !state.torchConfirmedOn);
  owned_at(&state, 1000, TORCH_FLAG_AVAILABLE | TORCH_FLAG_ON);
  assert(state.torchLevel == 0); // external ON must not resurrect a completed request

  pending(&state);
  now_ns = 600000000ULL;
  torch_drain_locked(&state, 1); // getter after deadline, with no new status packet
  assert(state.torchLevel == 0 && !state.torchConfirmedOn);
  owned_at(&state, 900, TORCH_FLAG_AVAILABLE | TORCH_FLAG_ON);
  assert(state.torchLevel == 0.6f && state.torchConfirmedOn);

  pending(&state);
  owned_at(&state, 600, 0); // camera reopen temporarily unavailable
  assert(state.torchLevel == 0 && !state.torchConfirmedOn);
  owned_at(&state, 900, TORCH_FLAG_AVAILABLE | TORCH_FLAG_ON);
  assert(state.torchLevel == 0.6f && state.torchConfirmedOn);

  pending(&state);
  owned_at(&state, 600, TORCH_FLAG_AVAILABLE);
  request_off(&state);
  owned_at(&state, 900, TORCH_FLAG_AVAILABLE | TORCH_FLAG_ON);
  assert(state.torchLevel == 0 && !state.torchConfirmedOn);

  pending(&state);
  owned_at(&state, 600, TORCH_FLAG_AVAILABLE);
  disconnected = true;
  torch_drain_locked(&state, 1);
  disconnected = false;
  owned_at(&state, 900, TORCH_FLAG_AVAILABLE | TORCH_FLAG_ON);
  assert(state.torchLevel == 0 && !state.torchConfirmedOn);

  pending(&state);
  queued = (struct TorchStatus){TORCH_STATUS_MAGIC, TORCH_FLAG_KNOWN, 0, 0};
  has_status = true;
  torch_drain_locked(&state, 1);
  owned_at(&state, 900, TORCH_FLAG_AVAILABLE | TORCH_FLAG_ON);
  assert(state.torchLevel == 0 && !state.torchConfirmedOn);

  // Another fd's explicit OFF revokes this pending command even without a physical change.
  pending(&state);
  owned_at(&state, 600, TORCH_FLAG_AVAILABLE);
  status_at(&state, 650, TORCH_FLAG_AVAILABLE | TORCH_FLAG_OWNERSHIP_KNOWN);
  assert(state.torchRequestedLevel == 0 && state.torchLevel == 0);
  status_at(&state, 900, TORCH_FLAG_AVAILABLE | TORCH_FLAG_ON | TORCH_FLAG_OWNERSHIP_KNOWN);
  assert(state.torchLevel == 0);
  sent_on = 0;
  restart_stream(&state);
  assert(sent_on == 0); // restarting cannot reclaim a different fd's torch

  pending(&state);
  owned_at(&state, 600, TORCH_FLAG_AVAILABLE);
  now_ns = 700000000ULL;
  queued = (struct TorchStatus){TORCH_STATUS_MAGIC,
      TORCH_FLAG_AVAILABLE | TORCH_FLAG_HAS_FLASH | TORCH_FLAG_OWNERSHIP_KNOWN, 5, 0};
  has_status = true;
  sent_on = 0;
  restart_stream(&state); // the stream must consume ownership loss even without a property getter
  assert(sent_on == 0 && state.torchRequestedLevel == 0);

  // An older kernel supplies no ownership signal: retain the original 500 ms behavior.
  memset(&state, 0, sizeof state);
  now_ns = 0;
  status_at(&state, 0, TORCH_FLAG_AVAILABLE);
  request_on(&state, 0.6f);
  status_at(&state, 600, TORCH_FLAG_AVAILABLE);
  status_at(&state, 900, TORCH_FLAG_AVAILABLE | TORCH_FLAG_ON);
  assert(state.torchLevel == 0 && state.torchRequestedLevel == 0);

  // A queued snapshot from before ON is not an ownership revocation before acknowledgement.
  memset(&state, 0, sizeof state);
  now_ns = 0;
  status_at(&state, 0, TORCH_FLAG_AVAILABLE | TORCH_FLAG_OWNERSHIP_KNOWN);
  request_on(&state, 0.6f);
  status_at(&state, 10, TORCH_FLAG_AVAILABLE | TORCH_FLAG_ON | TORCH_FLAG_OWNERSHIP_KNOWN);
  assert(state.torchRequestedLevel == 0.6f && !state.torchConfirmedOn);
  owned_at(&state, 20, TORCH_FLAG_AVAILABLE);
  owned_at(&state, 600, TORCH_FLAG_AVAILABLE);
  owned_at(&state, 900, TORCH_FLAG_AVAILABLE | TORCH_FLAG_ON);
  assert(state.torchLevel == 0.6f && state.torchConfirmedOn);

  // If ownership changes coalesce before any acknowledgement, expire conservatively.
  memset(&state, 0, sizeof state);
  now_ns = 0;
  status_at(&state, 0, TORCH_FLAG_AVAILABLE | TORCH_FLAG_OWNERSHIP_KNOWN);
  request_on(&state, 0.6f);
  status_at(&state, 100, TORCH_FLAG_AVAILABLE | TORCH_FLAG_ON | TORCH_FLAG_OWNERSHIP_KNOWN);
  now_ns = 600000000ULL;
  torch_drain_locked(&state, 1);
  owned_at(&state, 900, TORCH_FLAG_AVAILABLE | TORCH_FLAG_ON);
  assert(state.torchLevel == 0 && state.torchRequestedLevel == 0);
  return 0;
}
"""
        with tempfile.TemporaryDirectory(prefix="camera-torch-") as folder:
            root = Path(folder)
            (root / "torch.c").write_text(source)
            subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
                            str(root / "torch.c"), "-o", str(root / "torch")],
                           check=True, timeout=30)
            subprocess.run([str(root / "torch")], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
