// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string_view>

namespace idroid::carplay {

static constexpr size_t kMaxTouchSlots = 5;

struct TouchField {
  uint16_t bit_offset = 0;
  uint8_t bit_size = 0;
  int32_t logical_min = 0;
  int32_t logical_max = 0;
  bool present = false;
};

struct TouchSlotLayout {
  TouchField slot{};      // optional 0x0D/0x38 (Transducer Index) or 0x0D/0x51 (Contact ID)
  TouchField tip{};       // required 0x0D/0x42 (Tip Switch), 0x0D/0x33 (Touch), or 0x09/0x01 (Button 1)
  TouchField in_range{};  // optional 0x0D/0x32 (In Range)
  TouchField x{};         // required 0x01/0x30 (X)
  TouchField y{};         // required 0x01/0x31 (Y)
};

struct TouchLayout {
  uint16_t width = 0, height = 0;
  bool uses_report_ids = false;
  uint8_t report_id = 0;
  uint16_t report_bytes = 0;
  uint8_t slot_count = 0;
  bool serial_contacts = false;
  bool strict_xcertplay = false;
  TouchField contact_count{};
  TouchSlotLayout slots[kMaxTouchSlots]{};
};

struct Contact {
  bool down;
  float x, y;
};

inline bool accepts_display(std::string_view executable, std::string_view transport,
                            bool car_device, std::string_view uuid) {
  if (executable != "/usr/libexec/airplayd" || transport != "AirPlay" || !car_device || uuid.size() != 36)
    return false;
  bool nonzero = false;
  for (size_t i = 0; i < uuid.size(); ++i) {
    char ch = uuid[i];
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (ch != '-') return false;
      continue;
    }
    if (!(ch >= '0' && ch <= '9') && !(ch >= 'A' && ch <= 'F') && !(ch >= 'a' && ch <= 'f'))
      return false;
    nonzero |= ch != '0';
  }
  return nonzero;
}

inline bool accepts_button_device(std::string_view executable, std::string_view transport,
                                  bool car_device) {
  return executable == "/usr/libexec/airplayd" && transport == "AirPlay" && car_device;
}

// Protected by the shared user-device lock. Connection state is separate
// from buffered input so neither an unplug nor the final lift can be lost.
// Every frame holds the full absolute state of all tracked touch slots so
// overwriting the tail on queue overflow always preserves final lifts.
struct TouchFrame {
  Contact finger[kMaxTouchSlots];
  uint64_t time_ns;  // monotonic time of receipt, before a possible queue stall
  uint8_t restart_mask = 0;  // bit i: slot i lifted an old contact and immediately started a new one
};

struct TouchQueue {
  static constexpr unsigned capacity = 64;
  TouchFrame frames[capacity];
  unsigned head, count;
  int source, last_source;
  int32_t producer_pid;  // guest PID, retained until the reader has been woken

  // A new connection can replace the old one before its close arrives.
  // Never reuse buffered touches or let a stale close detach the replacement.
  int attach(int32_t pid) {
    producer_pid = pid;
    last_source = last_source == INT32_MAX ? 1 : last_source + 1;
    source = last_source;
    head = count = 0;
    return source;
  }

  // A reaper may recover the shared lock after the producer cleared
  // source but died during wake. Repeat the wake in that case as well.
  bool release_process(int32_t pid, auto wake) {
    if (pid <= 0 || pid != producer_pid) return false;
    source = 0;
    head = count = 0;
    wake();
    producer_pid = 0;
    return true;
  }

  bool detach(int owner, auto wake) {
    return owner && owner == source && release_process(producer_pid, wake);
  }

  bool push(int owner, const TouchFrame& frame) {
    if (!owner || owner != source) return false;
    // Every frame is a complete absolute snapshot of all five slots. If the
    // reader stalls, retain the leading edges and replace the final snapshot
    // with the most recent one so no final lift is ever lost.
    if (count < capacity) {
      ++count;
      frames[(head + count - 1) % capacity] = frame;
    } else {
      TouchFrame merged = frame;
      merged.restart_mask |= frames[(head + count - 1) % capacity].restart_mask;
      frames[(head + count - 1) % capacity] = merged;
    }
    return true;
  }

  bool pop(TouchFrame& frame) {
    if (!count) return false;
    frame = frames[head];
    head = (head + 1) % capacity;
    --count;
    return true;
  }
};

// Shared cross-process queue for CarPlay steering-wheel, console, telephony,
// D-Pad, and rotary control events. Mirrors TouchQueue's ownership and wake
// ordering so an interrupted close can always be reaped safely.
struct ControlEvent {
  int owner_gen = 0;
  uint64_t timestamp = 0;
  uint16_t page = 0;
  uint16_t usage = 0;
  bool down = false;
  bool is_scroll = false;
  int16_t scroll_x = 0;
  int16_t scroll_y = 0;
  int16_t scroll_z = 0;
};

struct ControlQueue {
  static constexpr unsigned kNormalCapacity = 64;
  static constexpr unsigned kTeardownReserve = 32;
  static constexpr unsigned capacity = kNormalCapacity + kTeardownReserve;
  ControlEvent events[capacity];
  unsigned head, count;
  int source, last_source;        // published service generation for backboardd
  int owner_gen, last_owner_gen;  // attachment generation shared by producer_pid's connections
  uint32_t refs;
  int32_t producer_pid;  // guest PID, retained until the reader has been woken

  int attach(int32_t pid, bool* first_for_owner = nullptr, bool force_new_owner = false) {
    if (force_new_owner || producer_pid != pid || owner_gen == 0 || refs == 0) {
      producer_pid = pid;
      last_owner_gen = last_owner_gen == INT32_MAX ? 1 : last_owner_gen + 1;
      owner_gen = last_owner_gen;
      refs = 1;
      head = count = 0;
      if (first_for_owner) *first_for_owner = true;
    } else {
      ++refs;
      if (first_for_owner) *first_for_owner = false;
    }
    return owner_gen;
  }

  int publish() {
    last_source = last_source == INT32_MAX ? 1 : last_source + 1;
    source = last_source;
    return source;
  }

  bool is_owner(int gen) const { return gen != 0 && gen == owner_gen && source != 0; }

  // Atomic batch enqueue: normal reports share kNormalCapacity so kTeardownReserve
  // slots remain available for sibling teardown releases without ever evicting
  // another connection's pending key-up. Under repeated teardown pressure, stale
  // scroll entries and superseded transitions for the same (page, usage) are
  // compacted while preserving each usage's final state.
  bool push_batch(int gen, const ControlEvent* batch, size_t n, bool teardown = false) {
    if (!is_owner(gen)) return false;
    if (n == 0) return true;
    const unsigned limit = teardown ? capacity : kNormalCapacity;
    if (n > limit) return false;
    if (count + n > limit) {
      if (!teardown) return false;
      ControlEvent kept[capacity];
      unsigned kept_n = 0;
      for (unsigned i = 0; i < count; ++i) {
        const ControlEvent& e = events[(head + i) % capacity];
        if (!e.is_scroll) kept[kept_n++] = e;
      }
      if (kept_n + n > capacity) {
        // Deduplicate by (page, usage) keeping the latest transition per usage so
        // no surviving connection's final release is ever discarded.
        ControlEvent compacted[capacity];
        unsigned comp_n = 0;
        for (unsigned i = 0; i < kept_n; ++i) {
          const ControlEvent& e = kept[i];
          bool replaced = false;
          for (unsigned j = 0; j < comp_n; ++j) {
            if (compacted[j].page == e.page && compacted[j].usage == e.usage) {
              compacted[j] = e;
              replaced = true;
              break;
            }
          }
          if (!replaced) compacted[comp_n++] = e;
        }
        // Also drop older entries superseded by a release in `batch`.
        kept_n = 0;
        for (unsigned i = 0; i < comp_n; ++i) {
          bool in_batch = false;
          for (size_t b = 0; b < n; ++b) {
            if (!batch[b].is_scroll && batch[b].page == compacted[i].page &&
                batch[b].usage == compacted[i].usage) {
              in_batch = true;
              break;
            }
          }
          if (!in_batch) kept[kept_n++] = compacted[i];
        }
      }
      if (kept_n + n > capacity) return false;
      for (unsigned i = 0; i < kept_n; ++i) events[i] = kept[i];
      head = 0;
      count = kept_n;
    }
    for (size_t i = 0; i < n; ++i) {
      ControlEvent ev = batch[i];
      ev.owner_gen = gen;
      events[(head + count) % capacity] = ev;
      ++count;
    }
    return true;
  }

