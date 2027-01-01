// SPDX-License-Identifier: GPL-3.0-or-later

// Run the guest callbacks against a decoder that withholds every frame
// until a drain. No firmware, Android codec or display is involved.
#include "../../kernel/avc.cpp"

#include <cassert>
#include <cstdio>
#include <cstdlib>

namespace {
using namespace idroid::avc;

enum Sample { Unmarked, Key, Delta, Partial, Dependent };
Ref notSync = &notSync, partial = &partial, depends = &depends, cfFalse = &cfFalse;
unsigned opens, emitted, nextTag, lastTag;

Ref resolve(Ref, const char* name) {
  if (!strcmp(name, "CMBaseObjectGetDerivedStorage"))
    return reinterpret_cast<Ref>(+[](Ref obj) { return static_cast<Video*>(obj); });
  if (!strcmp(name, "CMSampleBufferGetSampleAttachmentsArray"))
    return reinterpret_cast<Ref>(+[](Ref s, uint8_t create) -> Ref {
      assert(!create);
      return *static_cast<Sample*>(s) == Unmarked ? nullptr : s;
    });
  if (!strcmp(name, "CFArrayGetCount")) return reinterpret_cast<Ref>(+[](Ref) { return 1L; });
  if (!strcmp(name, "CFArrayGetValueAtIndex")) return reinterpret_cast<Ref>(+[](Ref s, long) { return s; });
  if (!strcmp(name, "kCMSampleAttachmentKey_NotSync")) return &notSync;
  if (!strcmp(name, "kCMSampleAttachmentKey_PartialSync")) return &partial;
  if (!strcmp(name, "kCMSampleAttachmentKey_DependsOnOthers")) return &depends;
  if (!strcmp(name, "kCFBooleanFalse")) return &cfFalse;
  if (!strcmp(name, "CFDictionaryGetValue"))
    return reinterpret_cast<Ref>(+[](Ref dict, Ref key) -> Ref {
      auto s = *static_cast<Sample*>(dict);
      if (s == Key && key == notSync) return cfFalse;
      if ((s == Delta && key == notSync) || (s == Partial && key == partial) ||
          (s == Dependent && key == depends)) return dict;
      return nullptr;
    });
  // No out-of-band codec configuration. sendRecord probes the remaining
  // symbols for availability but never calls them when there are no atoms.
  if (!strcmp(name, "CMFormatDescriptionGetExtension"))
    return reinterpret_cast<Ref>(+[](Ref, Ref) -> Ref { return nullptr; });
  return &cfFalse;
}

void seek(unsigned codec, bool preview, Sample after, unsigned expected) {
  opens = emitted = nextTag = lastTag = 0;
  Video v{};
  v.fd = 1;
  v.codec = codec;
  v.format = &v;
  v.api.malloc = malloc;
  v.api.free = free;
  v.api.CFRelease = [](Ref) {};
  v.api.open = [](const char*, int) { ++opens; return 2; };
  v.api.close = [](int) { return 0; };
  v.api.send = [](int, const void*, Size n, int) { return static_cast<long>(n); };
  v.api.read = [](int, void* dst, Size n) {
    // Configuration and ordinary replies return zero. A drain returns
    // the pending tags, each followed by a 2x2 NV12 image, then zero.
    memset(dst, 0, n);
    if (n == 4 && nextTag && nextTag <= lastTag)
      static_cast<uint8_t*>(dst)[3] = static_cast<uint8_t>(nextTag++);
    return static_cast<long>(n);
  };
  v.api.CMVideoFormatDescriptionGetDimensions = [](Ref) { return Dimensions{2, 2}; };
  v.api.CMSampleBufferGetDataBuffer = [](Ref s) { return s; };
  v.api.CMBlockBufferGetDataLength = [](Ref) { return 1UL; };
  v.api.CMBlockBufferCopyDataBytes = [](Ref s, Size, Size, Ref b) {
    *static_cast<uint8_t*>(b) = *static_cast<Sample*>(s);
    return 0;
  };
  v.api.VTDecoderSessionEmitDecodedFrame = [](Ref, Ref, int rc, unsigned, Ref) { ++emitted; return rc; };
  assert(v.configure());
  auto push = [&](Sample s) { return decode(&v, &v, &s, kDoNotOutput, nullptr); };
  auto drain = [&]() {
    nextTag = 1;
    lastTag = v.submitted;
    assert(finish(&v) == 0 && v.fd < 0);
  };
  assert(push(Unmarked) == 0);
  if (!preview) assert(push(Delta) == 0);
  unsigned before = v.submitted;
  drain();
  assert(emitted == before);
  if (expected) {
    assert(push(after) == 0 && opens == 1 && v.submitted == expected);
    drain();
    assert(emitted == before + 1);  // no callback for a replayed preview
  } else {
    assert(push(after) == kFailed && opens == 0);
  }
  finalize(&v);
}

int g_mock_errno = 0;
unsigned g_io_step = 0;
bool g_cancel_on_eintr = false;
Video* g_active_video = nullptr;
uint8_t g_tx_seen[12]{};
Size g_tx_pos = 0;
const uint8_t g_rx_src[12] = {10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21};
Size g_rx_pos = 0;

void test_eintr_and_short_io() {
  Video v{};
  g_active_video = &v;
  v.fd = 1;
  v.api.error = []() { return &g_mock_errno; };
  v.api.shutdown = [](int, int) { return 0; };

  // writeAll retries EINTR and advances across partial sends.
  g_mock_errno = 0;
  g_io_step = 0;
  g_cancel_on_eintr = false;
  g_tx_pos = 0;
  memset(g_tx_seen, 0, sizeof g_tx_seen);
  v.api.send = [](int, const void* src, Size n, int) -> long {
    switch (g_io_step++) {
      case 0: g_mock_errno = kEintr; return -1;
      case 1:
        assert(n == 8);
        memcpy(g_tx_seen + g_tx_pos, src, 3);
        g_tx_pos += 3;
        return 3;
      case 2: g_mock_errno = kEintr; return -1;
      default:
        memcpy(g_tx_seen + g_tx_pos, src, n);
        g_tx_pos += n;
        return static_cast<long>(n);
    }
  };
  const uint8_t payload[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  assert(v.writeAll(payload, sizeof payload));
  assert(g_tx_pos == sizeof payload && memcmp(g_tx_seen, payload, sizeof payload) == 0);
  assert(g_io_step == 4);

  // readAll retries EINTR and advances across partial reads.
  g_mock_errno = 0;
  g_io_step = 0;
  g_rx_pos = 0;
  v.api.read = [](int, void* dst, Size n) -> long {
    switch (g_io_step++) {
      case 0: g_mock_errno = kEintr; return -1;
      case 1:
        assert(n == 8);
        memcpy(dst, g_rx_src + g_rx_pos, 5);
        g_rx_pos += 5;
        return 5;
      case 2: g_mock_errno = kEintr; return -1;
      default:
        memcpy(dst, g_rx_src + g_rx_pos, n);
        g_rx_pos += n;
        return static_cast<long>(n);
    }
  };
  uint8_t out[8]{};
  assert(v.readAll(out, sizeof out));
  assert(g_rx_pos == sizeof out && memcmp(out, g_rx_src, sizeof out) == 0);
  assert(g_io_step == 4);

  // Non-EINTR errors (e.g. Darwin EPIPE=32) and EOF fail immediately.
  g_io_step = 0;
  v.api.send = [](int, const void*, Size, int) -> long {
    ++g_io_step;
    g_mock_errno = 32;
    return -1;
  };
  assert(!v.writeAll(payload, sizeof payload) && g_io_step == 1);

  g_io_step = 0;
  v.api.read = [](int, void*, Size) -> long {
    ++g_io_step;
    return 0;
  };
  assert(!v.readAll(out, sizeof out) && g_io_step == 1);

  // EINTR stops immediately once the session has been cancelled.
  g_io_step = 0;
  g_cancel_on_eintr = true;
  v.stopped = false;
  v.api.read = [](int, void*, Size) -> long {
    ++g_io_step;
    g_mock_errno = kEintr;
    if (g_cancel_on_eintr) g_active_video->stop();
    return -1;
  };
  assert(!v.readAll(out, sizeof out) && g_io_step == 1);

  g_io_step = 0;
  v.stopped = false;
  v.api.send = [](int, const void*, Size, int) -> long {
    ++g_io_step;
    g_mock_errno = kEintr;
    if (g_cancel_on_eintr) g_active_video->stop();
    return -1;
  };
  assert(!v.writeAll(payload, sizeof payload) && g_io_step == 1);

  // A null __error symbol falls back safely to failing without retrying.
  g_io_step = 0;
  v.stopped = false;
  v.api.error = nullptr;
  v.api.read = [](int, void*, Size) -> long {
    ++g_io_step;
    return -1;
  };
  assert(!v.readAll(out, sizeof out) && g_io_step == 1);

  g_active_video = nullptr;
  puts("ok avc EINTR and short I/O");
}
}  // namespace

int main() {
  active.resolve = reinterpret_cast<uintptr_t>(resolve);
  for (unsigned codec : {kVp9, kAv1}) {
    seek(codec, false, Key, 1);
    seek(codec, false, Unmarked, 1);
    for (Sample s : {Delta, Partial, Dependent}) seek(codec, false, s, 0);
    seek(codec, true, Key, 1);
    seek(codec, true, Delta, 2);
    seek(codec, true, Unmarked, 2);
  }
  test_eintr_and_short_io();
  puts("ok packet seek after drain");
}
