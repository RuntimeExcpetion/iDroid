// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of wifi::channel_of: the band a scan entry's frequency belongs to, and the channel
// number inside that band. A channel number alone does not name a network: 5180 MHz is 5 GHz
// channel 36 and 6130 MHz is 6 GHz channel 36. The adapter this bridge reports to the guest has
// the 2.4 and 5 GHz channels in kSupportedFreqs only, so a 6 GHz entry cannot be joined and is
// not offered as if it were a 5 GHz one.
//   scripts/test-host.sh
#include <cstdio>

#include "../../kernel/wifi_band.h"

using namespace idroid::wifi;

static int failures;

static void checkChannel(uint32_t freq, Band band, uint32_t number, const char* what) {
  const Channel ch = channel_of(freq);
  if (ch.band == band && ch.number == number) return;
  std::fprintf(stderr, "FAIL: %s: %u MHz is band %u channel %u, want band %u channel %u\n", what,
               freq, unsigned(ch.band), ch.number, unsigned(band), number);
  ++failures;
}

static void check(bool ok, const char* what) {
  if (ok) return;
  std::fprintf(stderr, "FAIL: %s\n", what);
  ++failures;
}

int main() {
  checkChannel(2412, Band::k2GHz, 1, "2.4 GHz starts at channel 1");
  checkChannel(2437, Band::k2GHz, 6, "2.4 GHz channel 6");
  checkChannel(2484, Band::k2GHz, 14, "2.4 GHz channel 14 is off the 5 MHz step");
  checkChannel(5180, Band::k5GHz, 36, "5 GHz starts at channel 36");
  checkChannel(5745, Band::k5GHz, 149, "5 GHz channel 149");
  checkChannel(5885, Band::k5GHz, 177, "5 GHz ends at channel 177");
  checkChannel(5955, Band::k6GHz, 1, "6 GHz starts at channel 1");
  checkChannel(6130, Band::k6GHz, 36, "6 GHz channel 36 is not 5 GHz channel 36");
  checkChannel(7115, Band::k6GHz, 233, "6 GHz ends at channel 233");
  checkChannel(0, Band::kNone, 0, "an unreported frequency has no band");
  checkChannel(3000, Band::kNone, 0, "a frequency between the bands has no band");
  checkChannel(5925, Band::kNone, 0, "a frequency below 6 GHz channel 1 has no band");

  check(channel_of(5180).number == channel_of(6130).number,
        "5 GHz and 6 GHz channel 36 share a number, so a number alone does not name the band");

  check(band_reported_to_guest(Band::k2GHz), "the guest is told about 2.4 GHz");
  check(band_reported_to_guest(Band::k5GHz), "the guest is told about 5 GHz");
  check(!band_reported_to_guest(Band::k6GHz), "the guest is not told about 6 GHz");
  check(!band_reported_to_guest(Band::kNone), "an unknown band is not offered");

  check(scan_batch_ends_enumeration(true, true, 2),
        "a deferred batch with networks ends the enumeration");
  check(!scan_batch_ends_enumeration(true, true, 0),
        "a deferred batch filtered down to nothing does not end it: that would repeat SCAN_DONE");
  check(!scan_batch_ends_enumeration(true, false, 2),
        "a batch that arrived with no enumeration waiting does not end it");
  check(scan_batch_ends_enumeration(false, false, 1),
        "the associated-network fallback ends on a batch that has networks");
  check(!scan_batch_ends_enumeration(false, false, 0),
        "the associated-network fallback is not rewound by a batch with nothing to offer");

  if (failures) {
    std::fprintf(stderr, "%d wifi band checks failed\n", failures);
    return 1;
  }
  std::printf("wifi band: all checks passed\n");
  return 0;
}