  bool pop(ControlEvent& out) {
    if (!count) return false;
    out = events[head];
    head = (head + 1) % capacity;
    --count;
    return true;
  }

  // Same crash-safe wake ordering as TouchQueue::release_process: clear
  // ownership and buffered events, run wake(), then clear producer_pid.
  bool release_process(int32_t pid, auto wake) {
    if (pid <= 0 || pid != producer_pid) return false;
    source = 0;
    owner_gen = 0;
    refs = 0;
    head = count = 0;
    wake();
    producer_pid = 0;
    return true;
  }

  bool detach(int gen, auto wake, bool* was_last = nullptr) {
    if (was_last) *was_last = false;
    if (gen == 0 || gen != owner_gen || refs == 0) return false;
    if (--refs > 0) return true;
    if (was_last) *was_last = true;
    return release_process(producer_pid, wake);
  }
};

inline uint16_t read_le16(const char* p) {
  return static_cast<uint8_t>(p[0]) | (static_cast<uint8_t>(p[1]) << 8);
}

inline int32_t sign_extend_hid(uint32_t uval, size_t len) {
  if (len == 1u) return static_cast<int32_t>(static_cast<int8_t>(uval & 0xffu));
  if (len == 2u) return static_cast<int32_t>(static_cast<int16_t>(uval & 0xffffu));
  if (len == 4u) return static_cast<int32_t>(uval);
  return 0;
}

inline uint32_t read_ubits(const uint8_t* data, size_t data_len, uint16_t bit_offset, uint8_t bit_size) {
  if (bit_size == 0u || bit_size > 32u) return 0;
  uint32_t out = 0;
  for (uint8_t b = 0; b < bit_size; ++b) {
    size_t pos = static_cast<size_t>(bit_offset) + b;
    size_t byte_idx = pos / 8u;
    if (byte_idx >= data_len) return out;
    uint32_t bit = (data[byte_idx] >> (pos % 8u)) & 1u;
    out |= bit << b;
  }
  return out;
}

inline int32_t read_sbits(const uint8_t* data, size_t data_len, uint16_t bit_offset, uint8_t bit_size) {
  if (bit_size == 0u || bit_size > 32u) return 0;
  uint32_t u = read_ubits(data, data_len, bit_offset, bit_size);
  if (bit_size < 32u && (u & (1u << (bit_size - 1u)))) {
    u |= (~0u << bit_size);
  }
  return static_cast<int32_t>(u);
}

// Shared USB HID 1.11 short-item parser primitives used by both the
// touchscreen and physical-control descriptor parsers.
struct HidShortItem {
  uint8_t type = 0;
  uint8_t tag = 0;
  size_t len = 0;
  uint32_t uval = 0;
};

struct HidGlobalState {
  uint16_t usage_page = 0;
  int32_t logical_min = 0;
  int32_t logical_max = 0;
  bool has_lmin = false;
  bool has_lmax = false;
  uint32_t report_size = 0;
  uint32_t report_count = 0;
  uint8_t report_id = 0;
};

struct HidLocalState {
  static constexpr size_t kMaxUsages = 64;
  uint32_t usages[kMaxUsages]{};
  size_t usage_count = 0;
  bool overflow = false;
  bool has_min = false;
  bool has_max = false;
  uint32_t usage_min = 0;
  uint32_t usage_max = 0;

  void clear() {
    usage_count = 0;
    overflow = false;
    has_min = has_max = false;
    usage_min = usage_max = 0;
  }

  uint32_t usage_for(uint32_t index) const {
    if (usage_count > 0) return usages[index < usage_count ? index : (usage_count - 1)];
    if (has_min && has_max && usage_max >= usage_min) {
      return (usage_min + index <= usage_max) ? (usage_min + index) : usage_max;
    }
    return 0;
  }
};

inline bool next_hid_item(std::string_view descriptor, size_t& pos, HidShortItem& item) {
  if (pos >= descriptor.size()) return false;
  uint8_t prefix = static_cast<uint8_t>(descriptor[pos++]);
  if (prefix == 0xfe) return false;  // reject long items
  uint8_t size_code = prefix & 0x03u;
  size_t len = (size_code == 3u) ? 4u : size_code;
  if (pos + len > descriptor.size()) return false;
  uint32_t uval = 0;
  for (size_t i = 0; i < len; ++i) {
    uval |= static_cast<uint32_t>(static_cast<uint8_t>(descriptor[pos + i])) << (8u * i);
  }
  pos += len;
  item.type = (prefix >> 2) & 0x03u;
  item.tag = (prefix >> 4) & 0x0fu;
  item.len = len;
  item.uval = uval;
  return true;
}

inline bool apply_hid_global(const HidShortItem& item, HidGlobalState& g,
                             HidGlobalState (&stack)[4], int& sp, bool& saw_any_report_id) {
  if (item.tag > 0xbu) return false;
  switch (item.tag) {
    case 0x0u:  // Usage Page
      if (item.uval > 0xffffu) return false;
      g.usage_page = static_cast<uint16_t>(item.uval);
      return true;
    case 0x1u:  // Logical Minimum
      g.logical_min = sign_extend_hid(item.uval, item.len);
      g.has_lmin = true;
      return true;
    case 0x2u: {  // Logical Maximum (handle unsigned OEM encodings such as 0..255 = 15 00 25 FF)
      int32_t sv = sign_extend_hid(item.uval, item.len);
      if (g.has_lmin && g.logical_min >= 0 && sv < g.logical_min && item.uval <= 0x7fffffffu) {
        sv = static_cast<int32_t>(item.uval);
      }
      g.logical_max = sv;
      g.has_lmax = true;
      return true;
    }
    case 0x7u:  // Report Size
      if (item.uval > 64u) return false;
      g.report_size = item.uval;
      return true;
    case 0x8u:  // Report ID
      if (item.uval == 0u || item.uval > 255u) return false;
      g.report_id = static_cast<uint8_t>(item.uval);
      saw_any_report_id = true;
      return true;
    case 0x9u:  // Report Count
      if (item.uval > 128u) return false;
      g.report_count = item.uval;
      return true;
    case 0xau:  // Push
      if (item.len != 0u || sp >= 4) return false;
      stack[sp++] = g;
      return true;
    case 0xbu:  // Pop
      if (item.len != 0u || sp <= 0) return false;
      g = stack[--sp];
      return true;
    default:
      return true;
  }
}

inline bool apply_hid_local(const HidShortItem& item, const HidGlobalState& g, HidLocalState& local) {
  if (item.tag > 0xau) return false;
  auto expand = [&] {
    return (item.len == 4u)
               ? item.uval
               : ((static_cast<uint32_t>(g.usage_page) << 16) | (item.uval & 0xffffu));
  };
  switch (item.tag) {
    case 0x0u:  // Usage
      if (local.usage_count < HidLocalState::kMaxUsages) {
        local.usages[local.usage_count++] = expand();
      } else {
        local.overflow = true;
      }
      return true;
    case 0x1u:  // Usage Minimum
      local.usage_min = expand();
      local.has_min = true;
      return true;
    case 0x2u:  // Usage Maximum
      local.usage_max = expand();
      local.has_max = true;
      return true;
    default:
      return true;
  }
}

