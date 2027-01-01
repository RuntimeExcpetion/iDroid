// SPDX-License-Identifier: GPL-3.0-or-later

// The spellings of a file name that Unicode calls canonically equivalent: "é" is one
// character or an "e" and an accent, a Hangul syllable is one character or its letters.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>

#include "gen/unicode_names.inc"

namespace idroid::unicode {

enum class Form {
  kNfc,       // composed, as nearly everything but Apple's software writes names
  kNfd,       // decomposed, as Foundation asks for them
  kComposed,  // NFC, and what NFC leaves decomposed composed too (some Hindi text has it so)
  kToneMarks,  // NFC but for Vietnamese tones, as text in Windows code page 1258 has them
};

class Name {
 public:
  Name(const char* s, size_t n) {
    const auto* p = reinterpret_cast<const unsigned char*>(s);
    for (size_t i = 0; i < n;) {
      uint32_t c = p[i];
      const size_t more = c < 0x80 ? 0 : c >= 0xc2 && c < 0xe0 ? 1 : (c & 0xf0) == 0xe0 ? 2 : c >= 0xf0 && c < 0xf5 ? 3 : n;
      if (i + more >= n) return;
      if (more) c &= 0x3f >> more;
      for (size_t k = 1; k <= more; ++k) {
        if ((p[i + k] & 0xc0) != 0x80) return;
        c = c << 6 | (p[i + k] & 0x3f);
      }
      // Nor a character spelled longer than it has to be (one could be a "/"), a surrogate,
      // or one past the last: they are no UTF-8, and the host takes such a name as it is.
      static constexpr uint32_t kLeast[] = {0, 0x80, 0x800, 0x10000};
      if (c < kLeast[more] || (c >= 0xd800 && c < 0xe000) || c > 0x10ffff || !decompose(c)) return;
      i += more + 1;
    }
    valid_ = true;
  }

  // The name in one form, into out with a 0 after it. Its length, or 0 where that is not
  // below cap or the name is no UTF-8.
  size_t spell(Form form, char* out, size_t cap) const {
    if (!valid_) return 0;
    if (form == Form::kNfd) return utf8(c_, len_, out, cap);
    // The Unicode Standard, 3.11, D117: a character joins the last one of class 0 unless
    // one between them is of class 0, or of its own class or a higher one.
    uint32_t to[kMax];
    size_t n = 0, starter = kMax;
    uint8_t last = 0;
    for (size_t i = 0; i < len_; ++i) {
      const uint8_t ccc = combining(c_[i]);
      if (starter != kMax && (n == starter + 1 || (last && last < ccc))) {
        if (const uint32_t c = pair(to[starter], c_[i], form)) {
          to[starter] = c;
          continue;
        }
      }
      if (!ccc) starter = n;
      last = ccc;
      to[n++] = c_[i];
    }
    return utf8(to, n, out, cap);
  }

 private:
  static constexpr size_t kMax = 1024;

  bool decompose(uint32_t c) {
    if (c >= 0xac00 && c <= 0xd7a3) {  // the Unicode Standard, 3.12: Hangul syllables
      const uint32_t s = c - 0xac00, t = s % 28;
      return put(0x1100 + s / 588) && put(0x1161 + s % 588 / 28) && (!t || put(0x11a7 + t));
    }
    if (c >= 0xc0) {
      const auto* d = std::lower_bound(std::begin(gen::kDecompositions), std::end(gen::kDecompositions), c,
                                       [](const gen::Decomposition& e, uint32_t v) { return e.c < v; });
      if (d != std::end(gen::kDecompositions) && d->c == c) return decompose(d->a) && (!d->b || decompose(d->b));
    }
    return put(c);
  }
  // Marks after a letter are kept in the order of their classes.
  bool put(uint32_t c) {
    if (len_ == kMax) return false;
    const uint8_t ccc = combining(c);
    size_t at = len_++;
    for (; ccc && at && combining(c_[at - 1]) > ccc; --at) c_[at] = c_[at - 1];
    c_[at] = c;
    return true;
  }
  static uint8_t combining(uint32_t c) {
    if (c < 0x300) return 0;
    const auto* r = std::lower_bound(std::begin(gen::kCombiningClasses), std::end(gen::kCombiningClasses), c,
                                     [](const gen::CombiningClass& e, uint32_t v) { return e.last < v; });
    return r == std::end(gen::kCombiningClasses) || c < r->first ? 0 : r->ccc;
  }
  // The character that a and b are, or 0.
  static uint32_t pair(uint32_t a, uint32_t b, Form form) {
    if (b < 0x300 || (b < 0x900 && !combining(b))) return 0;  // letters, which end no pair there
    if (form == Form::kToneMarks && (b == 0x300 || b == 0x301 || b == 0x303 || b == 0x309 || b == 0x323)) return 0;
    if (a >= 0x1100 && a <= 0x1112 && b >= 0x1161 && b <= 0x1175) return 0xac00 + ((a - 0x1100) * 21 + b - 0x1161) * 28;
    if (a >= 0xac00 && a <= 0xd7a3 && (a - 0xac00) % 28 == 0 && b > 0x11a7 && b <= 0x11c2) return a + b - 0x11a7;
    if (b >= 0x3400 && b < 0x11000) return 0;  // Chinese and the like, which end no pair
    for (const gen::Decomposition& d : gen::kDecompositions)
      if (d.b == b && d.a == a && (d.nfc || form == Form::kComposed)) return d.c;
    return 0;
  }
  static size_t utf8(const uint32_t* c, size_t n, char* out, size_t cap) {
    size_t at = 0;
    for (size_t i = 0; i < n; ++i) {
      const int more = c[i] < 0x80 ? 0 : c[i] < 0x800 ? 1 : c[i] < 0x10000 ? 2 : 3;
      if (at + more + 1 >= cap) return 0;
      out[at++] = static_cast<char>(more ? (0xff00 >> (more + 1)) | c[i] >> 6 * more : c[i]);
      for (int k = more - 1; k >= 0; --k) out[at++] = static_cast<char>(0x80 | (c[i] >> 6 * k & 0x3f));
    }
    out[at] = 0;
    return at;
  }

  uint32_t c_[kMax];
  size_t len_ = 0;
  bool valid_ = false;
};

}  // namespace idroid::unicode
