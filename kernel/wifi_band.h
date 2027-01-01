// SPDX-License-Identifier: GPL-3.0-or-later

// The band a Wi-Fi frequency belongs to, and the channel number inside that band. A channel
// number alone does not name a network: 5180 MHz is 5 GHz channel 36 and 6130 MHz is 6 GHz
// channel 36, so an entry reported as 5 GHz channel 36 can be a different network from the one
// on that channel. Kept out of wifi.cpp so the host test checks the mapping without the kernel.
#pragma once
#include <cstdint>

namespace idroid::wifi {

enum class Band : uint8_t { kNone, k2GHz, k5GHz, k6GHz };

struct Channel {
  Band band = Band::kNone;
  uint32_t number = 0;
};

// The 2.4 GHz range has one channel (14, at 2484 MHz) off the 5 MHz step that starts at 2412.
// 5 GHz numbers start at 36 and 6 GHz numbers start at 1, so the same number is a different
// channel on each band.
inline Channel channel_of(uint32_t freq) {
  if (freq == 2484) return {Band::k2GHz, 14};
  if (freq >= 2412 && freq <= 2472) return {Band::k2GHz, (freq - 2407) / 5};
  if (freq >= 5180 && freq <= 5885) return {Band::k5GHz, (freq - 5000) / 5};
  if (freq >= 5955 && freq <= 7115) return {Band::k6GHz, (freq - 5950) / 5};
  return {};
}

// kSupportedFreqs tells the guest the adapter has the 2.4 and 5 GHz channels only, so an entry
// on another band cannot be joined and is not offered: reporting it as a 5 GHz network would put
// it on a channel that belongs to a different network.
inline bool band_reported_to_guest(Band band) {
  return band == Band::k2GHz || band == Band::k5GHz;
}

// Whether an enumeration the guest started ends on the newer Android scan batch it was told
// about. It ends only when that batch offers the guest at least one network: a batch whose every
// entry sits on a band the guest was not told about would rewind the cursor, offer the
// associated-network fallback again, and send a second SCAN_DONE to a guest that answered the
// first one by asking again -- a completion that repeats for as long as the guest keeps asking.
inline bool scan_batch_ends_enumeration(bool using_table, bool deferred_pending, uint32_t offered) {
  return (!using_table || deferred_pending) && offered > 0;
}

}  // namespace idroid::wifi