// Strict fast-path for xcertplay's 109-byte two-finger touchscreen descriptor.
// Wire report format: 12 bytes (two 6-byte contact slots, no Report ID):
//   [slot:u8 (0 or 1), touch:u8 (0 or 1, 7 padding bits 0), x:u16-le, y:u16-le] * 2
// Coordinates must stay within the matching 16-bit logical X/Y maxima.
inline bool parse_xcertplay_descriptor(std::string_view descriptor, TouchLayout* out) {
  if (!out || descriptor.size() != 109) return false;
  auto take = [&](std::initializer_list<uint8_t> items) {
    for (uint8_t item : items) {
      if (descriptor.empty() || static_cast<uint8_t>(descriptor.front()) != item) return false;
      descriptor.remove_prefix(1);
    }
    return true;
  };
  auto maximum = [&](uint16_t& value) {
    if (!take({0x26}) || descriptor.size() < 2) return false;
    value = read_le16(descriptor.data());
    descriptor.remove_prefix(2);
    return value != 0;
  };
  if (!take({0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01})) return false;
  TouchLayout layout{};
  for (int i = 0; i < 2; ++i) {
    uint16_t w = 0, h = 0;
    if (!take({0x05, 0x0d, 0x09, 0x22, 0xa1, 0x02}) ||
        !take({0x09, 0x38, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02}) ||
        !take({0x15, 0x00, 0x25, 0x01, 0x09, 0x33, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02}) ||
        !take({0x95, 0x07, 0x81, 0x03}) ||
        !take({0x05, 0x01}) || !maximum(w) ||
        !take({0x09, 0x30, 0x75, 0x10, 0x95, 0x01, 0x81, 0x02}) ||
        !maximum(h) || !take({0x09, 0x31, 0x81, 0x02, 0xc0})) return false;
    if (i && (w != layout.width || h != layout.height)) return false;
    layout.width = w;
    layout.height = h;
    uint16_t base = static_cast<uint16_t>(i * 48);
    layout.slots[i].slot = {base, 8, 0, 255, true};
    layout.slots[i].tip = {static_cast<uint16_t>(base + 8), 1, 0, 1, true};
    layout.slots[i].x = {static_cast<uint16_t>(base + 16), 16, 0, w, true};
    layout.slots[i].y = {static_cast<uint16_t>(base + 32), 16, 0, h, true};
  }
  if (!take({0xc0}) || !descriptor.empty()) return false;
  layout.uses_report_ids = false;
  layout.report_id = 0;
  layout.report_bytes = 12;
  layout.slot_count = 2;
  layout.strict_xcertplay = true;
  *out = layout;
  return true;
}

// General USB HID 1.11 Touch Screen descriptor parser supporting both OEM
// factory CarPlay head units (single-touch, parallel multi-touch, and serial /
// split-frame contact-ID multi-touch with or without Report IDs) and
// xcertplay's 109-byte two-finger layout.
inline bool parse_descriptor(std::string_view descriptor, TouchLayout* out) {
  if (!out || descriptor.empty() || descriptor.size() > 1024) return false;
  if (parse_xcertplay_descriptor(descriptor, out)) return true;

  struct ReportBits {
    uint8_t id = 0;
    uint16_t bits = 0;
  };
  HidGlobalState stack[4]{};
  int sp = 0;
  HidGlobalState g{};
  HidLocalState local{};

  int depth = 0;
  int touchscreen_depth = 0;
  int finger_depth = 0;
  bool saw_touchscreen = false;
  bool dangling_after_close = false;
  bool saw_any_report_id = false;
  bool saw_unnumbered_input = false;
  bool have_touch_report_id = false;
  uint8_t touch_report_id = 0;
  ReportBits reports[16]{};
  size_t report_count = 0;

  TouchLayout layout{};
  int cur_slot = -1;
  bool implicit_single_slot = false;

  auto find_or_add_report = [&](uint8_t id) -> ReportBits* {
    for (size_t i = 0; i < report_count; ++i) {
      if (reports[i].id == id) return &reports[i];
    }
    if (report_count >= 16u) return nullptr;
    reports[report_count] = {id, 0};
    return &reports[report_count++];
  };

  auto bind_report_id = [&](uint8_t id) {
    if (!have_touch_report_id) {
      touch_report_id = id;
      have_touch_report_id = true;
      return true;
    }
    return touch_report_id == id;
  };

  size_t pos = 0;
  while (pos < descriptor.size()) {
    HidShortItem item{};
    if (!next_hid_item(descriptor, pos, item)) return false;

    if (item.type == 1u) {  // Global
      if (depth == 0 && saw_touchscreen) dangling_after_close = true;
      if (!apply_hid_global(item, g, stack, sp, saw_any_report_id)) return false;
    } else if (item.type == 2u) {  // Local
      if (depth == 0 && saw_touchscreen) dangling_after_close = true;
      if (!apply_hid_local(item, g, local)) return false;
    } else if (item.type == 0u) {  // Main
      if (item.tag == 0xau) {  // Collection
        dangling_after_close = false;
        if (++depth > 8) return false;
        uint32_t col_usage = local.usage_count > 0 ? local.usages[local.usage_count - 1] : 0;
        uint16_t col_page = static_cast<uint16_t>(col_usage >> 16);
        uint16_t col_id = static_cast<uint16_t>(col_usage & 0xffffu);
        if (depth == 1 && item.uval == 0x01u && col_page == 0x0du && col_id == 0x04u) {
          touchscreen_depth = depth;
          saw_touchscreen = true;
        } else if (touchscreen_depth > 0 && finger_depth == 0 &&
                   (item.uval == 0x00u || item.uval == 0x02u) && col_page == 0x0du && col_id == 0x22u) {
          if (implicit_single_slot) return false;
          finger_depth = depth;
          if (layout.slot_count < kMaxTouchSlots) {
            cur_slot = static_cast<int>(layout.slot_count++);
            layout.slots[cur_slot] = {};
          } else {
            cur_slot = -1;
          }
        } else if (touchscreen_depth > 0 && depth > touchscreen_depth) {
          if (col_page != 0x0du && col_page != 0x01u) return false;
          if (col_page == 0x0du && col_id == 0x22u && item.uval != 0x00u && item.uval != 0x02u) return false;
        }
      } else if (item.tag == 0xcu) {  // End Collection
        if (depth == finger_depth) {
          finger_depth = 0;
          cur_slot = -1;
        }
        if (depth == touchscreen_depth) touchscreen_depth = 0;
        if (--depth < 0) return false;
      } else if (item.tag == 0x8u) {  // Input
        if (depth <= 0 || g.report_size == 0u || g.report_count == 0u) return false;
        if (g.report_id == 0u) saw_unnumbered_input = true;
        if (saw_any_report_id && saw_unnumbered_input) return false;
        ReportBits* rep = find_or_add_report(g.report_id);
        if (!rep) return false;
        uint32_t span = g.report_size * g.report_count;
        if (rep->bits + span > 2048u) return false;

        bool is_const = (item.uval & 0x01u) != 0u;
        bool is_var = (item.uval & 0x02u) != 0u;

        if (touchscreen_depth > 0 && !is_const && is_var) {
          if (local.usage_count == 0 && !(local.has_min && local.has_max)) return false;
          for (uint32_t i = 0; i < g.report_count; ++i) {
            uint32_t full = local.usage_for(i);
            uint16_t page = static_cast<uint16_t>(full >> 16);
            uint16_t usage = static_cast<uint16_t>(full & 0xffffu);
            uint16_t boff = static_cast<uint16_t>(rep->bits + i * g.report_size);
            int32_t lmin = g.has_lmin ? g.logical_min : 0;
            int32_t lmax = g.has_lmax ? g.logical_max
                                      : ((g.report_size < 32u) ? static_cast<int32_t>((1u << g.report_size) - 1u) : 0x7fffffff);

            bool is_contact_usage =
                (page == 0x0du && (usage == 0x42u || usage == 0x33u || usage == 0x32u || usage == 0x38u || usage == 0x51u)) ||
                (page == 0x01u && (usage == 0x30u || usage == 0x31u)) ||
                (page == 0x09u && usage == 0x01u);

            if (is_contact_usage && finger_depth == 0 && depth > touchscreen_depth) return false;
            if (is_contact_usage && finger_depth == 0 && depth == touchscreen_depth && cur_slot < 0) {
              if (layout.slot_count == 0) {
                cur_slot = static_cast<int>(layout.slot_count++);
                layout.slots[cur_slot] = {};
                implicit_single_slot = true;
              } else if (implicit_single_slot) {
                cur_slot = 0;
              }
            }

            if (page == 0x0du && usage == 0x54u) {  // Contact Count
              if (g.report_size <= 16u) {
                if (!bind_report_id(g.report_id)) return false;
                if (!layout.contact_count.present) {
                  layout.contact_count = {boff, static_cast<uint8_t>(g.report_size), lmin, lmax, true};
                }
              }
            } else if (cur_slot >= 0) {
              TouchSlotLayout& sl = layout.slots[cur_slot];
              TouchField f{boff, static_cast<uint8_t>(g.report_size), lmin, lmax, true};
              if (page == 0x0du && (usage == 0x38u || usage == 0x51u)) {
                if (g.report_size <= 16u && !sl.slot.present) {
                  if (!bind_report_id(g.report_id)) return false;
                  sl.slot = f;
                }
              } else if ((page == 0x0du && (usage == 0x42u || usage == 0x33u)) ||
                         (page == 0x09u && usage == 0x01u)) {
                if (g.report_size <= 8u && lmax > lmin && !sl.tip.present) {
                  if (!bind_report_id(g.report_id)) return false;
                  sl.tip = f;
                }
              } else if (page == 0x0du && usage == 0x32u) {
                if (g.report_size <= 8u && !sl.in_range.present) {
                  if (!bind_report_id(g.report_id)) return false;
                  sl.in_range = f;
                }
              } else if (page == 0x01u && usage == 0x30u) {
                if (g.report_size >= 1u && g.report_size <= 32u && lmax > lmin && !sl.x.present) {
                  if (!bind_report_id(g.report_id)) return false;
                  sl.x = f;
                }
              } else if (page == 0x01u && usage == 0x31u) {
                if (g.report_size >= 1u && g.report_size <= 32u && lmax > lmin && !sl.y.present) {
                  if (!bind_report_id(g.report_id)) return false;
                  sl.y = f;
                }
              }
            }
          }
        }
        rep->bits = static_cast<uint16_t>(rep->bits + span);
      } else if (item.tag != 0x9u && item.tag != 0xbu) {
        return false;
      }
      local.clear();
    } else {
      return false;
    }
  }

  if (depth != 0 || sp != 0 || !saw_touchscreen || !have_touch_report_id || dangling_after_close) return false;
  if (layout.slot_count == 0) return false;
  int64_t span_x = 0, span_y = 0;
  bool first_has_slot = false;
  for (uint8_t i = 0; i < layout.slot_count; ++i) {
    const TouchSlotLayout& sl = layout.slots[i];
    if (!sl.tip.present || !sl.x.present || !sl.y.present) return false;
    int64_t sx = static_cast<int64_t>(sl.x.logical_max) - sl.x.logical_min;
    int64_t sy = static_cast<int64_t>(sl.y.logical_max) - sl.y.logical_min;
    if (sx <= 0 || sy <= 0) return false;
    if (i == 0) {
      span_x = sx;
      span_y = sy;
      first_has_slot = sl.slot.present;
    } else if (sx != span_x || sy != span_y || sl.slot.present != first_has_slot) {
      return false;
    }
  }

  uint16_t touch_bits = 0;
  for (size_t i = 0; i < report_count; ++i) {
    if (reports[i].id == touch_report_id) {
      touch_bits = reports[i].bits;
      break;
    }
  }
  if (touch_bits == 0 || (touch_bits % 8u) != 0u) return false;

  layout.uses_report_ids = saw_any_report_id;
  layout.report_id = touch_report_id;
  layout.report_bytes = static_cast<uint16_t>(touch_bits / 8u + (saw_any_report_id ? 1u : 0u));
  layout.width = static_cast<uint16_t>(span_x > 65535 ? 65535 : span_x);
  layout.height = static_cast<uint16_t>(span_y > 65535 ? 65535 : span_y);
  layout.serial_contacts = (layout.slot_count == 1 && layout.slots[0].slot.present && layout.contact_count.present);
  *out = layout;
  return true;
}

