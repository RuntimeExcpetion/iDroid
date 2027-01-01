// SPDX-License-Identifier: GPL-3.0-or-later

// The backlight's level across a restart. A device keeps the nits last asked of its panel, which
// iBoot lights it with, and CoreBrightness starts from the level the driver has. The registry is
// made once, with the middle of the range, so each start faded from there to the level in use: for
// about five seconds, with a notification at every step, while SpringBoard starts. It asks
// backboardd for the level twice a step, on its main thread.
#pragma once

#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>

namespace idroid::backlight {

// As the driver's IODisplayParameters have them.
struct Level {
  uint32_t milli_nits;  // BrightnessMilliNits
  uint32_t brightness;  // brightness, 16.16, at most 1.0
  bool operator==(const Level&) const = default;
};

// What CoreBrightness says of the display. False where it is dark, or for no level at all.
inline bool level_of(double nits, double brightness, Level* out) {
  if (!(nits >= 0.001 && nits <= 100000) || !(brightness >= 0 && brightness <= 1)) return false;
  *out = {static_cast<uint32_t>(nits * 1000), static_cast<uint32_t>(brightness * 65536)};
  return true;
}

// The file is the size of a Level from its first write on, and one write covers all of it.
inline bool keep(const char* path, const Level& level) {
  const int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0) return false;
  const bool whole = pwrite(fd, &level, sizeof level, 0) == static_cast<ssize_t>(sizeof level);
  close(fd);
  return whole;
}

// Writes a level only where it is another than the last one written.
class Keeper {
 public:
  bool keep(const char* path, const Level& level) {
    uint64_t both = static_cast<uint64_t>(level.milli_nits) << 32 | level.brightness;
    if (last_.exchange(both, std::memory_order_relaxed) == both) return true;
    if (backlight::keep(path, level)) return true;
    last_.compare_exchange_strong(both, 0, std::memory_order_relaxed);  // the same level is to be tried again
    return false;
  }

 private:
  std::atomic<uint64_t> last_{0};  // 0 is no level: one is never dark
};

inline bool kept(const char* path, Level* out) {
  const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0) return false;
  Level level;
  const bool whole = pread(fd, &level, sizeof level, 0) == static_cast<ssize_t>(sizeof level);
  close(fd);
  if (!whole || !level.milli_nits || level.brightness > 65536) return false;
  *out = level;
  return true;
}

}  // namespace idroid::backlight
