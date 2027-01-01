# SPDX-License-Identifier: GPL-3.0-or-later

"""Which guest gets the app's screen encoders (kernel/bsd.cpp).

airplayd's ftvc (H.264) encoder is an iPhone's and an iPad's. avconferenced's HEVC encoder is
an iPhone's alone: its cache patch is made in the iPhone's cache only.
"""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[2]


def function(text, signature):
    start = text.index(signature)
    brace = text.index("{", start)
    end, depth = brace + 1, 1
    while depth:
        depth += (text[end] == "{") - (text[end] == "}")
        end += 1
    return text[start:end]


class EncoderDevicesTest(unittest.TestCase):
    def test_devices(self):
        compiler = os.environ.get("CXX", "").split() or [shutil.which("c++")]
        if not compiler[0]:
            self.skipTest("requires a host C++ compiler")
        bsd = (ROOT / "kernel/bsd.cpp").read_text(encoding="utf-8")
        identity = (ROOT / "kernel/identity.cpp").read_text(encoding="utf-8")
        source = r'''
#include <cstdio>
#include <cstring>

static const char* g_root_machine;
static const char* g_exe_path;
static void get() {}
namespace identity {
''' + function(identity, "bool phone()") + "\n" + function(identity, "bool ios()") + r'''
}
constexpr int O_ACCMODE = 3, O_RDONLY = 0, O_RDWR = 2;
namespace d { constexpr int EACCES_ = 13; }
struct Sys {
  int mode;  // the camera.sock mode, or 0 if refused
  static Sys fail(int) { return {0}; }
};
static Sys open_bridge(int, const char*, int mode) { return {mode}; }
''' + function(bsd, "Sys open_screen_encoder(int flags)") + "\n" + function(bsd, "bool carplay_encoder_allowed()") + r'''

int main() {
  const struct { const char* machine; bool h264, hevc; } devices[] = {
      {"iPhone14,7", true, true},       {"iPad14,1", true, false},
      {"AppleTV14,1", false, false},    {"HomeAccessory17,1", false, false},
      {"Watch7,1", false, false},       {"MacBookAir10,1", false, false},
      {"RealityDevice14,1", false, false}};
  int failed = 0;
  for (const auto& device : devices) {
    g_root_machine = device.machine;
    g_exe_path = "/usr/libexec/airplayd";
    const bool h264 = carplay_encoder_allowed();
    const bool stray_hevc = open_screen_encoder(O_RDWR).mode != 0;
    g_exe_path = "/usr/libexec/avconferenced";
    const bool hevc = open_screen_encoder(O_RDWR).mode == 9;
    const bool stray_h264 = carplay_encoder_allowed();
    const bool read_only = open_screen_encoder(O_RDONLY).mode != 0;
    if (h264 != device.h264 || hevc != device.hevc || stray_h264 || stray_hevc || read_only) {
      std::printf("%s: h264 %d hevc %d\n", device.machine, h264, hevc);
      failed = 1;
    }
  }
  return failed;
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "encoders.cpp"
            exe = Path(tmp) / "encoders.exe"
            src.write_text(source, encoding="utf-8")
            subprocess.run([*compiler, "-std=c++20", str(src), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