// Per-connection multi-touch state tracker. Dynamically maps arbitrary HID
// Contact IDs into the 5 internal finger slots without modulo collisions,
// handles HID split-frame multi-touch continuation packets (Contact Count == 0
// while pending_contacts > 0), and emits a full 5-finger absolute snapshot on
// every report so queue overflow can safely replace the tail frame.
struct TouchTracker {
  static constexpr uint32_t kFreeId = 0xffffffffu;
  Contact finger[kMaxTouchSlots]{};
  uint32_t slot_id[kMaxTouchSlots]{kFreeId, kFreeId, kFreeId, kFreeId, kFreeId};
  uint32_t pending_contacts = 0;
  uint8_t frame_seen_mask = 0;
  bool in_split_frame = false;
  bool saw_multi_cc = false;

  void reset() {
    for (size_t i = 0; i < kMaxTouchSlots; ++i) {
      finger[i] = {};
      slot_id[i] = kFreeId;
    }
    pending_contacts = 0;
    frame_seen_mask = 0;
    in_split_frame = false;
    saw_multi_cc = false;
  }

  int find_slot(uint32_t id) const {
    for (size_t i = 0; i < kMaxTouchSlots; ++i) {
      if (slot_id[i] == id) return static_cast<int>(i);
    }
    return -1;
  }

  int alloc_slot(uint32_t id, uint8_t avoid_mask = 0) {
    int existing = find_slot(id);
    if (existing >= 0) return existing;
    for (size_t i = 0; i < kMaxTouchSlots; ++i) {
      if (slot_id[i] == kFreeId && !(avoid_mask & (1u << i))) {
        slot_id[i] = id;
        return static_cast<int>(i);
      }
    }
    for (size_t i = 0; i < kMaxTouchSlots; ++i) {
      if (slot_id[i] == kFreeId) {
        slot_id[i] = id;
        return static_cast<int>(i);
      }
    }
    return -1;
  }

