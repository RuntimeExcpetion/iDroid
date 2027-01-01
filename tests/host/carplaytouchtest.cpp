// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <cstdio>
#include <string>

#include "../../kernel/carplay_touch.h"

using namespace idroid::carplay;

int main() {
  std::string uuid = "12345678-9abC-4000-8000-0123456789ab";
  constexpr auto producer = "/usr/libexec/airplayd";
  assert(accepts_display(producer, "AirPlay", true, uuid));
  assert(!accepts_display("/private/tmp/airplayd", "AirPlay", true, uuid));
  assert(!accepts_display(producer, "USB", true, uuid));
  assert(!accepts_display(producer, "AirPlay", false, uuid));
  assert(!accepts_display(producer, "AirPlay", true, "00000000-0000-0000-0000-000000000000"));
  assert(!accepts_display(producer, "AirPlay", true, uuid + '0'));
  assert(!accepts_display(producer, "AirPlay", true, uuid.substr(1)));
  uuid[8] = 'a';
  assert(!accepts_display(producer, "AirPlay", true, uuid));
  uuid[8] = '-';
  uuid[9] = '\0';
  assert(!accepts_display(producer, "AirPlay", true, uuid));

  // A stalled reader must see the final lift even when the ring wraps.
  TouchQueue queue{};
  TouchFrame frame{};
  assert(!queue.push(0, frame));
  int first = queue.attach(11);
  for (unsigned round = 0; round < 2; ++round) {
    for (unsigned i = 0; i < TouchQueue::capacity + 8; ++i)
      assert(queue.push(first, {{{true, 0.5f, 0.5f}, {true, 0.25f, 0.25f}}, i}));
    assert(queue.push(first, {}));
    for (unsigned i = 0; i + 1 < TouchQueue::capacity; ++i) {
      assert(queue.pop(frame) && frame.finger[0].down && frame.finger[1].down);
      assert(frame.time_ns == i);
    }
    assert(queue.pop(frame) && !frame.finger[0].down && !frame.finger[1].down);
    assert(!queue.pop(frame));
    assert(queue.push(first, {}) && queue.pop(frame));  // shift the next wrap
  }
  assert(queue.push(first, {}));
  int second = queue.attach(12);
  int wakes = 0;
  auto wake = [&] { ++wakes; };
  assert(first != second && !queue.pop(frame));
  assert(!queue.push(first, {}) && !queue.detach(first, wake));
  assert(!queue.release_process(11, wake) && wakes == 0);
  assert(queue.push(second, {}) && queue.pop(frame));
  assert(queue.push(second, {}) && queue.detach(second, wake));
  assert(!queue.release_process(12, wake) && wakes == 1);
  assert(!queue.pop(frame) && !queue.push(second, {}));

  // HID touchscreen descriptor reported by the 1920x1080 TV receiver.
  static constexpr uint8_t bytes[] = {
      0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01, 0x05, 0x0d, 0x09, 0x22, 0xa1, 0x02,
      0x09, 0x38, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, 0x15, 0x00, 0x25, 0x01,
      0x09, 0x33, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02, 0x95, 0x07, 0x81, 0x03,
      0x05, 0x01, 0x26, 0x80, 0x07, 0x09, 0x30, 0x75, 0x10, 0x95, 0x01, 0x81,
      0x02, 0x26, 0x38, 0x04, 0x09, 0x31, 0x81, 0x02, 0xc0, 0x05, 0x0d, 0x09,
      0x22, 0xa1, 0x02, 0x09, 0x38, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02, 0x15,
      0x00, 0x25, 0x01, 0x09, 0x33, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02, 0x95,
      0x07, 0x81, 0x03, 0x05, 0x01, 0x26, 0x80, 0x07, 0x09, 0x30, 0x75, 0x10,
      0x95, 0x01, 0x81, 0x02, 0x26, 0x38, 0x04, 0x09, 0x31, 0x81, 0x02, 0xc0,
      0xc0,
  };
  static_assert(sizeof bytes == 109);
  std::string descriptor(reinterpret_cast<const char*>(bytes), sizeof bytes);
  TouchLayout layout;
  assert(parse_descriptor(descriptor, &layout));
  assert(layout.width == 1920 && layout.height == 1080);
  assert(!parse_descriptor(descriptor, nullptr));
  assert(!parse_descriptor(descriptor + 'x', &layout));
  for (size_t i = 0; i < descriptor.size(); ++i) {
    assert(!parse_descriptor(std::string_view(descriptor).substr(0, i), &layout));
    descriptor[i] ^= 1;  // Every item matters, including matching maxima.
    assert(!parse_descriptor(descriptor, &layout));
    descriptor[i] ^= 1;
  }
  assert(layout.width == 1920 && layout.height == 1080);
  Contact contacts[2]{};
  std::string report("\x00\x01\xa5\x06\xb2\x01\x01\x00\x00\x00\x00\x00", 12);
  assert(decode_report(layout, report, contacts));
  assert(contacts[0].down && contacts[0].x == 1701.f / 1920 && contacts[0].y == 434.f / 1080);
  assert(!contacts[1].down);
  report.assign("\x00\x01\xc0\x03\x1c\x02\x01\x01\x80\x07\x38\x04", 12);
  assert(decode_report(layout, report, contacts));
  assert(contacts[0].down && contacts[0].x == .5f && contacts[0].y == .5f);
  assert(contacts[1].down && contacts[1].x == 1 && contacts[1].y == 1);
  report[1] = 0;
  assert(!decode_report({}, report, contacts));
  assert(!decode_report(layout, report + 'x', contacts));
  for (size_t i = 0; i < report.size(); ++i)
    assert(!decode_report(layout, std::string_view(report).substr(0, i), contacts));
  for (int i : {0, 6, 7, 8, 10}) {  // wrong slot, nonzero padding or beyond X/Y maximum
    std::string bad = report;
    ++bad[i];
    assert(!decode_report(layout, bad, contacts));
    assert(contacts[0].down && contacts[1].down);
  }
  assert(decode_report(layout, report, contacts) && !contacts[0].down && contacts[1].down);
  for (int i : {39, 90}) {
    descriptor[i] = 0;
    descriptor[i + 1] = 5;
  }
  assert(parse_descriptor(descriptor, &layout) && layout.width == 1280);
  descriptor[40] = descriptor[91] = 0;
  assert(!parse_descriptor(descriptor, &layout));

  // Steering-wheel / console physical buttons & rotary dial HID parser tests.
  assert(accepts_button_device(producer, "AirPlay", true));
  assert(!accepts_button_device("/usr/bin/other", "AirPlay", true));
  assert(!accepts_button_device(producer, "USB", true));
  assert(!accepts_button_device(producer, "AirPlay", false));

  // Must not misclassify the Digitizer touchscreen descriptor as a button device.
  ButtonLayout blayout{};
  assert(!parse_button_descriptor(std::string(reinterpret_cast<const char*>(bytes), sizeof bytes), &blayout));

  // Multi-report CarPlay steering wheel + telephony + rotary dial descriptor:
  // Report ID 1: Consumer (Play/Pause 0xCD, Next 0xB5, Prev 0xB6, Siri 0xCF, AC Home 0x223, AC Back 0x224) + 2 pad bits
  // Report ID 2: Telephony (Hook Switch 0x20, Drop 0x26, Phone Mute 0x2F) + 5 pad bits
  // Report ID 3: Generic Desktop D-Pad (Select 0x8D, Up 0x90, Down 0x91, Left 0x8F, Right 0x8E) + 3 pad bits + signed 8-bit Dial (0x37)
  static constexpr uint8_t wheel_desc[] = {
      // Collection 1: Consumer Control (Report ID 1)
      0x05, 0x0c,        // Usage Page (Consumer)
      0x09, 0x01,        // Usage (Consumer Control)
      0xa1, 0x01,        // Collection (Application)
      0x85, 0x01,        //   Report ID (1)
      0x15, 0x00, 0x25, 0x01,
      0x75, 0x01, 0x95, 0x06,
      0x09, 0xcd,        //   Play/Pause
      0x09, 0xb5,        //   Scan Next Track
      0x09, 0xb6,        //   Scan Previous Track
      0x09, 0xcf,        //   Voice Command (Siri)
      0x0a, 0x23, 0x02,  //   AC Home
      0x0a, 0x24, 0x02,  //   AC Back
      0x81, 0x02,        //   Input (Data, Var, Abs)
      0x75, 0x02, 0x95, 0x01,
      0x81, 0x03,        //   Input (Const)
      0xc0,              // End Collection
      // Collection 2: Telephony (Report ID 2)
      0x05, 0x0b,        // Usage Page (Telephony)
      0x09, 0x01,        // Usage (Phone)
      0xa1, 0x01,
      0x85, 0x02,        //   Report ID (2)
      0x75, 0x01, 0x95, 0x03,
      0x09, 0x20,        //   Hook Switch
      0x09, 0x26,        //   Drop
      0x09, 0x2f,        //   Phone Mute
      0x81, 0x02,
      0x75, 0x05, 0x95, 0x01,
      0x81, 0x03,
      0xc0,
      // Collection 3: Generic Desktop D-Pad + Rotary Dial (Report ID 3)
      0x05, 0x01,        // Usage Page (Generic Desktop)
      0x09, 0x08,        // Usage (Multi-axis Controller)
      0xa1, 0x01,
      0x85, 0x03,        //   Report ID (3)
      0x75, 0x01, 0x95, 0x05,
      0x09, 0x8d,        //   System Menu Select
      0x09, 0x90,        //   System Menu Up
      0x09, 0x91,        //   System Menu Down
      0x09, 0x8f,        //   System Menu Left
      0x09, 0x8e,        //   System Menu Right
      0x81, 0x02,
      0x75, 0x03, 0x95, 0x01,
      0x81, 0x03,
      0x15, 0x81, 0x25, 0x7f,
      0x75, 0x08, 0x95, 0x01,
      0x09, 0x37,        //   Dial (Relative)
      0x81, 0x06,        //   Input (Data, Var, Rel)
      0xc0,
  };
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(wheel_desc), sizeof wheel_desc), &blayout));
  assert(blayout.uses_report_ids && blayout.field_count == 15 && blayout.report_count == 3);
  assert(blayout.expected_bytes(1) == 2 && blayout.expected_bytes(2) == 2 && blayout.expected_bytes(3) == 3);

  ButtonState bstate{};
  KeyEdge edges[32]{};
  size_t edge_count = 0;

  // Press Siri (bit 3) + AC Home (bit 4) on Report ID 1.
  assert(decode_button_report(blayout, bstate, std::string_view("\x01\x18", 2), edges, edge_count));
  assert(edge_count == 2 && edges[0].page == 0x0c && edges[0].usage == 0xcf && edges[0].down);
  assert(edges[1].page == 0x0c && edges[1].usage == 0x223 && edges[1].down);
  // Repeating the same report produces zero duplicate edges.
  assert(decode_button_report(blayout, bstate, std::string_view("\x01\x18", 2), edges, edge_count));
  assert(edge_count == 0);
  // Release Siri, keep AC Home down.
  assert(decode_button_report(blayout, bstate, std::string_view("\x01\x10", 2), edges, edge_count));
  assert(edge_count == 1 && edges[0].page == 0x0c && edges[0].usage == 0xcf && !edges[0].down);

  // Telephony Hook Switch on Report ID 2.
  assert(decode_button_report(blayout, bstate, std::string_view("\x02\x01", 2), edges, edge_count));
  assert(edge_count == 1 && edges[0].page == 0x0b && edges[0].usage == 0x20 && edges[0].down);

  // Rotary dial +2 steps right (Report ID 3, buttons=0, dial=+2) -> 2 down/up pulses of 0x01/0x8E.
  assert(decode_button_report(blayout, bstate, std::string_view("\x03\x00\x02", 3), edges, edge_count));
  assert(edge_count == 4 && edges[0].page == 0x01 && edges[0].usage == 0x8e && edges[0].down && !edges[1].down);
  // Rotary dial -1 step left -> 1 down/up pulse of 0x01/0x8F.
  assert(decode_button_report(blayout, bstate, std::string_view("\x03\x00\xff", 3), edges, edge_count));
  assert(edge_count == 2 && edges[0].page == 0x01 && edges[0].usage == 0x8f && edges[0].down && !edges[1].down);

  // Reject wrong report lengths and unknown report IDs.
  assert(!decode_button_report(blayout, bstate, std::string_view("\x01", 1), edges, edge_count));
  assert(!decode_button_report(blayout, bstate, std::string_view("\x09\x00", 2), edges, edge_count));

  // Unplug / terminate releases all still-pressed buttons (AC Home + Hook Switch).
  release_all_buttons(blayout, bstate, edges, edge_count);
  assert(edge_count == 2 && bstate.pressed_mask == 0);
  assert(edges[0].page == 0x0c && edges[0].usage == 0x223 && !edges[0].down);
  assert(edges[1].page == 0x0b && edges[1].usage == 0x20 && !edges[1].down);

  // OEM factory CarPlay single-touch descriptor (Report ID 1, Tip Switch 0x42, In Range 0x32, 16-bit X/Y).
  static constexpr uint8_t oem_single_touch[] = {
      0x05, 0x0d,        // Usage Page (Digitizer)
      0x09, 0x04,        // Usage (Touch Screen)
      0xa1, 0x01,        // Collection (Application)
      0x85, 0x01,        //   Report ID (1)
      0x09, 0x22,        //   Usage (Finger)
      0xa1, 0x02,        //   Collection (Logical)
      0x09, 0x42,        //     Usage (Tip Switch)
      0x09, 0x32,        //     Usage (In Range)
      0x15, 0x00, 0x25, 0x01,
      0x75, 0x01, 0x95, 0x02,
      0x81, 0x02,        //     Input (Data, Var, Abs)
      0x75, 0x06, 0x95, 0x01,
      0x81, 0x03,        //     Input (Const)
      0x05, 0x01,        //     Usage Page (Generic Desktop)
      0x15, 0x00, 0x26, 0xa0, 0x05,  // Logical Max 1440
      0x75, 0x10, 0x95, 0x01,
      0x09, 0x30,        //     Usage (X)
      0x81, 0x02,
      0x26, 0x1c, 0x02,  //     Logical Max 540
      0x09, 0x31,        //     Usage (Y)
      0x81, 0x02,
      0xc0,              //   End Collection
      0xc0,              // End Collection
  };
  TouchLayout oem_layout{};
  assert(parse_descriptor(
      std::string_view(reinterpret_cast<const char*>(oem_single_touch), sizeof oem_single_touch),
      &oem_layout));
  assert(oem_layout.uses_report_ids && oem_layout.report_id == 1 && oem_layout.report_bytes == 6);
  assert(oem_layout.slot_count == 1 && oem_layout.width == 1440 && oem_layout.height == 540);
  Contact oem_contacts[kMaxTouchSlots]{};
  uint8_t oem_mask = 0;
  bool oem_serial = false;
  // Report ID 1, tip+range=0x03, x=720 (0x02d0), y=270 (0x010e)
  assert(decode_report_contacts(oem_layout, std::string_view("\x01\x03\xd0\x02\x0e\x01", 6),
                                oem_contacts, oem_mask, oem_serial));
  assert(!oem_serial && oem_mask == 1 && oem_contacts[0].down);
  assert(oem_contacts[0].x == 0.5f && oem_contacts[0].y == 0.5f);
  // Lift (tip=0, in_range=1 -> down=false)
  assert(decode_report_contacts(oem_layout, std::string_view("\x01\x02\xd0\x02\x0e\x01", 6),
                                oem_contacts, oem_mask, oem_serial));
  assert(!oem_contacts[0].down);

  // OEM rotary knob with Button 1 (0x09/0x01 -> Consumer Menu Pick 0x0C/0x41), Wheel (0x01/0x38), Hat Switch (0x01/0x39).
  static constexpr uint8_t oem_knob[] = {
      0x05, 0x01, 0x09, 0x08, 0xa1, 0x01,
      0x05, 0x09, 0x19, 0x01, 0x29, 0x01, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x05, 0x01, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x75, 0x04, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x03, 0x95, 0x01, 0x81, 0x03,
      0x09, 0x38, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x06,
      0xc0,
  };
  ButtonLayout knob_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(oem_knob), sizeof oem_knob), &knob_layout));
  ButtonState knob_state{};
  ScrollDelta scroll{};
  // Button 1 down (bit0=1), Hat=0 (Up, bits 1..4 = 0), Wheel=+3
  assert(decode_button_report_ex(knob_layout, knob_state, std::string_view("\x01\x03", 2),
                                 edges, edge_count, &scroll));
  assert(scroll.y == 3 && scroll.z == 0);
  assert(edge_count == 2 && edges[0].page == 0x0c && edges[0].usage == 0x41 && edges[0].down);
  assert(edges[1].page == 0x01 && edges[1].usage == 0x90 && edges[1].down);

  // OEM steering wheel & console descriptor using:
  // - 8-bit boolean button (Consumer AC Back 0x0224)
  // - 16-bit Consumer Control Array (up to 2 simultaneous usages, e.g. Menu Pick 0x41, Siri 0xCF)
  // - Signed 8-bit X/Y 4-way joystick axes (-1/0/+1 -> D-Pad Up/Down/Right/Left)
  // - 4-bit signed relative Dial (0x01/0x37) + 4-bit padding
  static constexpr uint8_t oem_rich_ctrl[] = {
      0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01,
      // 8-bit boolean button: AC Back (0x0224)
      0x0a, 0x24, 0x02, 0x15, 0x00, 0x25, 0x01, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
      // Consumer Array: 2 x 16-bit
      0x15, 0x00, 0x26, 0xff, 0x02, 0x19, 0x00, 0x2a, 0xff, 0x02, 0x75, 0x10, 0x95, 0x02, 0x81, 0x00,
      // Signed 8-bit X (0x30) and Y (0x31) joystick axes (-1..+1)
      0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0xff, 0x25, 0x01, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02,
      // 4-bit signed relative Dial (0x37) + 4-bit constant pad
      0x09, 0x37, 0x15, 0xf8, 0x25, 0x07, 0x75, 0x04, 0x95, 0x01, 0x81, 0x06,
      0x75, 0x04, 0x95, 0x01, 0x81, 0x03,
      0xc0,
  };
  ButtonLayout rich_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(oem_rich_ctrl), sizeof oem_rich_ctrl),
      &rich_layout));
  assert(rich_layout.expected_bytes(0) == 8);
  ButtonState rich_state{};
  // Press 8-bit AC Back=1, Array=[0x00cf (Siri), 0x0041 (Menu Pick)], X=+1 (Right), Y=-1 (Up), Dial=-2 (0x0e in 4-bit)
  static constexpr uint8_t rich_pkt1[8] = {0x01, 0xcf, 0x00, 0x41, 0x00, 0x01, 0xff, 0x0e};
  assert(decode_button_report_ex(rich_layout, rich_state,
                                 std::string_view(reinterpret_cast<const char*>(rich_pkt1), sizeof rich_pkt1),
                                 edges, edge_count, &scroll));
  assert(scroll.x == 0 && scroll.y == 0 && scroll.z == -2);
  assert(edge_count == 5);
  assert(edges[0].page == 0x0c && edges[0].usage == 0x224 && edges[0].down);
  assert(edges[1].page == 0x01 && edges[1].usage == 0x90 && edges[1].down);  // Up (-Y)
  assert(edges[2].page == 0x01 && edges[2].usage == 0x92 && edges[2].down);  // Right (+X)
  assert(edges[3].page == 0x0c && edges[3].usage == 0xcf && edges[3].down);  // Siri
  assert(edges[4].page == 0x0c && edges[4].usage == 0x41 && edges[4].down);  // Menu Pick
  // Release Menu Pick only, keep Siri + AC Back + axes, then verify release_all_buttons cleans everything.
  static constexpr uint8_t rich_pkt2[8] = {0x01, 0xcf, 0x00, 0x00, 0x00, 0x01, 0xff, 0x00};
  assert(decode_button_report_ex(rich_layout, rich_state,
                                 std::string_view(reinterpret_cast<const char*>(rich_pkt2), sizeof rich_pkt2),
                                 edges, edge_count, &scroll));
  assert(scroll.z == 0 && edge_count == 1);
  assert(edges[0].page == 0x0c && edges[0].usage == 0x41 && !edges[0].down);
  release_all_buttons(rich_layout, rich_state, edges, edge_count);
  assert(edge_count == 4 && rich_state.pressed_mask == 0 && rich_state.axis_dir_mask == 0 &&
         !rich_state.has_array_pressed());

  // BMW-style signed 8-bit (-127..+127) X/Y joystick axes: ignore small analog zero-drift
  // (|v| < 15) while triggering cleanly on >= 15 and full deflection (+/-127).
  static constexpr uint8_t bmw_axes_ctrl[] = {
      0x05, 0x01, 0x09, 0x08, 0xa1, 0x01,
      0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02,
      0xc0,
  };
  ButtonLayout bmw_axes_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(bmw_axes_ctrl), sizeof bmw_axes_ctrl),
      &bmw_axes_layout));
  ButtonState bmw_axes_state{};
  // Small drift (+3, -5) must stay in the deadzone.
  assert(decode_button_report_ex(bmw_axes_layout, bmw_axes_state, std::string_view("\x03\xfb", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 0);
  // Intentional deflection (X=+16 -> Right, Y=-127 -> Up).
  assert(decode_button_report_ex(bmw_axes_layout, bmw_axes_state, std::string_view("\x10\x81", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 2);
  assert(edges[0].page == 0x01 && edges[0].usage == 0x90 && edges[0].down);  // Up
  assert(edges[1].page == 0x01 && edges[1].usage == 0x92 && edges[1].down);  // Right
  // Return near center (+2, -2) releases both directions.
  assert(decode_button_report_ex(bmw_axes_layout, bmw_axes_state, std::string_view("\x02\xfe", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 2 && !edges[0].down && !edges[1].down);

  // Unsigned 0..255 joystick axes (Logical Min 0, Logical Max 0xFF encoded as 1-byte 0x25 0xFF).
  static constexpr uint8_t unsigned_axes_ctrl[] = {
      0x05, 0x01, 0x09, 0x08, 0xa1, 0x01,
      0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x25, 0xff, 0x75, 0x08, 0x95, 0x02, 0x81, 0x02,
      0xc0,
  };
  ButtonLayout uaxes_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(unsigned_axes_ctrl), sizeof unsigned_axes_ctrl),
      &uaxes_layout));
  assert(uaxes_layout.field_count == 2 && uaxes_layout.fields[0].logical_min == 0 &&
         uaxes_layout.fields[0].logical_max == 255);
  ButtonState uaxes_state{};
  // Center (128, 128) -> neutral.
  assert(decode_button_report_ex(uaxes_layout, uaxes_state, std::string_view("\x80\x80", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 0);
  // Left (X=10) + Down (Y=240).
  assert(decode_button_report_ex(uaxes_layout, uaxes_state, std::string_view("\x0a\xf0", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 2);
  assert(edges[0].page == 0x01 && edges[0].usage == 0x91 && edges[0].down);  // Down
  assert(edges[1].page == 0x01 && edges[1].usage == 0x93 && edges[1].down);  // Left

  // Non-identity Consumer Array mapping (explicit usage list with Logical Min 1..3)
  // and two independent Consumer Array groups on separate Report IDs.
  static constexpr uint8_t dual_array_ctrl[] = {
      0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01,
      // Report ID 1: explicit usage list (1->Play/Pause 0xCD, 2->Next 0xB5, 3->Siri 0xCF)
      0x85, 0x01,
      0x15, 0x01, 0x25, 0x03,
      0x09, 0xcd, 0x09, 0xb5, 0x09, 0xcf,
      0x75, 0x08, 0x95, 0x01, 0x81, 0x00,
      // Report ID 2: offset usage range (1..3 -> 0xB5..0xB7: Next, Prev, Stop)
      0x85, 0x02,
      0x15, 0x01, 0x25, 0x03,
      0x19, 0xb5, 0x29, 0xb7,
      0x75, 0x08, 0x95, 0x01, 0x81, 0x00,
      0xc0,
  };
  ButtonLayout dual_arr_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(dual_array_ctrl), sizeof dual_array_ctrl),
      &dual_arr_layout));
  assert(dual_arr_layout.array_group_count == 2);
  ButtonState dual_arr_state{};
  // Report ID 1 selector 3 -> Siri (0xCF), not raw usage 3!
  assert(decode_button_report_ex(dual_arr_layout, dual_arr_state, std::string_view("\x01\x03", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].page == 0x0c && edges[0].usage == 0xcf && edges[0].down);
  // Report ID 2 empty (selector 0 < lmin 1) must NOT release Siri held on Report ID 1!
  assert(decode_button_report_ex(dual_arr_layout, dual_arr_state, std::string_view("\x02\x00", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 0);
  // Report ID 2 selector 2 -> Scan Previous Track (0xB6), Siri still held.
  assert(decode_button_report_ex(dual_arr_layout, dual_arr_state, std::string_view("\x02\x02", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].page == 0x0c && edges[0].usage == 0xb6 && edges[0].down);
  // Shared usage union: press Next (0xB5) on Report ID 2 (releases 0xB6), and also on Report ID 1 (releases 0xCF).
  assert(decode_button_report_ex(dual_arr_layout, dual_arr_state, std::string_view("\x02\x01", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 2 && !edges[0].down && edges[0].usage == 0xb6 && edges[1].down && edges[1].usage == 0xb5);
  assert(decode_button_report_ex(dual_arr_layout, dual_arr_state, std::string_view("\x01\x02", 2),
                                 edges, edge_count, &scroll));
  // 0xB5 is already held by group 2, so only 0xCF releases (no duplicate 0xB5 down).
  assert(edge_count == 1 && !edges[0].down && edges[0].usage == 0xcf);
  // Releasing Report ID 1 leaves 0xB5 held by Report ID 2.
  assert(decode_button_report_ex(dual_arr_layout, dual_arr_state, std::string_view("\x01\x00", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 0);
  release_all_buttons(dual_arr_layout, dual_arr_state, edges, edge_count);
  assert(edge_count == 1 && !edges[0].down && edges[0].usage == 0xb5 && !dual_arr_state.has_array_pressed());

  // Reject a Consumer Array descriptor with no Usage list or Usage Minimum/Maximum mapping.
  static constexpr uint8_t unmapped_array_ctrl[] = {
      0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01,
      0x15, 0x00, 0x25, 0x10, 0x75, 0x08, 0x95, 0x01, 0x81, 0x00,
      0xc0,
  };
  ButtonLayout bad_arr_layout{};
  assert(!parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(unmapped_array_ctrl), sizeof unmapped_array_ctrl),
      &bad_arr_layout));

  // Serial / split-frame multi-touch with arbitrary Contact IDs (1 and 6 must not collide),
  // Contact Count == 0 continuation packets, single-finger lift, and full-snapshot queue overflow.
  static constexpr uint8_t serial_mt[] = {
      0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01,
      0x09, 0x22, 0xa1, 0x02,
      0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,  // Tip (bit 0)
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,                                      // Pad (bits 1..7)
      0x09, 0x51, 0x15, 0x00, 0x25, 0xff, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,  // Contact ID (byte 1)
      0x05, 0x01, 0x15, 0x00, 0x26, 0xe8, 0x03, 0x75, 0x10, 0x95, 0x01,
      0x09, 0x30, 0x81, 0x02,                                                  // X (bytes 2..3, 0..1000)
      0x09, 0x31, 0x81, 0x02,                                                  // Y (bytes 4..5, 0..1000)
      0xc0,
      0x05, 0x0d, 0x09, 0x54, 0x15, 0x00, 0x25, 0x0a, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,  // Contact Count (byte 6)
      0xc0,
  };
  TouchLayout serial_layout{};
  assert(parse_descriptor(
      std::string_view(reinterpret_cast<const char*>(serial_mt), sizeof serial_mt), &serial_layout));
  assert(serial_layout.serial_contacts && serial_layout.report_bytes == 7 &&
         serial_layout.width == 1000 && serial_layout.height == 1000);
  TouchTracker tracker{};
  auto make_serial = [](uint8_t tip, uint8_t cid, uint16_t x, uint16_t y, uint8_t cc) {
    char buf[7] = {static_cast<char>(tip), static_cast<char>(cid),
                   static_cast<char>(x & 0xff), static_cast<char>(x >> 8),
                   static_cast<char>(y & 0xff), static_cast<char>(y >> 8),
                   static_cast<char>(cc)};
    return std::string(buf, sizeof buf);
  };
  Contact tracked[kMaxTouchSlots]{};
  // Frame 1: cc=2 -> Contact ID 1 down, then continuation cc=0 -> Contact ID 6 down.
  assert(tracker.decode(serial_layout, make_serial(1, 1, 200, 300, 2), tracked));
  assert(tracked[0].down && !tracked[1].down && tracker.find_slot(1) == 0);
  // Continuation packet has cc=0; must NOT lift Contact ID 1, and ID 6 must get slot 1 (not 6 % 5 == 1 collision with ID 1!).
  assert(tracker.decode(serial_layout, make_serial(1, 6, 800, 700, 0), tracked));
  assert(tracked[0].down && tracked[1].down);
  assert(tracker.find_slot(1) == 0 && tracker.find_slot(6) == 1);
  assert(tracked[0].x == 0.2f && tracked[1].x == 0.8f);
  // Frame 2: lift Contact ID 1 in first packet, keep Contact ID 6 down in cc=0 continuation.
  assert(tracker.decode(serial_layout, make_serial(0, 1, 200, 300, 2), tracked));
  assert(!tracked[0].down && tracked[1].down && tracker.find_slot(1) == -1);
  assert(tracker.decode(serial_layout, make_serial(1, 6, 850, 700, 0), tracked));
  assert(!tracked[0].down && tracked[1].down && tracked[1].x == 0.85f);
  // New Contact ID 11 reuses freed slot 0 without colliding with active Contact ID 6 (slot 1).
  assert(tracker.decode(serial_layout, make_serial(1, 11, 500, 500, 2), tracked));
  assert(tracker.decode(serial_layout, make_serial(1, 6, 850, 700, 0), tracked));
  assert(tracker.find_slot(11) == 0 && tracker.find_slot(6) == 1 && tracked[0].down && tracked[1].down);
  // Verify full-snapshot overflow into TouchQueue preserves finger 11 lift while finger 6 moves.
  TouchQueue mtq{};
  int mt_src = mtq.attach(77);
  for (unsigned i = 0; i < TouchQueue::capacity + 10; ++i) {
    TouchFrame tf{};
    assert(tracker.decode(serial_layout, make_serial(1, 11, 500, 500, 2), tf.finger));
    assert(mtq.push(mt_src, tf));
    assert(tracker.decode(serial_layout, make_serial(1, 6, static_cast<uint16_t>(600 + i), 700, 0), tf.finger));
    assert(mtq.push(mt_src, tf));
  }
  // Lift ID 11 (slot 0) and keep ID 6 (slot 1) at 900.
  {
    TouchFrame tf{};
    assert(tracker.decode(serial_layout, make_serial(0, 11, 500, 500, 2), tf.finger));
    assert(mtq.push(mt_src, tf));
    assert(tracker.decode(serial_layout, make_serial(1, 6, 900, 700, 0), tf.finger));
    assert(mtq.push(mt_src, tf));
  }
  TouchFrame last_tf{};
  while (mtq.pop(frame)) last_tf = frame;
  assert(!last_tf.finger[0].down && last_tf.finger[1].down && last_tf.finger[1].x == 0.9f);
  // Non-continuation cc=0 with tip=0 lifts remaining fingers.
  assert(tracker.decode(serial_layout, make_serial(0, 0, 0, 0, 0), tracked));
  for (size_t i = 0; i < kMaxTouchSlots; ++i) assert(!tracked[i].down);

  // Parallel multi-touch: Contact ID 1 lifting and Contact ID 6 starting in the SAME report
  // must NOT reuse ID 1's just-released slot (so both the lift of slot 0 and down of slot 1
  // are visible as distinct touches). When all 5 slots are full, reusing a just-released slot
  // sets restart_mask so delivery emits an explicit lift before the new down.
  static constexpr uint8_t parallel_2slot[] = {
      0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01,
      // Finger 0
      0x09, 0x22, 0xa1, 0x02,
      0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
      0x09, 0x51, 0x15, 0x00, 0x25, 0xff, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
      0x05, 0x01, 0x15, 0x00, 0x26, 0xe8, 0x03, 0x75, 0x10, 0x95, 0x01,
      0x09, 0x30, 0x81, 0x02, 0x09, 0x31, 0x81, 0x02,
      0xc0,
      // Finger 1
      0x05, 0x0d, 0x09, 0x22, 0xa1, 0x02,
      0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
      0x09, 0x51, 0x15, 0x00, 0x25, 0xff, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
      0x05, 0x01, 0x15, 0x00, 0x26, 0xe8, 0x03, 0x75, 0x10, 0x95, 0x01,
      0x09, 0x30, 0x81, 0x02, 0x09, 0x31, 0x81, 0x02,
      0xc0,
      0xc0,
  };
  TouchLayout par_layout{};
  assert(parse_descriptor(
      std::string_view(reinterpret_cast<const char*>(parallel_2slot), sizeof parallel_2slot), &par_layout));
  assert(par_layout.slot_count == 2 && par_layout.report_bytes == 12);
  auto make_par = [](uint8_t t0, uint8_t id0, uint16_t x0, uint16_t y0,
                     uint8_t t1, uint8_t id1, uint16_t x1, uint16_t y1) {
    char buf[12] = {
        static_cast<char>(t0), static_cast<char>(id0),
        static_cast<char>(x0 & 0xff), static_cast<char>(x0 >> 8),
        static_cast<char>(y0 & 0xff), static_cast<char>(y0 >> 8),
        static_cast<char>(t1), static_cast<char>(id1),
        static_cast<char>(x1 & 0xff), static_cast<char>(x1 >> 8),
        static_cast<char>(y1 & 0xff), static_cast<char>(y1 >> 8),
    };
    return std::string(buf, sizeof buf);
  };
  TouchTracker ptracker{};
  uint8_t rmask = 0;
  // ID 1 starts at slot 0.
  assert(ptracker.decode(par_layout, make_par(1, 1, 500, 500, 0, 0, 0, 0), tracked, &rmask));
  assert(ptracker.find_slot(1) == 0 && tracked[0].down && !tracked[1].down && rmask == 0);
  // Same packet: ID 1 lifts (slot 0) AND ID 6 starts at the exact same coordinates (500, 500).
  // ID 6 must get slot 1 so slot 0 visibly lifts while slot 1 starts down!
  assert(ptracker.decode(par_layout, make_par(0, 1, 500, 500, 1, 6, 500, 500), tracked, &rmask));
  assert(!tracked[0].down && tracked[1].down && ptracker.find_slot(1) == -1 && ptracker.find_slot(6) == 1 && rmask == 0);
  // Consecutive replacement alternating back to slot 0: ID 6 lifts from slot 1 and ID 7 starts in slot 0.
  assert(ptracker.decode(par_layout, make_par(0, 6, 500, 500, 1, 7, 500, 500), tracked, &rmask));
  assert(tracked[0].down && !tracked[1].down && ptracker.find_slot(6) == -1 && ptracker.find_slot(7) == 0 && rmask == 0);
  // Lift ID 7 and start ID 6 again in slot 1 to continue the saturation test below.
  assert(ptracker.decode(par_layout, make_par(0, 7, 500, 500, 1, 6, 500, 500), tracked, &rmask));
  assert(!tracked[0].down && tracked[1].down && ptracker.find_slot(7) == -1 && ptracker.find_slot(6) == 1 && rmask == 0);
  // Saturate all 5 slots (IDs 6, 2, 3, 4, 5), then lift ID 6 and start ID 9 in one packet:
  // forced reuse of slot 1 must set restart_mask bit 1.
  assert(ptracker.decode(par_layout, make_par(1, 2, 100, 100, 1, 3, 200, 200), tracked, &rmask));
  assert(ptracker.decode(par_layout, make_par(1, 4, 300, 300, 1, 5, 400, 400), tracked, &rmask));
  assert(ptracker.find_slot(6) == 1 && ptracker.find_slot(5) >= 0);
  assert(ptracker.decode(par_layout, make_par(0, 6, 500, 500, 1, 9, 500, 500), tracked, &rmask));
  assert((rmask & (1u << 1)) != 0 && tracked[1].down && ptracker.find_slot(9) == 1);

  // Parallel descriptor without Contact Count: a zero-filled leading unused slot
  // (tip=0, id=0) followed by an active contact with ID 0 in the second slot must
  // NOT spuriously release or reallocate ID 0 on repeated reports.
  TouchTracker lead_zero_tracker{};
  assert(lead_zero_tracker.decode(par_layout, make_par(0, 0, 0, 0, 1, 0, 500, 500), tracked, &rmask));
  assert(lead_zero_tracker.find_slot(0) == 0 && tracked[0].down && !tracked[1].down && rmask == 0);
  assert(lead_zero_tracker.decode(par_layout, make_par(0, 0, 0, 0, 1, 0, 500, 500), tracked, &rmask));
  assert(lead_zero_tracker.find_slot(0) == 0 && tracked[0].down && !tracked[1].down && rmask == 0);
  assert(lead_zero_tracker.decode(par_layout, make_par(0, 0, 0, 0, 1, 0, 520, 500), tracked, &rmask));
  assert(lead_zero_tracker.find_slot(0) == 0 && tracked[0].down && tracked[0].x == 0.52f &&
         !tracked[1].down && rmask == 0);
  // Real release when both slots have tip=0.
  assert(lead_zero_tracker.decode(par_layout, make_par(0, 0, 0, 0, 0, 0, 520, 500), tracked, &rmask));
  assert(lead_zero_tracker.find_slot(0) == -1 && !tracked[0].down && !tracked[1].down && rmask == 0);

  // ControlQueue unit tests: atomic push_batch, overflow rejection, teardown reserve preserving
  // a surviving connection's key-up at the head of a saturated non-scroll ring, multi-connection
  // refs, generation isolation, and crash-safe wake ordering.
  ControlQueue cq{};
  bool is_first = false;
  int gen1 = cq.attach(100, &is_first);
  assert(is_first && gen1 > 0 && cq.refs == 1);
  int src1 = cq.publish();
  assert(src1 > 0 && cq.is_owner(gen1));
  // Put a surviving connection's key-up at the head of a saturated 64-slot non-scroll ring.
  ControlEvent survivor_up{gen1, 1, 0x0c, 0xcd, false, false, 0, 0, 0};
  assert(cq.push_batch(gen1, &survivor_up, 1));
  for (unsigned i = 1; i < ControlQueue::kNormalCapacity - 1; ++i) {
    ControlEvent k{gen1, i + 1, 0x0c, static_cast<uint16_t>(0x100 + i), true, false, 0, 0, 0};
    assert(cq.push_batch(gen1, &k, 1));
  }
  ControlEvent two_keys[2] = {
      {gen1, 100, 0x0c, 0xcf, true, false, 0, 0, 0},
      {gen1, 100, 0x0c, 0x41, true, false, 0, 0, 0},
  };
  assert(!cq.push_batch(gen1, two_keys, 2));
  assert(cq.count == ControlQueue::kNormalCapacity - 1);  // neither item written
  // Fill the final normal slot so all 64 normal slots hold non-scroll key events.
  assert(cq.push_batch(gen1, &two_keys[0], 1));
  assert(cq.count == ControlQueue::kNormalCapacity);
  // Second connection in same process increments refs without resetting queue.
  int gen1b = cq.attach(100, &is_first);
  assert(!is_first && gen1b == gen1 && cq.refs == 2);
  // Teardown of one sibling against the saturated non-scroll ring uses teardown reserve and
  // MUST preserve survivor_up at the head untouched!
  ControlEvent key_ups[2] = {
      {gen1, 0, 0x0c, 0xcf, false, false, 0, 0, 0},
      {gen1, 0, 0x0c, 0x41, false, false, 0, 0, 0},
  };
  assert(cq.push_batch(gen1, key_ups, 2, /*teardown=*/true));
  assert(cq.count == ControlQueue::kNormalCapacity + 2);
  ControlEvent head_ev{};
  assert(cq.pop(head_ev) && !head_ev.is_scroll && head_ev.page == 0x0c && head_ev.usage == 0xcd && !head_ev.down);
  int cwakes = 0;
  bool was_last = true;
  assert(cq.detach(gen1, [&] { ++cwakes; }, &was_last));
  assert(!was_last && cwakes == 0 && cq.refs == 1 && cq.is_owner(gen1));
  // Closing final connection clears events, wakes, then clears producer_pid.
  int pid_during_wake = 0;
  assert(cq.detach(gen1, [&] {
    pid_during_wake = cq.producer_pid;
    assert(cq.source == 0 && cq.owner_gen == 0 && cq.count == 0);
    ++cwakes;
  }, &was_last));
  assert(was_last && pid_during_wake == 100 && cq.producer_pid == 0 && cwakes == 1);
  assert(!cq.is_owner(gen1) && !cq.push_batch(gen1, key_ups, 1));
  // New owner gets a distinct generation and cannot be detached by old gen1.
  int gen2 = cq.attach(101, &is_first);
  assert(is_first && gen2 != gen1 && cq.publish() > src1);
  assert(!cq.detach(gen1, [&] { ++cwakes; }));
  assert(cq.is_owner(gen2));

  // Reject touch descriptors that mix touch fields across different Report IDs,
  // including a second Contact Count on another Report ID that would otherwise
  // overwrite the touch report's offset.
  static constexpr uint8_t mixed_cc_desc[] = {
      0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01,
      0x85, 0x01, 0x09, 0x22, 0xa1, 0x02,
      0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
      0x05, 0x01, 0x15, 0x00, 0x26, 0xe8, 0x03, 0x75, 0x10, 0x95, 0x01,
      0x09, 0x30, 0x81, 0x02, 0x09, 0x31, 0x81, 0x02,
      0xc0,
      0x85, 0x02, 0x05, 0x0d, 0x09, 0x54, 0x15, 0x00, 0x25, 0x0a,
      0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
      0xc0,
  };
  TouchLayout bad_touch{};
  assert(!parse_descriptor(
      std::string_view(reinterpret_cast<const char*>(mixed_cc_desc), sizeof mixed_cc_desc),
      &bad_touch));

  static constexpr uint8_t second_cc_other_rid[] = {
      0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01,
      0x85, 0x01, 0x09, 0x22, 0xa1, 0x02,
      0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
      0x05, 0x01, 0x15, 0x00, 0x26, 0xe8, 0x03, 0x75, 0x10, 0x95, 0x01,
      0x09, 0x30, 0x81, 0x02, 0x09, 0x31, 0x81, 0x02,
      0xc0,
      0x05, 0x0d, 0x09, 0x54, 0x15, 0x00, 0x25, 0x0a, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
      0x85, 0x02, 0x05, 0x0d, 0x09, 0x54, 0x15, 0x00, 0x25, 0x0a, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
      0xc0,
  };
  assert(!parse_descriptor(
      std::string_view(reinterpret_cast<const char*>(second_cc_other_rid), sizeof second_cc_other_rid),
      &bad_touch));

  static constexpr uint8_t mixed_y_desc[] = {
      0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01,
      0x85, 0x01, 0x09, 0x22, 0xa1, 0x02,
      0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
      0x05, 0x01, 0x15, 0x00, 0x26, 0xe8, 0x03, 0x75, 0x10, 0x95, 0x01,
      0x09, 0x30, 0x81, 0x02,
      0x85, 0x02, 0x09, 0x31, 0x81, 0x02,
      0xc0, 0xc0,
  };
  assert(!parse_descriptor(
      std::string_view(reinterpret_cast<const char*>(mixed_y_desc), sizeof mixed_y_desc),
      &bad_touch));

  static constexpr uint8_t mixed_tip_desc[] = {
      0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01,
      0x85, 0x02, 0x09, 0x22, 0xa1, 0x02,
      0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
      0x85, 0x01, 0x05, 0x01, 0x15, 0x00, 0x26, 0xe8, 0x03, 0x75, 0x10, 0x95, 0x01,
      0x09, 0x30, 0x81, 0x02, 0x09, 0x31, 0x81, 0x02,
      0xc0, 0xc0,
  };
  assert(!parse_descriptor(
      std::string_view(reinterpret_cast<const char*>(mixed_tip_desc), sizeof mixed_tip_desc),
      &bad_touch));

  static constexpr uint8_t mixed_slot_desc[] = {
      0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01,
      0x85, 0x01, 0x09, 0x22, 0xa1, 0x02,
      0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
      0x05, 0x01, 0x15, 0x00, 0x26, 0xe8, 0x03, 0x75, 0x10, 0x95, 0x01,
      0x09, 0x30, 0x81, 0x02, 0x09, 0x31, 0x81, 0x02,
      0x85, 0x02, 0x05, 0x0d, 0x09, 0x51, 0x15, 0x00, 0x25, 0xff, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
      0xc0, 0xc0,
  };
  assert(!parse_descriptor(
      std::string_view(reinterpret_cast<const char*>(mixed_slot_desc), sizeof mixed_slot_desc),
      &bad_touch));

  // Mixed In Range (Report ID 2) with Tip/X/Y (Report ID 1) must be rejected.
  static constexpr uint8_t mixed_range_desc[] = {
      0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01,
      0x85, 0x01, 0x09, 0x22, 0xa1, 0x02,
      0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
      0x05, 0x01, 0x15, 0x00, 0x26, 0xe8, 0x03, 0x75, 0x10, 0x95, 0x01,
      0x09, 0x30, 0x81, 0x02, 0x09, 0x31, 0x81, 0x02,
      0x85, 0x02, 0x05, 0x0d, 0x09, 0x32, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
      0xc0, 0xc0,
  };
  assert(!parse_descriptor(
      std::string_view(reinterpret_cast<const char*>(mixed_range_desc), sizeof mixed_range_desc),
      &bad_touch));

  // Unrelated vendor Input report on Report ID 2 inside the Touch Screen collection stays allowed.
  static constexpr uint8_t vendor_other_rid_desc[] = {
      0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01,
      0x85, 0x01, 0x09, 0x22, 0xa1, 0x02,
      0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
      0x05, 0x01, 0x15, 0x00, 0x26, 0xe8, 0x03, 0x75, 0x10, 0x95, 0x01,
      0x09, 0x30, 0x81, 0x02, 0x09, 0x31, 0x81, 0x02,
      0xc0,
      0x85, 0x02, 0x06, 0x00, 0xff, 0x09, 0x01, 0x15, 0x00, 0x26, 0xff, 0x00,
      0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
      0xc0,
  };
  TouchLayout vendor_rid_layout{};
  assert(parse_descriptor(
      std::string_view(reinterpret_cast<const char*>(vendor_other_rid_desc), sizeof vendor_other_rid_desc),
      &vendor_rid_layout));
  assert(vendor_rid_layout.uses_report_ids && vendor_rid_layout.report_id == 1 &&
         vendor_rid_layout.report_bytes == 6);

  // Wide 32-bit HID logical ranges must not overflow signed int32_t, and unsigned 32-bit
  // coordinates with bit 31 set must clamp to the upper bound instead of wrapping negative.
  static constexpr uint8_t wide_signed_touch[] = {
      0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01,
      0x09, 0x22, 0xa1, 0x02,
      0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
      0x05, 0x01, 0x15, 0x9c, 0x27, 0xff, 0xff, 0xff, 0x7f, 0x75, 0x20, 0x95, 0x01,  // -100..INT32_MAX
      0x09, 0x30, 0x81, 0x02, 0x09, 0x31, 0x81, 0x02,
      0xc0, 0xc0,
  };
  TouchLayout wide_layout{};
  assert(parse_descriptor(
      std::string_view(reinterpret_cast<const char*>(wide_signed_touch), sizeof wide_signed_touch),
      &wide_layout));
  assert(wide_layout.width == 65535 && wide_layout.height == 65535);
  Contact wide_contacts[kMaxTouchSlots]{};
  TouchTracker wide_tracker{};
  static constexpr uint8_t wide_pkt[9] = {1, 0, 0, 0, 0, 0, 0, 0, 0};
  assert(wide_tracker.decode(
      wide_layout, std::string_view(reinterpret_cast<const char*>(wide_pkt), sizeof wide_pkt),
      wide_contacts));
  assert(wide_contacts[0].down && wide_contacts[0].x >= 0.0f && wide_contacts[0].x < 0.001f);

  static constexpr uint8_t u32_touch[] = {
      0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01,
      0x09, 0x22, 0xa1, 0x02,
      0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
      0x05, 0x01, 0x15, 0x00, 0x27, 0xff, 0xff, 0xff, 0x7f, 0x75, 0x20, 0x95, 0x01,  // 0..INT32_MAX
      0x09, 0x30, 0x81, 0x02, 0x09, 0x31, 0x81, 0x02,
      0xc0, 0xc0,
  };
  TouchLayout u32_layout{};
  assert(parse_descriptor(
      std::string_view(reinterpret_cast<const char*>(u32_touch), sizeof u32_touch), &u32_layout));
  TouchTracker u32_tracker{};
  static constexpr uint8_t u32_pkt[9] = {1, 0x00, 0x00, 0x00, 0x80, 0x00, 0x00, 0x00, 0x00};
  assert(u32_tracker.decode(
      u32_layout, std::string_view(reinterpret_cast<const char*>(u32_pkt), sizeof u32_pkt),
      wide_contacts));
  assert(wide_contacts[0].down && wide_contacts[0].x == 1.0f && wide_contacts[0].y == 0.0f);

  // Axis with Logical Min = INT32_MIN and Logical Max = 0 exceeds the 255 span cap and
  // must not be accepted via signed 32-bit wraparound in parse_button_descriptor.
  static constexpr uint8_t overflow_axis_ctrl[] = {
      0x05, 0x01, 0x09, 0x08, 0xa1, 0x01,
      0x09, 0x30, 0x17, 0x00, 0x00, 0x00, 0x80, 0x25, 0x00, 0x75, 0x10, 0x95, 0x01, 0x81, 0x02,
      0xc0,
  };
  ButtonLayout overflow_axis_layout{};
  assert(!parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(overflow_axis_ctrl), sizeof overflow_axis_ctrl),
      &overflow_axis_layout));

  // Extreme signed axis (INT32_MIN..INT32_MAX) and ButtonArrayGroup selector math must not
  // trigger signed 32-bit overflow, and Contact Count preceding Finger on the same Report ID
  // must stay accepted.
  static constexpr uint8_t full_s32_axis_ctrl[] = {
      0x05, 0x01, 0x09, 0x08, 0xa1, 0x01,
      0x09, 0x30, 0x17, 0x00, 0x00, 0x00, 0x80, 0x27, 0xff, 0xff, 0xff, 0x7f,
      0x75, 0x10, 0x95, 0x01, 0x81, 0x02,
      0xc0,
  };
  ButtonLayout full_s32_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(full_s32_axis_ctrl), sizeof full_s32_axis_ctrl),
      &full_s32_layout));
  ButtonState full_s32_state{};
  assert(decode_button_report_ex(full_s32_layout, full_s32_state, std::string_view("\x00\x80", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 0);

  static constexpr uint8_t cc_before_finger_desc[] = {
      0x05, 0x0d, 0x09, 0x04, 0xa1, 0x01,
      0x85, 0x01, 0x09, 0x54, 0x15, 0x00, 0x25, 0x0a, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
      0x09, 0x22, 0xa1, 0x02,
      0x09, 0x42, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x01, 0x81, 0x02,
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
      0x05, 0x01, 0x15, 0x00, 0x26, 0xe8, 0x03, 0x75, 0x10, 0x95, 0x01,
      0x09, 0x30, 0x81, 0x02, 0x09, 0x31, 0x81, 0x02,
      0xc0, 0xc0,
  };
  TouchLayout cc_first_layout{};
  assert(parse_descriptor(
      std::string_view(reinterpret_cast<const char*>(cc_before_finger_desc), sizeof cc_before_finger_desc),
      &cc_first_layout));
  assert(cc_first_layout.report_id == 1 && cc_first_layout.contact_count.present &&
         cc_first_layout.contact_count.bit_offset == 0);

  ButtonArrayGroup extreme_group{};
  extreme_group.logical_min = INT32_MIN;
  extreme_group.logical_max = INT32_MAX;
  extreme_group.is_range = true;
  extreme_group.page = 0x0cu;
  extreme_group.usage_min = 0x40u;
  extreme_group.usage_max = 0x50u;
  assert(extreme_group.map_selector(INT32_MAX) == 0);
  assert(extreme_group.map_selector(INT32_MIN) == 0x40u);

  // Signed 8-way HID hat switch (Logical Minimum -1, Logical Maximum 6, 4-bit signed).
  // Value 0x0f (-1) must decode as Up; out-of-range values 0x07 (+7) and 0x08 (-8) are neutral.
  static constexpr uint8_t signed_hat8_ctrl[] = {
      0x05, 0x01, 0x09, 0x08, 0xa1, 0x01,
      0x09, 0x39, 0x15, 0xff, 0x25, 0x06, 0x75, 0x04, 0x95, 0x01, 0x81, 0x42,
      0x75, 0x04, 0x95, 0x01, 0x81, 0x03,
      0xc0,
  };
  ButtonLayout signed_hat8_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(signed_hat8_ctrl), sizeof signed_hat8_ctrl),
      &signed_hat8_layout));
  ButtonState signed_hat8_state{};
  assert(decode_button_report_ex(signed_hat8_layout, signed_hat8_state, std::string_view("\x0f", 1),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].page == 0x01u && edges[0].usage == 0x90u && edges[0].down);
  assert(decode_button_report_ex(signed_hat8_layout, signed_hat8_state, std::string_view("\x00", 1),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].page == 0x01u && edges[0].usage == 0x92u && edges[0].down);
  assert(decode_button_report_ex(signed_hat8_layout, signed_hat8_state, std::string_view("\x07", 1),
                                 edges, edge_count, &scroll));
  assert(edge_count == 2 && !edges[0].down && !edges[1].down);
  assert(decode_button_report_ex(signed_hat8_layout, signed_hat8_state, std::string_view("\x08", 1),
                                 edges, edge_count, &scroll));
  assert(edge_count == 0);

  // Signed 4-way HID hat switch (Logical Minimum -2, Logical Maximum 1, 3-bit signed).
  static constexpr uint8_t signed_hat4_ctrl[] = {
      0x05, 0x01, 0x09, 0x08, 0xa1, 0x01,
      0x09, 0x39, 0x15, 0xfe, 0x25, 0x01, 0x75, 0x03, 0x95, 0x01, 0x81, 0x42,
      0x75, 0x05, 0x95, 0x01, 0x81, 0x03,
      0xc0,
  };
  ButtonLayout signed_hat4_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(signed_hat4_ctrl), sizeof signed_hat4_ctrl),
      &signed_hat4_layout));
  ButtonState signed_hat4_state{};
  assert(decode_button_report_ex(signed_hat4_layout, signed_hat4_state, std::string_view("\x06", 1),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].usage == 0x90u && edges[0].down);
  assert(decode_button_report_ex(signed_hat4_layout, signed_hat4_state, std::string_view("\x01", 1),
                                 edges, edge_count, &scroll));
  assert(edge_count == 2 && edges[0].usage == 0x90u && !edges[0].down &&
         edges[1].usage == 0x93u && edges[1].down);
  assert(decode_button_report_ex(signed_hat4_layout, signed_hat4_state, std::string_view("\x02", 1),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].usage == 0x93u && !edges[0].down);

  // Hat switch and Y axis sharing D-pad usages (0x01/0x90..0x93) across separate Report IDs
  // must emit a single press/release edge on the union state without duplicate presses or
  // spurious releases while the other control still holds that direction.
  static constexpr uint8_t hat_and_axis_split[] = {
      0x05, 0x01, 0x09, 0x08, 0xa1, 0x01,
      0x85, 0x01, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x75, 0x08, 0x95, 0x01, 0x81, 0x42,
      0x85, 0x02, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
      0xc0,
  };
  ButtonLayout split_dpad_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(hat_and_axis_split), sizeof hat_and_axis_split),
      &split_dpad_layout));
  ButtonState split_dpad_state{};
  assert(decode_button_report_ex(split_dpad_layout, split_dpad_state, std::string_view("\x01\x00", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].usage == 0x90u && edges[0].down);
  assert(decode_button_report_ex(split_dpad_layout, split_dpad_state, std::string_view("\x02\x81", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 0);
  assert(decode_button_report_ex(split_dpad_layout, split_dpad_state, std::string_view("\x02\x00", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 0);
  assert(decode_button_report_ex(split_dpad_layout, split_dpad_state, std::string_view("\x01\x08", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].usage == 0x90u && !edges[0].down);

  // Same-report hat switch and Y axis transitioning together.
  static constexpr uint8_t hat_and_axis_same[] = {
      0x05, 0x01, 0x09, 0x08, 0xa1, 0x01,
      0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x75, 0x08, 0x95, 0x01, 0x81, 0x42,
      0x09, 0x31, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
      0xc0,
  };
  ButtonLayout same_dpad_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(hat_and_axis_same), sizeof hat_and_axis_same),
      &same_dpad_layout));
  ButtonState same_dpad_state{};
  assert(decode_button_report_ex(same_dpad_layout, same_dpad_state, std::string_view("\x00\x81", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].usage == 0x90u && edges[0].down);
  assert(decode_button_report_ex(same_dpad_layout, same_dpad_state, std::string_view("\x08\x81", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 0);
  assert(decode_button_report_ex(same_dpad_layout, same_dpad_state, std::string_view("\x08\x00", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].usage == 0x90u && !edges[0].down);

  // Two hat switches in one report must combine directions instead of overwriting each other.
  static constexpr uint8_t dual_hat_ctrl[] = {
      0x05, 0x01, 0x09, 0x08, 0xa1, 0x01,
      0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x75, 0x04, 0x95, 0x02, 0x81, 0x42,
      0xc0,
  };
  ButtonLayout dual_hat_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(dual_hat_ctrl), sizeof dual_hat_ctrl),
      &dual_hat_layout));
  ButtonState dual_hat_state{};
  // Low nibble = 0 (Up), high nibble = 2 (Right).
  assert(decode_button_report_ex(dual_hat_layout, dual_hat_state, std::string_view("\x20", 1),
                                 edges, edge_count, &scroll));
  assert(edge_count == 2 && edges[0].usage == 0x90u && edges[0].down &&
         edges[1].usage == 0x92u && edges[1].down);
  // Low nibble = 8 (neutral), high nibble = 2 (Right).
  assert(decode_button_report_ex(dual_hat_layout, dual_hat_state, std::string_view("\x28", 1),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].usage == 0x90u && !edges[0].down);
  // Low nibble = 8 (neutral), high nibble = 8 (neutral).
  assert(decode_button_report_ex(dual_hat_layout, dual_hat_state, std::string_view("\x88", 1),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].usage == 0x92u && !edges[0].down);

  // 32 simultaneous button presses must not starve a hat release: reserve room for
  // combined D-pad transitions so the release emits and hat_dir_mask clears in the same report.
  static constexpr uint8_t full_buf_hat_ctrl[] = {
      0x05, 0x01, 0x09, 0x08, 0xa1, 0x01,
      0x05, 0x0c, 0x19, 0x30, 0x29, 0x4f, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x20, 0x81, 0x02,
      0x05, 0x01, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x75, 0x04, 0x95, 0x01, 0x81, 0x42,
      0x75, 0x04, 0x95, 0x01, 0x81, 0x03,
      0xc0,
  };
  ButtonLayout full_hat_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(full_buf_hat_ctrl), sizeof full_buf_hat_ctrl),
      &full_hat_layout));
  ButtonState full_hat_state{};
  // Press hat Up while all 32 buttons are released.
  assert(decode_button_report_ex(full_hat_layout, full_hat_state,
                                 std::string_view("\x00\x00\x00\x00\x00", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].page == 0x01u && edges[0].usage == 0x90u && edges[0].down);
  // Press all 32 buttons and release hat to neutral (0x08) in the same report.
  assert(decode_button_report_ex(full_hat_layout, full_hat_state,
                                 std::string_view("\xff\xff\xff\xff\x08", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 32);
  assert(edges[31].page == 0x01u && edges[31].usage == 0x90u && !edges[31].down);
  assert(full_hat_state.hat_dir_mask == 0u);
  // Repeating the neutral report flushes the deferred 32nd button press, then settles to 0 edges.
  assert(decode_button_report_ex(full_hat_layout, full_hat_state,
                                 std::string_view("\xff\xff\xff\xff\x08", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].page == 0x0cu && edges[0].usage == 0x4fu && edges[0].down);
  assert(decode_button_report_ex(full_hat_layout, full_hat_state,
                                 std::string_view("\xff\xff\xff\xff\x08", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 0);
  // Press hat Up again while all 32 buttons remain held, then release all 32 buttons + hat together.
  assert(decode_button_report_ex(full_hat_layout, full_hat_state,
                                 std::string_view("\xff\xff\xff\xff\x00", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].page == 0x01u && edges[0].usage == 0x90u && edges[0].down);
  assert(decode_button_report_ex(full_hat_layout, full_hat_state,
                                 std::string_view("\x00\x00\x00\x00\x08", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 32);
  assert(edges[31].page == 0x01u && edges[31].usage == 0x90u && !edges[31].down);
  assert(full_hat_state.hat_dir_mask == 0u);
  assert(full_hat_state.pressed_mask != 0u);
  // Repeating the all-released report emits the deferred 32nd button release and clears pressed_mask.
  assert(decode_button_report_ex(full_hat_layout, full_hat_state,
                                 std::string_view("\x00\x00\x00\x00\x08", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].page == 0x0cu && edges[0].usage == 0x4fu && !edges[0].down);
  assert(full_hat_state.pressed_mask == 0u);
  assert(decode_button_report_ex(full_hat_layout, full_hat_state,
                                 std::string_view("\x00\x00\x00\x00\x08", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 0);
  // 31 button presses + 1 button release + 1 hat release: the button release and hat release
  // must both emit immediately, deferring only one press.
  assert(decode_button_report_ex(full_hat_layout, full_hat_state,
                                 std::string_view("\x00\x00\x00\x80\x00", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 2);
  assert(decode_button_report_ex(full_hat_layout, full_hat_state,
                                 std::string_view("\xff\xff\xff\x7f\x08", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 32);
  assert(edges[0].page == 0x0cu && edges[0].usage == 0x4fu && !edges[0].down);
  assert(edges[31].page == 0x01u && edges[31].usage == 0x90u && !edges[31].down);
  assert(full_hat_state.hat_dir_mask == 0u);
  assert(decode_button_report_ex(full_hat_layout, full_hat_state,
                                 std::string_view("\xff\xff\xff\x7f\x08", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].page == 0x0cu && edges[0].usage == 0x4eu && edges[0].down);
  assert(decode_button_report_ex(full_hat_layout, full_hat_state,
                                 std::string_view("\xff\xff\xff\x7f\x08", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 0);

  // Split report IDs: Report ID 1 has a leading hat + 32 Consumer buttons; Report ID 2 has a Y axis.
  // A hat release on ID 1 alongside 32 button presses must commit immediately so subsequent ID 2
  // axis reports never inherit a stuck hat bit.
  static constexpr uint8_t split_full_hat_ctrl[] = {
      0x05, 0x01, 0x09, 0x08, 0xa1, 0x01,
      0x85, 0x01,
      0x05, 0x01, 0x09, 0x39, 0x15, 0x00, 0x25, 0x07, 0x75, 0x04, 0x95, 0x01, 0x81, 0x42,
      0x75, 0x04, 0x95, 0x01, 0x81, 0x03,
      0x05, 0x0c, 0x19, 0x30, 0x29, 0x4f, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x20, 0x81, 0x02,
      0x85, 0x02,
      0x05, 0x01, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7f, 0x75, 0x08, 0x95, 0x01, 0x81, 0x02,
      0xc0,
  };
  ButtonLayout split_full_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(split_full_hat_ctrl),
                       sizeof split_full_hat_ctrl),
      &split_full_layout));
  ButtonState split_full_state{};
  assert(decode_button_report_ex(split_full_layout, split_full_state,
                                 std::string_view("\x01\x00\x00\x00\x00\x00", 6),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].page == 0x01u && edges[0].usage == 0x90u && edges[0].down);
  assert(decode_button_report_ex(split_full_layout, split_full_state,
                                 std::string_view("\x01\x08\xff\xff\xff\xff", 6),
                                 edges, edge_count, &scroll));
  assert(edge_count == 32);
  assert(edges[31].page == 0x01u && edges[31].usage == 0x90u && !edges[31].down);
  assert(split_full_state.hat_dir_mask == 0u);
  // Follow with only Report ID 2 axis reports (Up then neutral): both edges must fire cleanly.
  assert(decode_button_report_ex(split_full_layout, split_full_state,
                                 std::string_view("\x02\x81", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].page == 0x01u && edges[0].usage == 0x90u && edges[0].down);
  assert(decode_button_report_ex(split_full_layout, split_full_state,
                                 std::string_view("\x02\x00", 2),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].page == 0x01u && edges[0].usage == 0x90u && !edges[0].down);
  assert(split_full_state.hat_dir_mask == 0u && split_full_state.axis_dir_mask == 0u);

  // 33-button saturation: if button 32's release is deferred and the next report presses
  // button 32 again, emit the deferred release before the new press instead of losing it.
  static constexpr uint8_t btn33_ctrl[] = {
      0x05, 0x01, 0x09, 0x08, 0xa1, 0x01,
      0x05, 0x0c, 0x19, 0x30, 0x29, 0x50, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x21, 0x81, 0x02,
      0x75, 0x07, 0x95, 0x01, 0x81, 0x03,
      0xc0,
  };
  ButtonLayout btn33_layout{};
  assert(parse_button_descriptor(
      std::string_view(reinterpret_cast<const char*>(btn33_ctrl), sizeof btn33_ctrl),
      &btn33_layout));
  ButtonState btn33_state{};
  assert(decode_button_report_ex(btn33_layout, btn33_state,
                                 std::string_view("\xff\xff\xff\xff\x00", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 32);
  assert(decode_button_report_ex(btn33_layout, btn33_state,
                                 std::string_view("\xff\xff\xff\xff\x01", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 1 && edges[0].page == 0x0cu && edges[0].usage == 0x50u && edges[0].down);
  // Release all 33 buttons at once: button 32 (usage 0x50) is deferred into pending_release_mask.
  assert(decode_button_report_ex(btn33_layout, btn33_state,
                                 std::string_view("\x00\x00\x00\x00\x00", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 32);
  assert((btn33_state.pressed_mask & (1ull << 32)) != 0u);
  assert((btn33_state.pending_release_mask & (1ull << 32)) != 0u);
  // Immediately press button 32 again: deferred release must emit before the new press.
  assert(decode_button_report_ex(btn33_layout, btn33_state,
                                 std::string_view("\x00\x00\x00\x00\x01", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 2);
  assert(edges[0].page == 0x0cu && edges[0].usage == 0x50u && !edges[0].down);
  assert(edges[1].page == 0x0cu && edges[1].usage == 0x50u && edges[1].down);
  assert(btn33_state.pressed_mask == (1ull << 32) && btn33_state.pending_release_mask == 0u);
  // Also cover pressing all 33 right after a deferred 33rd release: release emits first,
  // re-press waits for room in the next report alongside button 31.
  assert(decode_button_report_ex(btn33_layout, btn33_state,
                                 std::string_view("\xff\xff\xff\xff\x01", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 32);
  assert(decode_button_report_ex(btn33_layout, btn33_state,
                                 std::string_view("\x00\x00\x00\x00\x00", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 32 && (btn33_state.pending_release_mask & (1ull << 32)) != 0u);
  assert(decode_button_report_ex(btn33_layout, btn33_state,
                                 std::string_view("\xff\xff\xff\xff\x01", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 32);
  assert(edges[0].page == 0x0cu && edges[0].usage == 0x50u && !edges[0].down);
  assert(btn33_state.pending_release_mask == 0u);
  assert(decode_button_report_ex(btn33_layout, btn33_state,
                                 std::string_view("\xff\xff\xff\xff\x01", 5),
                                 edges, edge_count, &scroll));
  assert(edge_count == 2);
  assert(edges[0].page == 0x0cu && edges[0].usage == 0x4fu && edges[0].down);
  assert(edges[1].page == 0x0cu && edges[1].usage == 0x50u && edges[1].down);

  puts("CarPlay touchscreen + buttons/dial: HID layout, reports and bounds passed");
}
