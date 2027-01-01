// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef IDROID_KERNEL_LOADERBOUNDS_H
#define IDROID_KERNEL_LOADERBOUNDS_H

#include <cstdint>

namespace idroid::loader {

// Whether a segment's bytes lie inside the image it was read from. `fileoff` and `filesize`
// come from the segment command and are relative to the same base as `limit`: the file's
// size for a thin image, the slice's size for a fat one. A segment with no bytes maps
// nothing, so it has no range to check.
constexpr bool segment_in_file(uint64_t fileoff, uint64_t filesize, uint64_t limit) {
  return filesize == 0 || (fileoff <= limit && filesize <= limit - fileoff);
}

}  // namespace idroid::loader

#endif  // IDROID_KERNEL_LOADERBOUNDS_H