  bool decode(const TouchLayout& layout, std::string_view report, Contact (&out)[kMaxTouchSlots],
              uint8_t* out_restart_mask = nullptr) {
    if (out_restart_mask) *out_restart_mask = 0;
    if (!layout.width || !layout.height || layout.slot_count == 0 || report.size() != layout.report_bytes)
      return false;
    const uint8_t* payload = reinterpret_cast<const uint8_t*>(report.data());
    size_t payload_len = report.size();
    if (layout.uses_report_ids) {
      if (payload_len < 1u || payload[0] != layout.report_id) return false;
      ++payload;
      --payload_len;
    }

    if (layout.strict_xcertplay) {
      if (payload_len != 12u) return false;
      Contact next[kMaxTouchSlots]{};
      for (int i = 0; i < 2; ++i) {
        const char* p = reinterpret_cast<const char*>(payload) + 6 * i;
        if (p[0] != i || static_cast<uint8_t>(p[1]) > 1) return false;
        uint16_t x = read_le16(p + 2), y = read_le16(p + 4);
        if (x > layout.width || y > layout.height) return false;
        next[i] = {p[1] != 0, static_cast<float>(x) / layout.width, static_cast<float>(y) / layout.height};
      }
      reset();
      for (size_t i = 0; i < kMaxTouchSlots; ++i) {
        finger[i] = next[i];
        out[i] = next[i];
      }
      return true;
    }

    auto read_tip = [&](const TouchSlotLayout& sl) -> bool {
      bool down = read_ubits(payload, payload_len, sl.tip.bit_offset, sl.tip.bit_size) != 0u;
      if (sl.in_range.present &&
          read_ubits(payload, payload_len, sl.in_range.bit_offset, sl.in_range.bit_size) == 0u) {
        down = false;
      }
      return down;
    };

    uint32_t nslots = layout.slot_count;
    bool cc_frame_active = false;
    if (layout.contact_count.present) {
      uint32_t cc = read_ubits(payload, payload_len, layout.contact_count.bit_offset, layout.contact_count.bit_size);
      if (cc > 0u) {
        if (cc > 1u) saw_multi_cc = true;
        in_split_frame = true;
        pending_contacts = cc;
        frame_seen_mask = 0;
        cc_frame_active = true;
        nslots = std::min<uint32_t>(pending_contacts, layout.slot_count);
      } else if (in_split_frame && pending_contacts > 0u) {
        // HID split-frame continuation packet: Contact Count == 0 carries the
        // remaining contacts for the current frame, never a lift-all signal.
        cc_frame_active = true;
        nslots = std::min<uint32_t>(pending_contacts, layout.slot_count);
      } else {
        // Not inside a split-frame: Contact Count == 0 with all tips up is an
        // explicit lift-all report; if any slot still reports tip down, treat
        // the device as one that leaves Contact Count zero and decode normally.
        bool any_down = false;
        for (uint8_t i = 0; i < layout.slot_count; ++i) {
          if (read_tip(layout.slots[i])) {
            any_down = true;
            break;
          }
        }
        if (!any_down) {
          for (size_t i = 0; i < kMaxTouchSlots; ++i) {
            finger[i].down = false;
            slot_id[i] = kFreeId;
            out[i] = finger[i];
          }
          pending_contacts = 0;
          frame_seen_mask = 0;
          in_split_frame = false;
          return true;
        }
      }
    }

    // Pre-scan all contact IDs reported down in this packet so an unused
    // zero-filled slot appearing before an active contact (e.g. Contact ID 0
    // in slot 1 while slot 0 is zero-padded) cannot spuriously release it.
    uint32_t pkt_down_ids[kMaxTouchSlots]{};
    size_t pkt_down_id_count = 0;
    for (uint32_t i = 0; i < nslots; ++i) {
      const TouchSlotLayout& sl = layout.slots[i];
      if (sl.slot.present && read_tip(sl)) {
        uint32_t cid = read_ubits(payload, payload_len, sl.slot.bit_offset, sl.slot.bit_size);
        bool seen = false;
        for (size_t j = 0; j < pkt_down_id_count; ++j) {
          if (pkt_down_ids[j] == cid) {
            seen = true;
            break;
          }
        }
        if (!seen && pkt_down_id_count < kMaxTouchSlots) {
          pkt_down_ids[pkt_down_id_count++] = cid;
        }
      }
    }
    auto id_down_in_pkt = [&](uint32_t cid) {
      for (size_t j = 0; j < pkt_down_id_count; ++j) {
        if (pkt_down_ids[j] == cid) return true;
      }
      return false;
    };

    uint8_t pkt_down_mask = 0;
    uint8_t released_in_pkt = 0;
    uint8_t restart_mask = 0;
    for (uint32_t i = 0; i < nslots; ++i) {
      const TouchSlotLayout& sl = layout.slots[i];
      bool down = read_tip(sl);
      int64_t raw_x = (sl.x.logical_min < 0)
                          ? static_cast<int64_t>(read_sbits(payload, payload_len, sl.x.bit_offset, sl.x.bit_size))
                          : static_cast<int64_t>(read_ubits(payload, payload_len, sl.x.bit_offset, sl.x.bit_size));
      int64_t raw_y = (sl.y.logical_min < 0)
                          ? static_cast<int64_t>(read_sbits(payload, payload_len, sl.y.bit_offset, sl.y.bit_size))
                          : static_cast<int64_t>(read_ubits(payload, payload_len, sl.y.bit_offset, sl.y.bit_size));

      if (raw_x < sl.x.logical_min) raw_x = sl.x.logical_min;
      if (raw_x > sl.x.logical_max) raw_x = sl.x.logical_max;
      if (raw_y < sl.y.logical_min) raw_y = sl.y.logical_min;
      if (raw_y > sl.y.logical_max) raw_y = sl.y.logical_max;

      float fx = static_cast<float>(raw_x - sl.x.logical_min) /
                 static_cast<float>(static_cast<int64_t>(sl.x.logical_max) - sl.x.logical_min);
      float fy = static_cast<float>(raw_y - sl.y.logical_min) /
                 static_cast<float>(static_cast<int64_t>(sl.y.logical_max) - sl.y.logical_min);

      if (sl.slot.present) {
        uint32_t cid = read_ubits(payload, payload_len, sl.slot.bit_offset, sl.slot.bit_size);
        if (down) {
          int s = alloc_slot(cid, released_in_pkt);
          if (s >= 0) {
            if (released_in_pkt & (1u << s)) restart_mask |= static_cast<uint8_t>(1u << s);
            finger[s] = {true, fx, fy};
            pkt_down_mask |= static_cast<uint8_t>(1u << s);
            frame_seen_mask |= static_cast<uint8_t>(1u << s);
          }
        } else {
          int s = find_slot(cid);
          // Ignore zero-filled unused slots (leading or trailing) that share a
          // contact ID reported down elsewhere in this same packet.
          if (s >= 0 && !id_down_in_pkt(cid) && !(pkt_down_mask & (1u << s))) {
            if (finger[s].down) released_in_pkt |= static_cast<uint8_t>(1u << s);
            finger[s] = {false, fx, fy};
            slot_id[s] = kFreeId;
            frame_seen_mask |= static_cast<uint8_t>(1u << s);
          }
        }
      } else {
        size_t s = i;
        finger[s] = {down, fx, fy};
        if (down) pkt_down_mask |= static_cast<uint8_t>(1u << s);
        else slot_id[s] = kFreeId;
        frame_seen_mask |= static_cast<uint8_t>(1u << s);
      }
    }

    if (cc_frame_active) {
      pending_contacts = (pending_contacts > nslots) ? (pending_contacts - nslots) : 0u;
      if (pending_contacts == 0u) {
        in_split_frame = false;
        // On devices that report full-frame Contact Count (parallel multi-slot or
        // split-frame serial), lift any previously active contact omitted from
        // the completed frame.
        if (saw_multi_cc || layout.slot_count >= 2u) {
          for (size_t i = 0; i < kMaxTouchSlots; ++i) {
            if (finger[i].down && !(frame_seen_mask & (1u << i))) {
              finger[i].down = false;
              slot_id[i] = kFreeId;
            }
          }
        }
      }
    } else if (!layout.contact_count.present && !layout.slots[0].slot.present) {
      for (size_t i = layout.slot_count; i < kMaxTouchSlots; ++i) {
        finger[i] = {};
        slot_id[i] = kFreeId;
      }
    }

    if (out_restart_mask) *out_restart_mask = restart_mask;
    for (size_t i = 0; i < kMaxTouchSlots; ++i) out[i] = finger[i];
    return true;
  }
};

// Stateless single-packet helper for unit tests.
inline bool decode_report_contacts(const TouchLayout& layout, std::string_view report,
                                   Contact (&contacts)[kMaxTouchSlots], uint8_t& valid_mask,
                                   bool& serial_mode) {
  valid_mask = 0;
  serial_mode = layout.serial_contacts;
  TouchTracker tracker{};
  if (!tracker.decode(layout, report, contacts)) return false;
  if (layout.strict_xcertplay) {
    valid_mask = 0x03u;
    serial_mode = false;
  } else {
    valid_mask = tracker.frame_seen_mask ? tracker.frame_seen_mask
                                         : static_cast<uint8_t>((1u << kMaxTouchSlots) - 1u);
  }
  return true;
}

// Compatibility overload for two-finger tests.
inline bool decode_report(const TouchLayout& layout, std::string_view report, Contact (&contacts)[2]) {
  TouchTracker tracker{};
  Contact full[kMaxTouchSlots]{};
  if (!tracker.decode(layout, report, full)) return false;
  contacts[0] = full[0];
  contacts[1] = full[1];
  return true;
}

// CarPlay steering wheel, console button, telephony, D-Pad, and rotary knob
// HID support (USB HID 1.11 short-item parser).
inline bool is_supported_button_usage(uint16_t page, uint16_t usage) {
  if (page == 0x0cu) return usage >= 1u && usage <= 0x2ffu;
  if (page == 0x0bu) return usage >= 1u && usage <= 0xffu;
  if (page == 0x01u) {
    return usage == 0x30u || usage == 0x31u ||
           usage == 0x37u || usage == 0x38u || usage == 0x39u ||
           (usage >= 0x80u && usage <= 0x9fu);
  }
  if (page == 0x07u) return usage >= 4u && usage <= 0xe7u;
  if (page == 0x09u) return usage >= 1u && usage <= 0x10u;
  return false;
}

struct ButtonField {
  uint8_t report_id = 0;
  uint16_t bit_offset = 0;
  uint8_t bit_size = 1;
  uint16_t page = 0;
  uint16_t usage = 0;
  bool is_relative = false;
  bool is_hat = false;
  bool is_axis = false;
  bool is_array = false;
  uint8_t array_group = 0;
  int32_t logical_min = 0;
  int32_t logical_max = 1;
};

struct ButtonReportSize {
  uint8_t report_id = 0;
  uint16_t total_bits = 0;
};

struct ButtonArrayGroup {
  static constexpr size_t kMaxEntries = 32;
  uint8_t report_id = 0;
  int32_t logical_min = 0;
  int32_t logical_max = 0;
  bool is_range = false;
  uint16_t page = 0;
  uint16_t usage_min = 0;
  uint16_t usage_max = 0;
  uint8_t usage_count = 0;
  uint16_t usages[kMaxEntries]{};

  uint16_t map_selector(int32_t raw) const {
    if (raw < logical_min || raw > logical_max) return 0;
    uint64_t idx = static_cast<uint64_t>(static_cast<int64_t>(raw) - logical_min);
    uint16_t usage = 0;
    if (is_range) {
      if (idx > static_cast<uint32_t>(usage_max - usage_min)) return 0;
      usage = static_cast<uint16_t>(usage_min + idx);
    } else {
      if (idx >= usage_count) return 0;
      usage = usages[idx];
    }
    return is_supported_button_usage(page, usage) ? usage : 0;
  }
};

struct ButtonLayout {
  static constexpr size_t kMaxFields = 64;
  static constexpr size_t kMaxReports = 16;
  static constexpr size_t kMaxArrayGroups = 4;
  bool uses_report_ids = false;
  uint8_t field_count = 0;
  uint8_t report_count = 0;
  uint8_t array_group_count = 0;
  ButtonField fields[kMaxFields]{};
  ButtonReportSize reports[kMaxReports]{};
  ButtonArrayGroup array_groups[kMaxArrayGroups]{};

  size_t expected_bytes(uint8_t report_id) const {
    for (uint8_t i = 0; i < report_count; ++i) {
      if (reports[i].report_id == report_id) {
        return (static_cast<size_t>(reports[i].total_bits) + 7u) / 8u + (uses_report_ids ? 1u : 0u);
      }
    }
    return 0;
  }
};

struct ButtonState {
  static constexpr size_t kMaxArrayUsages = 8;
  uint64_t pressed_mask = 0;
  uint64_t pending_release_mask = 0;
  uint8_t hat_dir_mask = 0;   // bit 0: Up, 1: Down, 2: Right, 3: Left
  uint8_t axis_dir_mask = 0;  // bit 0: Up (-Y), 1: Down (+Y), 2: Right (+X), 3: Left (-X)
  uint8_t array_count[ButtonLayout::kMaxArrayGroups]{};
  uint16_t array_usages[ButtonLayout::kMaxArrayGroups][kMaxArrayUsages]{};

  bool has_array_pressed() const {
    for (size_t g = 0; g < ButtonLayout::kMaxArrayGroups; ++g) {
      if (array_count[g] != 0) return true;
    }
    return false;
  }
};

struct KeyEdge {
  uint16_t page = 0;
  uint16_t usage = 0;
  bool down = false;
};

struct ScrollDelta {
  int32_t x = 0;
  int32_t y = 0;
  int32_t z = 0;
};

inline bool parse_button_descriptor(std::string_view descriptor, ButtonLayout* out) {
  if (!out || descriptor.empty() || descriptor.size() > 1024) return false;
  HidGlobalState stack[4]{};
  int sp = 0;
  HidGlobalState g{};
  g.logical_max = 1;
  HidLocalState local{};
  int collection_depth = 0;
  bool saw_any_report_id = false;
  bool saw_unnumbered_input = false;
  ButtonLayout layout{};

  auto find_or_add_report = [&](uint8_t id) -> ButtonReportSize* {
    for (uint8_t i = 0; i < layout.report_count; ++i) {
      if (layout.reports[i].report_id == id) return &layout.reports[i];
    }
    if (layout.report_count >= ButtonLayout::kMaxReports) return nullptr;
    ButtonReportSize* r = &layout.reports[layout.report_count++];
    r->report_id = id;
    r->total_bits = 0;
    return r;
  };

  size_t pos = 0;
  while (pos < descriptor.size()) {
    HidShortItem item{};
    if (!next_hid_item(descriptor, pos, item)) return false;

    if (item.type == 1u) {  // Global
      if (!apply_hid_global(item, g, stack, sp, saw_any_report_id)) return false;
    } else if (item.type == 2u) {  // Local
      if (!apply_hid_local(item, g, local)) return false;
    } else if (item.type == 0u) {  // Main
      if (item.tag == 0xau) {  // Collection
        if (++collection_depth > 8) return false;
        if (collection_depth == 1) {
          uint32_t col_usage = local.usage_count > 0 ? local.usages[local.usage_count - 1] : 0;
          uint16_t col_page = static_cast<uint16_t>(col_usage >> 16);
          if (col_page == 0x0du) return false;  // Digitizer / Touch Screen is never a button/knob device
        }
      } else if (item.tag == 0xcu) {  // End Collection
        if (--collection_depth < 0) return false;
      } else if (item.tag == 0x8u) {  // Input
        if (collection_depth <= 0 || g.report_size == 0u || g.report_count == 0u) return false;
        if (g.report_id == 0u) saw_unnumbered_input = true;
        if (saw_any_report_id && saw_unnumbered_input) return false;
        ButtonReportSize* rep = find_or_add_report(g.report_id);
        if (!rep) return false;
        uint32_t span = g.report_size * g.report_count;
        if (rep->total_bits + span > 1024u) return false;

        bool is_const = (item.uval & 0x01u) != 0u;
        bool is_var = (item.uval & 0x02u) != 0u;
        bool is_rel = (item.uval & 0x04u) != 0u;
        int32_t lmin = g.has_lmin ? g.logical_min : 0;
        int32_t lmax = g.has_lmax ? g.logical_max : 1;

        if (!is_const && is_var) {
          for (uint32_t i = 0; i < g.report_count; ++i) {
            uint32_t full_usage = local.usage_for(i);
            uint16_t page = static_cast<uint16_t>(full_usage >> 16);
            uint16_t usage = static_cast<uint16_t>(full_usage & 0xffffu);
            if (!is_supported_button_usage(page, usage)) continue;

            bool is_desktop_control = (page == 0x01u &&
                (usage == 0x30u || usage == 0x31u || usage == 0x37u || usage == 0x38u || usage == 0x39u));
            bool accept_button = (!is_rel && g.report_size >= 1u && g.report_size <= 8u && !is_desktop_control);
            bool accept_dial = (is_rel &&
                                (g.report_size == 4u || g.report_size == 8u || g.report_size == 16u || g.report_size == 32u) &&
                                page == 0x01u && (usage == 0x37u || usage == 0x38u));
            bool accept_hat = (!is_rel && g.report_size >= 3u && g.report_size <= 8u &&
                               page == 0x01u && usage == 0x39u);
            bool accept_axis = (!is_rel && g.report_size >= 2u && g.report_size <= 16u &&
                                lmin < lmax &&
                                ((lmin < 0 && lmax > 0) || static_cast<int64_t>(lmax) - lmin <= 255) &&
                                page == 0x01u && (usage == 0x30u || usage == 0x31u));
            if ((accept_button || accept_dial || accept_hat || accept_axis) &&
                layout.field_count < ButtonLayout::kMaxFields) {
              ButtonField& f = layout.fields[layout.field_count++];
              f.report_id = g.report_id;
              f.bit_offset = static_cast<uint16_t>(rep->total_bits + i * g.report_size);
              f.bit_size = static_cast<uint8_t>(g.report_size);
              f.page = page;
              f.usage = usage;
              f.is_relative = accept_dial;
              f.is_hat = accept_hat;
              f.is_axis = accept_axis;
              f.is_array = false;
              f.logical_min = lmin;
              f.logical_max = lmax;
            }
          }
        } else if (!is_const && !is_var && !is_rel && g.usage_page == 0x0cu &&
                   (g.report_size == 8u || g.report_size == 16u) &&
                   g.report_count <= ButtonState::kMaxArrayUsages &&
                   lmin <= lmax &&
                   layout.array_group_count < ButtonLayout::kMaxArrayGroups) {
          // Consumer Control Array Input: build an explicit selector -> usage table
          // from the descriptor's Usage list or Usage Minimum/Maximum range.
          ButtonArrayGroup grp{};
          grp.report_id = g.report_id;
          grp.logical_min = lmin;
          grp.logical_max = lmax;
          grp.page = 0x0cu;
          bool valid_map = false;
          if (local.usage_count > 0 && !local.overflow &&
              local.usage_count <= ButtonArrayGroup::kMaxEntries) {
            grp.is_range = false;
            bool any_supported = false;
            bool page_ok = true;
            for (size_t k = 0; k < local.usage_count; ++k) {
              uint16_t up = static_cast<uint16_t>(local.usages[k] >> 16);
              uint16_t uu = static_cast<uint16_t>(local.usages[k] & 0xffffu);
              if (up != 0x0cu) { page_ok = false; break; }
              grp.usages[k] = uu;
              if (is_supported_button_usage(0x0cu, uu)) any_supported = true;
            }
            if (page_ok && any_supported) {
              grp.usage_count = static_cast<uint8_t>(local.usage_count);
              valid_map = true;
            }
          } else if (local.has_min && local.has_max && local.usage_max >= local.usage_min) {
            uint16_t pmin = static_cast<uint16_t>(local.usage_min >> 16);
            uint16_t pmax = static_cast<uint16_t>(local.usage_max >> 16);
            uint16_t umin = static_cast<uint16_t>(local.usage_min & 0xffffu);
            uint16_t umax = static_cast<uint16_t>(local.usage_max & 0xffffu);
            if (pmin == 0x0cu && pmax == 0x0cu && umax >= 1u && umin <= 0x2ffu) {
              grp.is_range = true;
              grp.usage_min = umin;
              grp.usage_max = umax;
              valid_map = true;
            }
          }
          if (valid_map && layout.field_count + g.report_count <= ButtonLayout::kMaxFields) {
            uint8_t gidx = layout.array_group_count++;
            layout.array_groups[gidx] = grp;
            for (uint32_t i = 0; i < g.report_count; ++i) {
              ButtonField& f = layout.fields[layout.field_count++];
              f.report_id = g.report_id;
              f.bit_offset = static_cast<uint16_t>(rep->total_bits + i * g.report_size);
              f.bit_size = static_cast<uint8_t>(g.report_size);
              f.page = 0x0cu;
              f.usage = 0;
              f.is_array = true;
              f.array_group = gidx;
              f.logical_min = lmin;
              f.logical_max = lmax;
            }
          }
        }
        rep->total_bits = static_cast<uint16_t>(rep->total_bits + span);
      }
      local.clear();
    } else {
      return false;
    }
  }

  if (collection_depth != 0 || sp != 0 || layout.field_count == 0) return false;
  layout.uses_report_ids = saw_any_report_id;
  *out = layout;
  return true;
}

inline void collect_array_union(const ButtonState& state, uint8_t group_count,
                                uint16_t (&out)[ButtonLayout::kMaxArrayGroups * ButtonState::kMaxArrayUsages],
                                size_t& out_n) {
  out_n = 0;
  for (uint8_t g = 0; g < group_count && g < ButtonLayout::kMaxArrayGroups; ++g) {
    for (uint8_t k = 0; k < state.array_count[g]; ++k) {
      uint16_t u = state.array_usages[g][k];
      bool dup = false;
      for (size_t j = 0; j < out_n; ++j) {
        if (out[j] == u) { dup = true; break; }
      }
      if (!dup && out_n < std::size(out)) out[out_n++] = u;
    }
  }
}

inline bool decode_button_report_ex(const ButtonLayout& layout, ButtonState& state,
                                    std::string_view report, KeyEdge (&out)[32], size_t& out_count,
                                    ScrollDelta* scroll) {
  out_count = 0;
  if (scroll) *scroll = {};
  if (layout.field_count == 0 || report.empty()) return false;
  uint8_t rid = 0;
  const uint8_t* payload = reinterpret_cast<const uint8_t*>(report.data());
  size_t payload_len = report.size();
  if (layout.uses_report_ids) {
    rid = payload[0];
    ++payload;
    --payload_len;
  }
  size_t expect = layout.expected_bytes(rid);
  if (expect == 0 || report.size() != expect) return false;

  static constexpr uint16_t kDpadUsages[4] = {0x90u, 0x91u, 0x92u, 0x93u};
  uint64_t next_mask = state.pressed_mask;
  uint64_t next_pending_release = state.pending_release_mask;
  bool saw_hat = false;
  uint8_t next_hat_mask = state.hat_dir_mask;
  bool saw_axis = false;
  uint8_t next_axis_mask = state.axis_dir_mask;
  bool saw_any_array = false;
  bool group_touched[ButtonLayout::kMaxArrayGroups]{};
  uint16_t next_group_usages[ButtonLayout::kMaxArrayGroups][ButtonState::kMaxArrayUsages]{};
  uint8_t next_group_count[ButtonLayout::kMaxArrayGroups]{};

  for (uint8_t i = 0; i < layout.field_count; ++i) {
    const ButtonField& f = layout.fields[i];
    if (f.report_id != rid) continue;
    if (f.is_hat) {
      int64_t raw = (f.logical_min < 0)
                        ? static_cast<int64_t>(read_sbits(payload, payload_len, f.bit_offset, f.bit_size))
                        : static_cast<int64_t>(read_ubits(payload, payload_len, f.bit_offset, f.bit_size));
      uint8_t dir = 0;
      int64_t span = static_cast<int64_t>(f.logical_max) - f.logical_min;
      int64_t v = raw - f.logical_min;
      if (span == 7 && v >= 0 && v <= 7) {
        if (v == 0 || v == 1 || v == 7) dir |= 1u;  // Up
        if (v == 3 || v == 4 || v == 5) dir |= 2u;  // Down
        if (v == 1 || v == 2 || v == 3) dir |= 4u;  // Right
        if (v == 5 || v == 6 || v == 7) dir |= 8u;  // Left
      } else if (span == 3 && v >= 0 && v <= 3) {
        if (v == 0) dir = 1u;
        else if (v == 1) dir = 4u;
        else if (v == 2) dir = 2u;
        else if (v == 3) dir = 8u;
      }
      if (!saw_hat) {
        next_hat_mask = 0;
        saw_hat = true;
      }
      next_hat_mask |= dir;
      continue;
    }
    if (f.is_axis) {
      saw_axis = true;
      int64_t raw = (f.logical_min < 0)
                        ? static_cast<int64_t>(read_sbits(payload, payload_len, f.bit_offset, f.bit_size))
                        : static_cast<int64_t>(read_ubits(payload, payload_len, f.bit_offset, f.bit_size));
      int64_t span = static_cast<int64_t>(f.logical_max) - f.logical_min;
      int64_t neg_thresh, pos_thresh;
      if (f.logical_min < 0 && f.logical_max > 0) {
        int64_t neg_mag = -static_cast<int64_t>(f.logical_min);
        int64_t pos_mag = f.logical_max;
        neg_thresh = (neg_mag >= 16) ? -(neg_mag / 8) : -1;
        pos_thresh = (pos_mag >= 16) ? (pos_mag / 8) : 1;
      } else {
        neg_thresh = static_cast<int64_t>(f.logical_min) + span / 4;
        pos_thresh = static_cast<int64_t>(f.logical_max) - span / 4;
      }
      if (f.usage == 0x30u) {  // X: Left (-X, bit 3) / Right (+X, bit 2)
        next_axis_mask &= static_cast<uint8_t>(~(4u | 8u));
        if (raw >= pos_thresh) next_axis_mask |= 4u;
        else if (raw <= neg_thresh) next_axis_mask |= 8u;
      } else if (f.usage == 0x31u) {  // Y: Up (-Y, bit 0) / Down (+Y, bit 1)
        next_axis_mask &= static_cast<uint8_t>(~(1u | 2u));
        if (raw <= neg_thresh) next_axis_mask |= 1u;
        else if (raw >= pos_thresh) next_axis_mask |= 2u;
      }
      continue;
    }
  }
  size_t dpad_edges_needed = 0;
  if (saw_hat || saw_axis) {
    const uint8_t dpad_diff =
        static_cast<uint8_t>((state.hat_dir_mask | state.axis_dir_mask) ^ (next_hat_mask | next_axis_mask));
    for (uint8_t d = 0; d < 4u; ++d) {
      if ((dpad_diff & (1u << d)) != 0u) ++dpad_edges_needed;
    }
  }
  // Reserve room for combined hat/axis D-pad transitions so ordinary buttons
  // cannot starve a D-pad release and leave hat/axis state stuck across report IDs.
  const size_t button_cap = 32u - dpad_edges_needed;

  // Emit ordinary button edges with releases first when saturated so a release
  // is not displaced by a simultaneous press. Record unemitted releases in
  // pending_release_mask so a subsequent report still emits the release even
  // if the button is immediately pressed again; keep unemitted presses clear in
  // next_mask so a subsequent report with room retries them.
  for (int pass = 0; pass < 2; ++pass) {
    const bool want_down = (pass == 1);
    for (uint8_t i = 0; i < layout.field_count; ++i) {
      const ButtonField& f = layout.fields[i];
      if (f.report_id != rid || f.is_hat || f.is_axis || f.is_relative ||
          (f.is_array && f.array_group < layout.array_group_count)) continue;
      if ((static_cast<size_t>(f.bit_offset) + f.bit_size + 7u) / 8u > payload_len) return false;
      bool down = read_ubits(payload, payload_len, f.bit_offset, f.bit_size) != 0u;
      uint64_t bit = 1ull << i;
      bool should_emit = false;
      if (!want_down) {
        bool was_down = (state.pressed_mask & bit) != 0u;
        bool need_release = was_down && (!down || (state.pending_release_mask & bit) != 0u);
        if (!need_release) continue;
        if (out_count < button_cap) {
          next_mask &= ~bit;
          next_pending_release &= ~bit;
          should_emit = true;
        } else if (!down) {
          next_pending_release |= bit;
        }
      } else {
        if (!down || (next_mask & bit) != 0u || out_count >= button_cap) continue;
        next_mask |= bit;
        should_emit = true;
      }
      if (should_emit) {
        uint16_t emit_page = f.page;
        uint16_t emit_usage = f.usage;
        // Map Generic Button 1 (rotary knob push) to Consumer Menu Pick (Select).
        if (emit_page == 0x09u && emit_usage == 0x01u) {
          emit_page = 0x0cu;
          emit_usage = 0x41u;
        }
        out[out_count++] = {emit_page, emit_usage, want_down};
      }
    }
  }
  for (uint8_t i = 0; i < layout.field_count; ++i) {
    const ButtonField& f = layout.fields[i];
    if (f.report_id != rid || f.is_hat || f.is_axis) continue;
    if (f.is_relative) {
      int32_t delta = read_sbits(payload, payload_len, f.bit_offset, f.bit_size);
      if (delta == 0) continue;
      if (scroll) {
        if (f.usage == 0x38u) scroll->y += delta;
        else scroll->z += delta;
      } else {
        int steps = delta < 0 ? -delta : delta;
        if (steps > 8) steps = 8;
        uint16_t nav_usage = (delta > 0) ? 0x8eu /* legacy dial right */ : 0x8fu /* legacy dial left */;
        for (int s = 0; s < steps && out_count + 2u <= button_cap; ++s) {
          out[out_count++] = {0x01u, nav_usage, true};
          out[out_count++] = {0x01u, nav_usage, false};
        }
      }
      continue;
    }
    if (f.is_array && f.array_group < layout.array_group_count) {
      saw_any_array = true;
      uint8_t gidx = f.array_group;
      group_touched[gidx] = true;
      int32_t raw = (f.logical_min < 0)
                        ? read_sbits(payload, payload_len, f.bit_offset, f.bit_size)
                        : static_cast<int32_t>(read_ubits(payload, payload_len, f.bit_offset, f.bit_size));
      uint16_t u16 = layout.array_groups[gidx].map_selector(raw);
      if (u16 != 0u && next_group_count[gidx] < ButtonState::kMaxArrayUsages) {
        bool dup = false;
        for (uint8_t k = 0; k < next_group_count[gidx]; ++k) {
          if (next_group_usages[gidx][k] == u16) { dup = true; break; }
        }
        if (!dup) next_group_usages[gidx][next_group_count[gidx]++] = u16;
      }
      continue;
    }
  }
  if (saw_hat || saw_axis) {
    const uint8_t old_dpad = state.hat_dir_mask | state.axis_dir_mask;
    const uint8_t new_dpad = next_hat_mask | next_axis_mask;
    for (uint8_t d = 0; d < 4u; ++d) {
      const uint8_t bit = static_cast<uint8_t>(1u << d);
      const bool was = (old_dpad & bit) != 0u;
      const bool now = (new_dpad & bit) != 0u;
      if (now != was) out[out_count++] = {0x01u, kDpadUsages[d], now};
    }
    state.hat_dir_mask = next_hat_mask;
    state.axis_dir_mask = next_axis_mask;
  }
  if (saw_any_array) {
    uint16_t old_union[ButtonLayout::kMaxArrayGroups * ButtonState::kMaxArrayUsages]{};
    uint16_t new_union[ButtonLayout::kMaxArrayGroups * ButtonState::kMaxArrayUsages]{};
    size_t old_n = 0, new_n = 0;
    collect_array_union(state, layout.array_group_count, old_union, old_n);
    for (uint8_t g = 0; g < layout.array_group_count; ++g) {
      if (!group_touched[g]) continue;
      state.array_count[g] = next_group_count[g];
      for (uint8_t k = 0; k < next_group_count[g]; ++k) {
        state.array_usages[g][k] = next_group_usages[g][k];
      }
    }
    collect_array_union(state, layout.array_group_count, new_union, new_n);
    for (size_t i = 0; i < old_n; ++i) {
      bool still = false;
      for (size_t j = 0; j < new_n; ++j) {
        if (new_union[j] == old_union[i]) { still = true; break; }
      }
      if (!still && out_count < 32u) out[out_count++] = {0x0cu, old_union[i], false};
    }
    for (size_t i = 0; i < new_n; ++i) {
      bool existed = false;
      for (size_t j = 0; j < old_n; ++j) {
        if (old_union[j] == new_union[i]) { existed = true; break; }
      }
      if (!existed && out_count < 32u) out[out_count++] = {0x0cu, new_union[i], true};
    }
  }
  state.pressed_mask = next_mask;
  state.pending_release_mask = next_pending_release;
  return true;
}

inline bool decode_button_report(const ButtonLayout& layout, ButtonState& state,
                                 std::string_view report, KeyEdge (&out)[32], size_t& out_count) {
  return decode_button_report_ex(layout, state, report, out, out_count, nullptr);
}

inline void release_all_buttons(const ButtonLayout& layout, ButtonState& state,
                                KeyEdge (&out)[32], size_t& out_count) {
  out_count = 0;
  uint64_t mask = state.pressed_mask;
  state.pressed_mask = 0;
  state.pending_release_mask = 0;
  for (uint8_t i = 0; i < layout.field_count && mask != 0u; ++i) {
    uint64_t bit = 1ull << i;
    if ((mask & bit) == 0u) continue;
    mask &= ~bit;
    const ButtonField& f = layout.fields[i];
    if (!f.is_relative && !f.is_hat && !f.is_axis && !f.is_array && out_count < 32u) {
      uint16_t emit_page = f.page;
      uint16_t emit_usage = f.usage;
      if (emit_page == 0x09u && emit_usage == 0x01u) {
        emit_page = 0x0cu;
        emit_usage = 0x41u;
      }
      out[out_count++] = {emit_page, emit_usage, false};
    }
  }
  static constexpr uint16_t kHatUsages[4] = {0x90u, 0x91u, 0x92u, 0x93u};
  uint8_t hmask = state.hat_dir_mask | state.axis_dir_mask;
  state.hat_dir_mask = 0;
  state.axis_dir_mask = 0;
  for (uint8_t d = 0; d < 4u; ++d) {
    if ((hmask & (1u << d)) && out_count < 32u) {
      out[out_count++] = {0x01u, kHatUsages[d], false};
    }
  }
  uint16_t arr_union[ButtonLayout::kMaxArrayGroups * ButtonState::kMaxArrayUsages]{};
  size_t arr_n = 0;
  collect_array_union(state, layout.array_group_count, arr_union, arr_n);
  for (size_t k = 0; k < arr_n && out_count < 32u; ++k) {
    out[out_count++] = {0x0cu, arr_union[k], false};
  }
  for (size_t g = 0; g < ButtonLayout::kMaxArrayGroups; ++g) state.array_count[g] = 0;
}

}  // namespace idroid::carplay
