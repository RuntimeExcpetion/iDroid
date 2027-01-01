// SPDX-License-Identifier: GPL-3.0-or-later

// Ad-hoc Mach-O code signing for arm64 binaries installed from unsigned IPAs.
//
// ikernel accepts any code signature (F_ADDFILESIGS_RETURN succeeds without checking),
// but iOS's dyld refuses to load Mach-O binaries that lack an LC_CODE_SIGNATURE command.
// This header appends a minimal ad-hoc LC_CODE_SIGNATURE (CodeDirectory v0x20400 with
// CS_ADHOC and 16 KiB SHA-256 page hashes) to unsigned arm64 thin or fat Mach-O files,
// leaving non-Mach-O files and already-signed binaries untouched—except when the caller
// supplies entitlements and an already-signed binary's embedded signature carries neither
// application-identifier nor keychain-access-groups (common on ad-hoc/re-signed decrypted
// IPAs), in which case its trailing LC_CODE_SIGNATURE is replaced in place. An app's main
// executable can also be given a team ID and entitlements (an empty requirements set, then
// the entitlements as an XML plist and as DER, each hashed into its special slot), the way
// a development signature carries them: securityd answers keychain calls only for a client
// whose entitlements name its access groups.
//
// Interface references (constants and wire/file record layouts only, no copied code):
// - Mach-O 64-bit / fat headers, CPU types, file types, load commands, and segment/section
//   layouts: Apple XNU EXTERNAL_HEADERS/mach-o/loader.h, EXTERNAL_HEADERS/mach-o/fat.h,
//   and osfmk/mach/machine.h.
// - Embedded signature SuperBlob, BlobIndex, and CodeDirectory (v0x20400) magic values,
//   slot types, flags, and record layouts: Apple XNU osfmk/kern/cs_blobs.h.
// - DER entitlements encoding (an [APPLICATION 16] of version 1 and a [CONTEXT 16]
//   dictionary of key-sorted SEQUENCEs { UTF8String key, value }): checked against what
//   macOS codesign(1) writes for the same entitlements.
// - SHA-256 algorithm and constants: NIST FIPS 180-4.
#ifndef IDROID_ADHOC_SIGN_H
#define IDROID_ADHOC_SIGN_H

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

enum AdhocSignResult {
  ADHOC_SIGN_ERROR = -1,
  ADHOC_SIGN_SKIPPED = 0,
  ADHOC_SIGN_SIGNED = 1,
};

// Mach-O header/load-command constants (XNU EXTERNAL_HEADERS/mach-o/{loader,fat}.h,
// osfmk/mach/machine.h).
#define ADHOC_MH_MAGIC_64 0xFEEDFACFu
#define ADHOC_FAT_MAGIC_BE 0xCAFEBABEu
#define ADHOC_CPU_TYPE_ARM64 0x0100000Cu

#define ADHOC_MH_EXECUTE 2u
#define ADHOC_MH_DYLIB 6u
#define ADHOC_MH_DYLINKER 7u
#define ADHOC_MH_BUNDLE 8u

#define ADHOC_LC_SYMTAB 0x02u
#define ADHOC_LC_DYSYMTAB 0x0Bu
#define ADHOC_LC_LOAD_DYLIB 0x0Cu
#define ADHOC_LC_SEGMENT_64 0x19u
#define ADHOC_LC_CODE_SIGNATURE 0x1Du
#define ADHOC_LC_LAZY_LOAD_DYLIB 0x20u
#define ADHOC_LC_DYLD_INFO 0x22u
#define ADHOC_LC_DYLD_INFO_ONLY 0x80000022u
#define ADHOC_LC_LOAD_WEAK_DYLIB 0x80000018u
#define ADHOC_LC_REEXPORT_DYLIB 0x8000001Fu
#define ADHOC_LC_LOAD_UPWARD_DYLIB 0x80000023u
#define ADHOC_LC_FUNCTION_STARTS 0x26u
#define ADHOC_LC_DATA_IN_CODE 0x29u
#define ADHOC_LC_DYLIB_CODE_SIGN_DRS 0x2Bu
#define ADHOC_LC_LINKER_OPTIMIZATION_HINT 0x2Eu
#define ADHOC_LC_DYLD_EXPORTS_TRIE 0x80000033u
#define ADHOC_LC_DYLD_CHAINED_FIXUPS 0x80000034u

// Code-signature SuperBlob / CodeDirectory constants (XNU osfmk/kern/cs_blobs.h).
#define ADHOC_CSMAGIC_EMBEDDED_SIGNATURE 0xFADE0CC0u
#define ADHOC_CSMAGIC_CODEDIRECTORY 0xFADE0C02u
#define ADHOC_CSMAGIC_REQUIREMENTS 0xFADE0C01u
#define ADHOC_CSMAGIC_EMBEDDED_ENTITLEMENTS 0xFADE7171u
#define ADHOC_CSMAGIC_EMBEDDED_DER_ENTITLEMENTS 0xFADE7172u
#define ADHOC_CSSLOT_CODEDIRECTORY 0u
#define ADHOC_CSSLOT_REQUIREMENTS 2u
#define ADHOC_CSSLOT_ENTITLEMENTS 5u
#define ADHOC_CSSLOT_DER_ENTITLEMENTS 7u
#define ADHOC_CS_VERSION 0x20400u
#define ADHOC_CS_ADHOC 0x2u
#define ADHOC_CS_HASHTYPE_SHA256 2u
#define ADHOC_CS_HASH_SIZE 32u
#define ADHOC_PAGE_LOG2 14u
#define ADHOC_PAGE_SIZE 16384u
#define ADHOC_CD_HEADER_SIZE 88u
#define ADHOC_CS_EXECSEG_MAIN_BINARY 1ULL
#define ADHOC_BLOB_HEADER_SIZE 8u
#define ADHOC_REQUIREMENTS_SIZE 12u  // an empty requirements set: magic, length, count 0

// What a signature says besides its code hashes. Every member may be NULL (or 0 / false): the
// identifier then defaults, the team ID and the entitlements are left out. The entitlements
// are the payloads only (an XML plist, its DER encoding), without blob headers. Setting
// keep_existing_signature preserves any existing LC_CODE_SIGNATURE byte-for-byte.
struct AdhocSignInfo {
  const char* identifier;
  const char* team_id;
  const uint8_t* ents_xml;
  size_t ents_xml_len;
  const uint8_t* ents_der;
  size_t ents_der_len;
  bool keep_existing_signature;
  // The caller's entitlements are the whole set for this file, so an app installed from an IPA
  // gets the installer's set rather than the one its own signature declared. The app groups the
  // installer was asked to sign in are the exception: those are carried over.
  bool replace_entitlements;
};

static inline uint32_t adhoc_le32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t adhoc_le64(const uint8_t* p) {
  return (uint64_t)adhoc_le32(p) | ((uint64_t)adhoc_le32(p + 4) << 32);
}

static inline uint32_t adhoc_be32(const uint8_t* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void adhoc_put_le32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void adhoc_put_le64(uint8_t* p, uint64_t v) {
  adhoc_put_le32(p, (uint32_t)(v & 0xFFFFFFFFu));
  adhoc_put_le32(p + 4, (uint32_t)(v >> 32));
}

static inline void adhoc_put_be32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)((v >> 24) & 0xFFu);
  p[1] = (uint8_t)((v >> 16) & 0xFFu);
  p[2] = (uint8_t)((v >> 8) & 0xFFu);
  p[3] = (uint8_t)(v & 0xFFu);
}

static inline void adhoc_put_be64(uint8_t* p, uint64_t v) {
  adhoc_put_be32(p, (uint32_t)(v >> 32));
  adhoc_put_be32(p + 4, (uint32_t)(v & 0xFFFFFFFFu));
}

static inline uint64_t adhoc_align_up(uint64_t v, uint64_t a) {
  return (v + (a - 1u)) & ~(a - 1u);
}

// ---- FIPS 180-4 SHA-256 --------------------------------------------------------------------

static inline uint32_t adhoc_rotr32(uint32_t x, unsigned n) {
  return (x >> n) | (x << (32u - n));
}

static inline void adhoc_sha256_block(uint32_t state[8], const uint8_t block[64]) {
  static const uint32_t k[64] = {
      0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
      0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
      0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
      0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
      0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
      0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
      0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
      0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
  };
  uint32_t w[64];
  for (unsigned i = 0; i < 16; ++i) w[i] = adhoc_be32(block + i * 4u);
  for (unsigned i = 16; i < 64; ++i) {
    uint32_t s0 = adhoc_rotr32(w[i - 15], 7) ^ adhoc_rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
    uint32_t s1 = adhoc_rotr32(w[i - 2], 17) ^ adhoc_rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
    w[i] = w[i - 16] + s0 + w[i - 7] + s1;
  }
  uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
  uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
  for (unsigned i = 0; i < 64; ++i) {
    uint32_t S1 = adhoc_rotr32(e, 6) ^ adhoc_rotr32(e, 11) ^ adhoc_rotr32(e, 25);
    uint32_t ch = (e & f) ^ ((~e) & g);
    uint32_t temp1 = h + S1 + ch + k[i] + w[i];
    uint32_t S0 = adhoc_rotr32(a, 2) ^ adhoc_rotr32(a, 13) ^ adhoc_rotr32(a, 22);
    uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
    uint32_t temp2 = S0 + maj;
    h = g;
    g = f;
    f = e;
    e = d + temp1;
    d = c;
    c = b;
    b = a;
    a = temp1 + temp2;
  }
  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
  state[4] += e;
  state[5] += f;
  state[6] += g;
  state[7] += h;
}

static inline void adhoc_sha256(const uint8_t* data, size_t len, uint8_t out[32]) {
  uint32_t state[8] = {
      0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
      0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
  };
  size_t off = 0;
  while (len - off >= 64u) {
    adhoc_sha256_block(state, data + off);
    off += 64u;
  }
  uint8_t tail[128];
  memset(tail, 0, sizeof tail);
  size_t rem = len - off;
  if (rem > 0) memcpy(tail, data + off, rem);
  tail[rem] = 0x80u;
  size_t total_tail = rem < 56u ? 64u : 128u;
  adhoc_put_be64(tail + total_tail - 8u, (uint64_t)len * 8u);
  adhoc_sha256_block(state, tail);
  if (total_tail == 128u) adhoc_sha256_block(state, tail + 64u);
  for (unsigned i = 0; i < 8; ++i) adhoc_put_be32(out + i * 4u, state[i]);
}

// ---- Entitlement byte-buffer, XML/DER parsing, and merging ---------------------------------

struct AdhocBytes {
  uint8_t* data;
  size_t len, cap;
  bool failed;
};

static inline void adhoc_bytes_put(struct AdhocBytes* b, const void* p, size_t n) {
  if (b->failed || n == 0) return;
  if (b->len + n > b->cap) {
    size_t cap = b->cap ? b->cap : 256u;
    while (cap < b->len + n) cap *= 2u;
    uint8_t* grown = (uint8_t*)realloc(b->data, cap);
    if (!grown) {
      b->failed = true;
      return;
    }
    b->data = grown;
    b->cap = cap;
  }
  memcpy(b->data + b->len, p, n);
  b->len += n;
}

static inline void adhoc_bytes_str(struct AdhocBytes* b, const char* s) { adhoc_bytes_put(b, s, strlen(s)); }

// Text as XML character data.
static inline void adhoc_bytes_xml_text(struct AdhocBytes* b, const char* s) {
  for (; *s; ++s) {
    if (*s == '&') adhoc_bytes_str(b, "&amp;");
    else if (*s == '<') adhoc_bytes_str(b, "&lt;");
    else if (*s == '>') adhoc_bytes_str(b, "&gt;");
    else adhoc_bytes_put(b, s, 1u);
  }
}

// A DER element: identifier octet, definite length, contents.
static inline void adhoc_bytes_der(struct AdhocBytes* b, uint8_t tag, const uint8_t* content, size_t n) {
  uint8_t head[6] = {tag};
  size_t h = 1;
  if (n < 0x80u) {
    head[h++] = (uint8_t)n;
  } else {
    unsigned bytes = n > 0xFFFFFFu ? 4u : n > 0xFFFFu ? 3u : n > 0xFFu ? 2u : 1u;
    head[h++] = (uint8_t)(0x80u | bytes);
    for (unsigned i = bytes; i > 0; --i) head[h++] = (uint8_t)(n >> ((i - 1u) * 8u));
  }
  adhoc_bytes_put(b, head, h);
  adhoc_bytes_put(b, content, n);
}

static inline void adhoc_bytes_der_string(struct AdhocBytes* b, const char* s) {
  adhoc_bytes_der(b, 0x0Cu, (const uint8_t*)s, strlen(s));  // UTF8String
}

static inline void adhoc_bytes_der_int(struct AdhocBytes* b, int64_t v) {
  uint8_t buf[8];
  uint64_t u;
  memcpy(&u, &v, sizeof u);
  for (int i = 0; i < 8; ++i) buf[i] = (uint8_t)((u >> ((7 - i) * 8)) & 0xFFu);
  int start = 0;
  while (start < 7) {
    if (v >= 0 && buf[start] == 0x00u && (buf[start + 1] & 0x80u) == 0) ++start;
    else if (v < 0 && buf[start] == 0xFFu && (buf[start + 1] & 0x80u) != 0) ++start;
    else break;
  }
  adhoc_bytes_der(b, 0x02u, buf + start, (size_t)(8 - start));
}

// SEQUENCE { UTF8String key, value } with the value already encoded.
static inline void adhoc_bytes_der_entry(struct AdhocBytes* b, const char* key, const struct AdhocBytes* value) {
  struct AdhocBytes pair = {NULL, 0, 0, false};
  adhoc_bytes_der_string(&pair, key);
  adhoc_bytes_put(&pair, value->data, value->len);
  if (pair.failed || value->failed) b->failed = true;
  adhoc_bytes_der(b, 0x30u, pair.data, pair.len);
  free(pair.data);
}

enum AdhocPlistKind {
  ADHOC_PLIST_BOOL = 0,
  ADHOC_PLIST_INT = 1,
  ADHOC_PLIST_STRING = 2,
  ADHOC_PLIST_ARRAY = 3,
  ADHOC_PLIST_DICT = 4,
};

struct AdhocPlistVal;

struct AdhocPlistEntry {
  char* key;
  struct AdhocPlistVal* val;
};

struct AdhocPlistVal {
  enum AdhocPlistKind kind;
  union {
    bool b;
    int64_t i;
    char* s;
    struct {
      struct AdhocPlistVal** items;
      size_t count, cap;
    } arr;
    struct {
      struct AdhocPlistEntry* entries;
      size_t count, cap;
    } dict;
  } u;
};

#define ADHOC_PLIST_MAX_DEPTH 16u
#define ADHOC_PLIST_MAX_NODES 1024u
#define ADHOC_PLIST_MAX_STR 65536u

static inline void adhoc_plist_free(struct AdhocPlistVal* v) {
  if (!v) return;
  if (v->kind == ADHOC_PLIST_STRING) {
    free(v->u.s);
  } else if (v->kind == ADHOC_PLIST_ARRAY) {
    for (size_t idx = 0; idx < v->u.arr.count; ++idx) adhoc_plist_free(v->u.arr.items[idx]);
    free(v->u.arr.items);
  } else if (v->kind == ADHOC_PLIST_DICT) {
    for (size_t idx = 0; idx < v->u.dict.count; ++idx) {
      free(v->u.dict.entries[idx].key);
      adhoc_plist_free(v->u.dict.entries[idx].val);
    }
    free(v->u.dict.entries);
  }
  free(v);
}

static inline char* adhoc_strdup_len(const char* s, size_t len) {
  char* p = (char*)malloc(len + 1u);
  if (!p) return NULL;
  if (len > 0) memcpy(p, s, len);
  p[len] = '\0';
  return p;
}

static inline struct AdhocPlistVal* adhoc_plist_new(enum AdhocPlistKind kind, size_t* nodes) {
  if (nodes && ++(*nodes) > ADHOC_PLIST_MAX_NODES) return NULL;
  struct AdhocPlistVal* v = (struct AdhocPlistVal*)calloc(1, sizeof *v);
  if (v) v->kind = kind;
  return v;
}

static inline struct AdhocPlistVal* adhoc_plist_clone(const struct AdhocPlistVal* src) {
  if (!src) return NULL;
  struct AdhocPlistVal* dst = adhoc_plist_new(src->kind, NULL);
  if (!dst) return NULL;
  if (src->kind == ADHOC_PLIST_BOOL) {
    dst->u.b = src->u.b;
  } else if (src->kind == ADHOC_PLIST_INT) {
    dst->u.i = src->u.i;
  } else if (src->kind == ADHOC_PLIST_STRING) {
    dst->u.s = adhoc_strdup_len(src->u.s, strlen(src->u.s));
    if (!dst->u.s) {
      adhoc_plist_free(dst);
      return NULL;
    }
  } else if (src->kind == ADHOC_PLIST_ARRAY) {
    if (src->u.arr.count > 0) {
      dst->u.arr.items = (struct AdhocPlistVal**)calloc(src->u.arr.count, sizeof(struct AdhocPlistVal*));
      if (!dst->u.arr.items) {
        adhoc_plist_free(dst);
        return NULL;
      }
      dst->u.arr.cap = src->u.arr.count;
      for (size_t i = 0; i < src->u.arr.count; ++i) {
        dst->u.arr.items[i] = adhoc_plist_clone(src->u.arr.items[i]);
        if (!dst->u.arr.items[i]) {
          adhoc_plist_free(dst);
          return NULL;
        }
        dst->u.arr.count++;
      }
    }
  } else if (src->kind == ADHOC_PLIST_DICT) {
    if (src->u.dict.count > 0) {
      dst->u.dict.entries =
          (struct AdhocPlistEntry*)calloc(src->u.dict.count, sizeof(struct AdhocPlistEntry));
      if (!dst->u.dict.entries) {
        adhoc_plist_free(dst);
        return NULL;
      }
      dst->u.dict.cap = src->u.dict.count;
      for (size_t i = 0; i < src->u.dict.count; ++i) {
        dst->u.dict.entries[i].key =
            adhoc_strdup_len(src->u.dict.entries[i].key, strlen(src->u.dict.entries[i].key));
        dst->u.dict.entries[i].val = adhoc_plist_clone(src->u.dict.entries[i].val);
        if (!dst->u.dict.entries[i].key || !dst->u.dict.entries[i].val) {
          dst->u.dict.count++;
          adhoc_plist_free(dst);
          return NULL;
        }
        dst->u.dict.count++;
      }
    }
  }
  return dst;
}

static inline bool adhoc_plist_arr_push(struct AdhocPlistVal* arr, struct AdhocPlistVal* item) {
  if (!arr || arr->kind != ADHOC_PLIST_ARRAY || !item) return false;
  if (arr->u.arr.count == arr->u.arr.cap) {
    size_t cap = arr->u.arr.cap ? arr->u.arr.cap * 2u : 4u;
    struct AdhocPlistVal** next =
        (struct AdhocPlistVal**)realloc(arr->u.arr.items, cap * sizeof(struct AdhocPlistVal*));
    if (!next) return false;
    arr->u.arr.items = next;
    arr->u.arr.cap = cap;
  }
  arr->u.arr.items[arr->u.arr.count++] = item;
  return true;
}

// Inserts or replaces a key in `dict`, taking ownership of `val` only when this returns true.
static inline bool adhoc_plist_dict_put(struct AdhocPlistVal* dict, const char* key,
                                        struct AdhocPlistVal* val) {
  if (!dict || dict->kind != ADHOC_PLIST_DICT || !key || !val) return false;
  for (size_t i = 0; i < dict->u.dict.count; ++i) {
    if (strcmp(dict->u.dict.entries[i].key, key) == 0) {
      adhoc_plist_free(dict->u.dict.entries[i].val);
      dict->u.dict.entries[i].val = val;
      return true;
    }
  }
  if (dict->u.dict.count == dict->u.dict.cap) {
    size_t cap = dict->u.dict.cap ? dict->u.dict.cap * 2u : 4u;
    struct AdhocPlistEntry* next =
        (struct AdhocPlistEntry*)realloc(dict->u.dict.entries, cap * sizeof(struct AdhocPlistEntry));
    if (!next) return false;
    dict->u.dict.entries = next;
    dict->u.dict.cap = cap;
  }
  char* kcopy = adhoc_strdup_len(key, strlen(key));
  if (!kcopy) return false;
  dict->u.dict.entries[dict->u.dict.count].key = kcopy;
  dict->u.dict.entries[dict->u.dict.count].val = val;
  dict->u.dict.count++;
  return true;
}

static inline const struct AdhocPlistVal* adhoc_plist_dict_find(const struct AdhocPlistVal* dict,
                                                                 const char* key) {
  if (!dict || dict->kind != ADHOC_PLIST_DICT) return NULL;
  for (size_t i = 0; i < dict->u.dict.count; ++i) {
    if (strcmp(dict->u.dict.entries[i].key, key) == 0) return dict->u.dict.entries[i].val;
  }
  return NULL;
}

static inline void adhoc_plist_sort(struct AdhocPlistVal* v) {
  if (!v) return;
  if (v->kind == ADHOC_PLIST_ARRAY) {
    for (size_t i = 0; i < v->u.arr.count; ++i) adhoc_plist_sort(v->u.arr.items[i]);
  } else if (v->kind == ADHOC_PLIST_DICT) {
    for (size_t i = 0; i < v->u.dict.count; ++i) adhoc_plist_sort(v->u.dict.entries[i].val);
    for (size_t i = 0; i < v->u.dict.count; ++i) {
      for (size_t j = i + 1u; j < v->u.dict.count; ++j) {
        if (strcmp(v->u.dict.entries[i].key, v->u.dict.entries[j].key) > 0) {
          struct AdhocPlistEntry tmp = v->u.dict.entries[i];
          v->u.dict.entries[i] = v->u.dict.entries[j];
          v->u.dict.entries[j] = tmp;
        }
      }
    }
  }
}

static inline bool adhoc_plist_has_keychain(const struct AdhocPlistVal* dict) {
  return adhoc_plist_dict_find(dict, "application-identifier") != NULL ||
         adhoc_plist_dict_find(dict, "keychain-access-groups") != NULL;
}

struct AdhocXmlCursor {
  const char* p;
  size_t pos, len, nodes;
};

static inline bool adhoc_xml_ws(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

static inline bool adhoc_xml_name_char(char c) {
  return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' ||
         c == '_';
}

static inline bool adhoc_xml_skip_misc(struct AdhocXmlCursor* x) {
  for (;;) {
    while (x->pos < x->len && adhoc_xml_ws(x->p[x->pos])) x->pos++;
    if (x->pos + 4u <= x->len && memcmp(x->p + x->pos, "<!--", 4) == 0) {
      x->pos += 4u;
      while (x->pos + 3u <= x->len && memcmp(x->p + x->pos, "-->", 3) != 0) x->pos++;
      if (x->pos + 3u > x->len) return false;
      x->pos += 3u;
      continue;
    }
    if (x->pos + 2u <= x->len && memcmp(x->p + x->pos, "<?", 2) == 0) {
      x->pos += 2u;
      while (x->pos + 2u <= x->len && memcmp(x->p + x->pos, "?>", 2) != 0) x->pos++;
      if (x->pos + 2u > x->len) return false;
      x->pos += 2u;
      continue;
    }
    if (x->pos + 9u <= x->len && memcmp(x->p + x->pos, "<!DOCTYPE", 9) == 0) {
      x->pos += 9u;
      unsigned bracket = 0;
      char quote = 0;
      while (x->pos < x->len) {
        char c = x->p[x->pos++];
        if (quote) {
          if (c == quote) quote = 0;
        } else if (c == '\'' || c == '"') {
          quote = c;
        } else if (c == '[') {
          bracket++;
        } else if (c == ']' && bracket > 0) {
          bracket--;
        } else if (c == '>' && bracket == 0) {
          break;
        }
      }
      if (x->pos > x->len || quote != 0 || bracket != 0 || x->p[x->pos - 1u] != '>') return false;
      continue;
    }
    return true;
  }
}

static inline bool adhoc_xml_read_open(struct AdhocXmlCursor* x, char* name, size_t cap,
                                       bool* self_closed) {
  if (x->pos >= x->len || x->p[x->pos] != '<') return false;
  if (x->pos + 1u < x->len && (x->p[x->pos + 1u] == '/' || x->p[x->pos + 1u] == '!' || x->p[x->pos + 1u] == '?')) {
    return false;
  }
  x->pos++;
  size_t n = 0;
  while (x->pos < x->len && adhoc_xml_name_char(x->p[x->pos])) {
    if (n + 1u >= cap) return false;
    name[n++] = x->p[x->pos++];
  }
  if (n == 0) return false;
  name[n] = '\0';
  if (x->pos < x->len && !adhoc_xml_ws(x->p[x->pos]) && x->p[x->pos] != '>' && x->p[x->pos] != '/') {
    return false;
  }
  char quote = 0;
  while (x->pos < x->len) {
    char c = x->p[x->pos++];
    if (quote) {
      if (c == quote) quote = 0;
    } else if (c == '\'' || c == '"') {
      quote = c;
    } else if (c == '<') {
      return false;
    } else if (c == '>') {
      *self_closed = false;
      return true;
    } else if (c == '/' && x->pos < x->len && x->p[x->pos] == '>') {
      x->pos++;
      *self_closed = true;
      return true;
    }
  }
  return false;
}

static inline bool adhoc_xml_match_close(struct AdhocXmlCursor* x, const char* name) {
  size_t saved = x->pos;
  if (x->pos + 2u >= x->len || x->p[x->pos] != '<' || x->p[x->pos + 1u] != '/') return false;
  x->pos += 2u;
  size_t nlen = strlen(name);
  if (x->pos + nlen > x->len || memcmp(x->p + x->pos, name, nlen) != 0) {
    x->pos = saved;
    return false;
  }
  x->pos += nlen;
  while (x->pos < x->len && adhoc_xml_ws(x->p[x->pos])) x->pos++;
  if (x->pos >= x->len || x->p[x->pos] != '>') {
    x->pos = saved;
    return false;
  }
  x->pos++;
  return true;
}

static inline bool adhoc_bytes_put_utf8(struct AdhocBytes* b, uint32_t cp) {
  if (cp == 0 || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) return false;
  uint8_t u[4];
  size_t n;
  if (cp < 0x80u) {
    u[0] = (uint8_t)cp;
    n = 1;
  } else if (cp < 0x800u) {
    u[0] = (uint8_t)(0xC0u | (cp >> 6));
    u[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
    n = 2;
  } else if (cp < 0x10000u) {
    u[0] = (uint8_t)(0xE0u | (cp >> 12));
    u[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
    u[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
    n = 3;
  } else {
    u[0] = (uint8_t)(0xF0u | (cp >> 18));
    u[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
    u[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
    u[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
    n = 4;
  }
  adhoc_bytes_put(b, u, n);
  return !b->failed;
}

static inline bool adhoc_xml_read_text(struct AdhocXmlCursor* x, const char* close_tag, char** out) {
  *out = NULL;
  struct AdhocBytes b = {NULL, 0, 0, false};
  while (x->pos < x->len) {
    if (x->p[x->pos] == '<') {
      if (x->pos + 4u <= x->len && memcmp(x->p + x->pos, "<!--", 4) == 0) {
        x->pos += 4u;
        while (x->pos + 3u <= x->len && memcmp(x->p + x->pos, "-->", 3) != 0) x->pos++;
        if (x->pos + 3u > x->len) {
          free(b.data);
          return false;
        }
        x->pos += 3u;
        continue;
      }
      if (x->pos + 9u <= x->len && memcmp(x->p + x->pos, "<![CDATA[", 9) == 0) {
        x->pos += 9u;
        size_t start = x->pos;
        while (x->pos + 3u <= x->len && memcmp(x->p + x->pos, "]]>", 3) != 0) x->pos++;
        if (x->pos + 3u > x->len) {
          free(b.data);
          return false;
        }
        if (b.len + (x->pos - start) > ADHOC_PLIST_MAX_STR) {
          free(b.data);
          return false;
        }
        if (memchr(x->p + start, '\0', x->pos - start) != NULL) {
          free(b.data);
          return false;
        }
        adhoc_bytes_put(&b, x->p + start, x->pos - start);
        x->pos += 3u;
        continue;
      }
      if (!adhoc_xml_match_close(x, close_tag)) {
        free(b.data);
        return false;
      }
      adhoc_bytes_put(&b, "", 1u);
      if (b.failed || b.len - 1u > ADHOC_PLIST_MAX_STR) {
        free(b.data);
        return false;
      }
      *out = (char*)b.data;
      return true;
    }
    if (x->p[x->pos] == '&') {
      x->pos++;
      size_t start = x->pos;
      while (x->pos < x->len && x->p[x->pos] != ';') x->pos++;
      if (x->pos >= x->len || x->pos == start || x->pos - start > 16u) {
        free(b.data);
        return false;
      }
      size_t elen = x->pos - start;
      const char* ent = x->p + start;
      x->pos++;
      if (elen == 3u && memcmp(ent, "amp", 3) == 0) adhoc_bytes_put(&b, "&", 1u);
      else if (elen == 2u && memcmp(ent, "lt", 2) == 0) adhoc_bytes_put(&b, "<", 1u);
      else if (elen == 2u && memcmp(ent, "gt", 2) == 0) adhoc_bytes_put(&b, ">", 1u);
      else if (elen == 4u && memcmp(ent, "quot", 4) == 0) adhoc_bytes_put(&b, "\"", 1u);
      else if (elen == 4u && memcmp(ent, "apos", 4) == 0) adhoc_bytes_put(&b, "'", 1u);
      else if (ent[0] == '#') {
        bool hex = elen > 1u && (ent[1] == 'x' || ent[1] == 'X');
        size_t i = hex ? 2u : 1u;
        if (i >= elen) {
          free(b.data);
          return false;
        }
        uint32_t cp = 0;
        for (; i < elen; ++i) {
          char c = ent[i];
          uint32_t d;
          if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
          else if (hex && c >= 'a' && c <= 'f') d = 10u + (uint32_t)(c - 'a');
          else if (hex && c >= 'A' && c <= 'F') d = 10u + (uint32_t)(c - 'A');
          else {
            free(b.data);
            return false;
          }
          cp = cp * (hex ? 16u : 10u) + d;
          if (cp > 0x10FFFFu) {
            free(b.data);
            return false;
          }
        }
        if (!adhoc_bytes_put_utf8(&b, cp)) {
          free(b.data);
          return false;
        }
      } else {
        free(b.data);
        return false;
      }
    } else {
      if (x->p[x->pos] == '\0' || b.len >= ADHOC_PLIST_MAX_STR) {
        free(b.data);
        return false;
      }
      adhoc_bytes_put(&b, x->p + x->pos, 1u);
      x->pos++;
    }
    if (b.failed || b.len > ADHOC_PLIST_MAX_STR) {
      free(b.data);
      return false;
    }
  }
  free(b.data);
  return false;
}

static inline bool adhoc_xml_parse_int64(const char* s, int64_t* out) {
  while (adhoc_xml_ws(*s)) s++;
  bool neg = false;
  if (*s == '-') {
    neg = true;
    s++;
  } else if (*s == '+') {
    s++;
  }
  if (*s < '0' || *s > '9') return false;
  uint64_t acc = 0;
  uint64_t limit = neg ? ((uint64_t)INT64_MAX + 1ULL) : (uint64_t)INT64_MAX;
  while (*s >= '0' && *s <= '9') {
    uint64_t d = (uint64_t)(*s++ - '0');
    if (acc > (limit - d) / 10ULL) return false;
    acc = acc * 10ULL + d;
  }
  while (adhoc_xml_ws(*s)) s++;
  if (*s != '\0') return false;
  uint64_t bits = neg ? (0ULL - acc) : acc;
  memcpy(out, &bits, sizeof *out);
  return true;
}

static inline struct AdhocPlistVal* adhoc_xml_parse_value(struct AdhocXmlCursor* x, unsigned depth) {
  if (depth > ADHOC_PLIST_MAX_DEPTH || !adhoc_xml_skip_misc(x)) return NULL;
  char tag[32];
  bool self_closed = false;
  if (!adhoc_xml_read_open(x, tag, sizeof tag, &self_closed)) return NULL;
  if (strcmp(tag, "true") == 0 || strcmp(tag, "false") == 0) {
    if (!self_closed && !adhoc_xml_match_close(x, tag)) return NULL;
    struct AdhocPlistVal* v = adhoc_plist_new(ADHOC_PLIST_BOOL, &x->nodes);
    if (v) v->u.b = (tag[0] == 't');
    return v;
  }
  if (strcmp(tag, "string") == 0) {
    char* text = NULL;
    if (self_closed) {
      text = adhoc_strdup_len("", 0);
    } else if (!adhoc_xml_read_text(x, "string", &text)) {
      return NULL;
    }
    if (!text) return NULL;
    struct AdhocPlistVal* v = adhoc_plist_new(ADHOC_PLIST_STRING, &x->nodes);
    if (!v) {
      free(text);
      return NULL;
    }
    v->u.s = text;
    return v;
  }
  if (strcmp(tag, "integer") == 0) {
    if (self_closed) return NULL;
    char* text = NULL;
    if (!adhoc_xml_read_text(x, "integer", &text)) return NULL;
    int64_t iv = 0;
    bool ok = adhoc_xml_parse_int64(text, &iv);
    free(text);
    if (!ok) return NULL;
    struct AdhocPlistVal* v = adhoc_plist_new(ADHOC_PLIST_INT, &x->nodes);
    if (v) v->u.i = iv;
    return v;
  }
  if (strcmp(tag, "array") == 0) {
    struct AdhocPlistVal* arr = adhoc_plist_new(ADHOC_PLIST_ARRAY, &x->nodes);
    if (!arr) return NULL;
    if (self_closed) return arr;
    for (;;) {
      if (!adhoc_xml_skip_misc(x)) {
        adhoc_plist_free(arr);
        return NULL;
      }
      if (adhoc_xml_match_close(x, "array")) return arr;
      struct AdhocPlistVal* item = adhoc_xml_parse_value(x, depth + 1u);
      if (!item || !adhoc_plist_arr_push(arr, item)) {
        adhoc_plist_free(item);
        adhoc_plist_free(arr);
        return NULL;
      }
    }
  }
  if (strcmp(tag, "dict") == 0) {
    struct AdhocPlistVal* dict = adhoc_plist_new(ADHOC_PLIST_DICT, &x->nodes);
    if (!dict) return NULL;
    if (self_closed) return dict;
    for (;;) {
      if (!adhoc_xml_skip_misc(x)) {
        adhoc_plist_free(dict);
        return NULL;
      }
      if (adhoc_xml_match_close(x, "dict")) return dict;
      char ktag[32];
      bool kself = false;
      if (!adhoc_xml_read_open(x, ktag, sizeof ktag, &kself) || strcmp(ktag, "key") != 0) {
        adhoc_plist_free(dict);
        return NULL;
      }
      char* kstr = NULL;
      if (kself) {
        kstr = adhoc_strdup_len("", 0);
      } else if (!adhoc_xml_read_text(x, "key", &kstr)) {
        adhoc_plist_free(dict);
        return NULL;
      }
      if (!kstr) {
        adhoc_plist_free(dict);
        return NULL;
      }
      struct AdhocPlistVal* val = adhoc_xml_parse_value(x, depth + 1u);
      if (!val || !adhoc_plist_dict_put(dict, kstr, val)) {
        free(kstr);
        adhoc_plist_free(val);
        adhoc_plist_free(dict);
        return NULL;
      }
      free(kstr);
    }
  }
  return NULL;
}

static inline bool adhoc_plist_parse_xml(const uint8_t* data, size_t len,
                                         struct AdhocPlistVal** out_dict) {
  *out_dict = NULL;
  if (!data || len == 0 || memchr(data, '\0', len) != NULL) return false;
  struct AdhocXmlCursor x = {(const char*)data, 0, len, 0};
  if (!adhoc_xml_skip_misc(&x)) return false;
  bool wrapped_plist = false;
  size_t saved = x.pos;
  char tag[32];
  bool self_closed = false;
  if (!adhoc_xml_read_open(&x, tag, sizeof tag, &self_closed)) return false;
  if (strcmp(tag, "plist") == 0) {
    if (self_closed) return false;
    wrapped_plist = true;
  } else {
    x.pos = saved;
  }
  struct AdhocPlistVal* root = adhoc_xml_parse_value(&x, 0u);
  if (!root || root->kind != ADHOC_PLIST_DICT) {
    adhoc_plist_free(root);
    return false;
  }
  if (!adhoc_xml_skip_misc(&x)) {
    adhoc_plist_free(root);
    return false;
  }
  if (wrapped_plist) {
    if (!adhoc_xml_match_close(&x, "plist") || !adhoc_xml_skip_misc(&x)) {
      adhoc_plist_free(root);
      return false;
    }
  }
  if (x.pos != x.len) {
    adhoc_plist_free(root);
    return false;
  }
  *out_dict = root;
  return true;
}

static inline bool adhoc_der_read_tlv(const uint8_t* p, size_t end, size_t* pos, uint8_t* tag,
                                      size_t* vpos, size_t* vlen) {
  if (*pos + 2u > end) return false;
  *tag = p[(*pos)++];
  uint8_t lb = p[(*pos)++];
  if (lb < 0x80u) {
    *vlen = lb;
  } else {
    unsigned nbytes = (unsigned)(lb & 0x7Fu);
    if (nbytes == 0 || nbytes > 4u || *pos + nbytes > end) return false;
    if (p[*pos] == 0) return false;  // non-minimal DER length
    size_t n = 0;
    for (unsigned i = 0; i < nbytes; ++i) n = (n << 8) | p[(*pos)++];
    if (n < 0x80u) return false;
    *vlen = n;
  }
  if (*vlen > end - *pos) return false;
  *vpos = *pos;
  *pos += *vlen;
  return true;
}

static inline struct AdhocPlistVal* adhoc_der_parse_value(const uint8_t* p, size_t end, size_t* pos,
                                                          unsigned depth, size_t* nodes);

static inline struct AdhocPlistVal* adhoc_der_parse_dict_body(const uint8_t* p, size_t end,
                                                              unsigned depth, size_t* nodes) {
  if (depth > ADHOC_PLIST_MAX_DEPTH) return NULL;
  struct AdhocPlistVal* dict = adhoc_plist_new(ADHOC_PLIST_DICT, nodes);
  if (!dict) return NULL;
  size_t pos = 0;
  while (pos < end) {
    uint8_t ptag = 0;
    size_t pvpos = 0, pvlen = 0;
    if (!adhoc_der_read_tlv(p, end, &pos, &ptag, &pvpos, &pvlen) || ptag != 0x30u) {
      adhoc_plist_free(dict);
      return NULL;
    }
    const uint8_t* pair = p + pvpos;
    size_t pair_pos = 0;
    uint8_t ktag = 0;
    size_t kvpos = 0, kvlen = 0;
    if (!adhoc_der_read_tlv(pair, pvlen, &pair_pos, &ktag, &kvpos, &kvlen) || ktag != 0x0Cu ||
        kvlen > ADHOC_PLIST_MAX_STR || memchr(pair + kvpos, '\0', kvlen) != NULL) {
      adhoc_plist_free(dict);
      return NULL;
    }
    struct AdhocPlistVal* val = adhoc_der_parse_value(pair, pvlen, &pair_pos, depth + 1u, nodes);
    if (!val || pair_pos != pvlen) {
      adhoc_plist_free(val);
      adhoc_plist_free(dict);
      return NULL;
    }
    char* kstr = adhoc_strdup_len((const char*)(pair + kvpos), kvlen);
    if (!kstr || !adhoc_plist_dict_put(dict, kstr, val)) {
      free(kstr);
      adhoc_plist_free(val);
      adhoc_plist_free(dict);
      return NULL;
    }
    free(kstr);
  }
  return dict;
}

static inline struct AdhocPlistVal* adhoc_der_parse_value(const uint8_t* p, size_t end, size_t* pos,
                                                          unsigned depth, size_t* nodes) {
  if (depth > ADHOC_PLIST_MAX_DEPTH) return NULL;
  uint8_t tag = 0;
  size_t vpos = 0, vlen = 0;
  if (!adhoc_der_read_tlv(p, end, pos, &tag, &vpos, &vlen)) return NULL;
  if (tag == 0x01u) {
    if (vlen != 1u) return NULL;
    struct AdhocPlistVal* v = adhoc_plist_new(ADHOC_PLIST_BOOL, nodes);
    if (v) v->u.b = (p[vpos] != 0);
    return v;
  }
  if (tag == 0x02u) {
    if (vlen < 1u || vlen > 8u) return NULL;
    uint64_t u = (p[vpos] & 0x80u) ? UINT64_MAX : 0ULL;
    for (size_t i = 0; i < vlen; ++i) u = (u << 8) | p[vpos + i];
    struct AdhocPlistVal* v = adhoc_plist_new(ADHOC_PLIST_INT, nodes);
    if (v) memcpy(&v->u.i, &u, sizeof v->u.i);
    return v;
  }
  if (tag == 0x0Cu) {
    if (vlen > ADHOC_PLIST_MAX_STR || memchr(p + vpos, '\0', vlen) != NULL) return NULL;
    char* s = adhoc_strdup_len((const char*)(p + vpos), vlen);
    if (!s) return NULL;
    struct AdhocPlistVal* v = adhoc_plist_new(ADHOC_PLIST_STRING, nodes);
    if (!v) {
      free(s);
      return NULL;
    }
    v->u.s = s;
    return v;
  }
  if (tag == 0x30u) {
    struct AdhocPlistVal* arr = adhoc_plist_new(ADHOC_PLIST_ARRAY, nodes);
    if (!arr) return NULL;
    size_t apos = 0;
    while (apos < vlen) {
      struct AdhocPlistVal* item =
          adhoc_der_parse_value(p + vpos, vlen, &apos, depth + 1u, nodes);
      if (!item || !adhoc_plist_arr_push(arr, item)) {
        adhoc_plist_free(item);
        adhoc_plist_free(arr);
        return NULL;
      }
    }
    return arr;
  }
  if (tag == 0xB0u) {
    return adhoc_der_parse_dict_body(p + vpos, vlen, depth + 1u, nodes);
  }
  return NULL;
}

static inline bool adhoc_plist_parse_der(const uint8_t* data, size_t len,
                                         struct AdhocPlistVal** out_dict) {
  *out_dict = NULL;
  if (!data || len == 0) return false;
  size_t pos = 0, body_pos = 0, body_len = 0;
  uint8_t top_tag = 0;
  if (!adhoc_der_read_tlv(data, len, &pos, &top_tag, &body_pos, &body_len) || top_tag != 0x70u ||
      pos != len) {
    return false;
  }
  const uint8_t* body = data + body_pos;
  size_t bpos = 0, vpos = 0, vlen = 0, dpos = 0, dlen = 0;
  uint8_t vtag = 0, dtag = 0;
  if (!adhoc_der_read_tlv(body, body_len, &bpos, &vtag, &vpos, &vlen) || vtag != 0x02u ||
      vlen != 1u || body[vpos] != 0x01u) {
    return false;
  }
  if (!adhoc_der_read_tlv(body, body_len, &bpos, &dtag, &dpos, &dlen) || dtag != 0xB0u ||
      bpos != body_len) {
    return false;
  }
  size_t nodes = 0;
  struct AdhocPlistVal* root = adhoc_der_parse_dict_body(body + dpos, dlen, 0u, &nodes);
  if (!root) return false;
  *out_dict = root;
  return true;
}

static inline void adhoc_plist_emit_indent(struct AdhocBytes* x, unsigned tabs) {
  for (unsigned i = 0; i < tabs; ++i) adhoc_bytes_put(x, "\t", 1u);
}

static inline void adhoc_plist_emit_xml_val(struct AdhocBytes* x, const struct AdhocPlistVal* v,
                                            unsigned tabs) {
  if (v->kind == ADHOC_PLIST_BOOL) {
    adhoc_plist_emit_indent(x, tabs);
    adhoc_bytes_str(x, v->u.b ? "<true/>\n" : "<false/>\n");
  } else if (v->kind == ADHOC_PLIST_INT) {
    char num[32];
    snprintf(num, sizeof num, "%lld", (long long)v->u.i);
    adhoc_plist_emit_indent(x, tabs);
    adhoc_bytes_str(x, "<integer>");
    adhoc_bytes_str(x, num);
    adhoc_bytes_str(x, "</integer>\n");
  } else if (v->kind == ADHOC_PLIST_STRING) {
    adhoc_plist_emit_indent(x, tabs);
    adhoc_bytes_str(x, "<string>");
    adhoc_bytes_xml_text(x, v->u.s);
    adhoc_bytes_str(x, "</string>\n");
  } else if (v->kind == ADHOC_PLIST_ARRAY) {
    adhoc_plist_emit_indent(x, tabs);
    if (v->u.arr.count == 0) {
      adhoc_bytes_str(x, "<array/>\n");
      return;
    }
    adhoc_bytes_str(x, "<array>\n");
    for (size_t i = 0; i < v->u.arr.count; ++i) {
      adhoc_plist_emit_xml_val(x, v->u.arr.items[i], tabs + 1u);
    }
    adhoc_plist_emit_indent(x, tabs);
    adhoc_bytes_str(x, "</array>\n");
  } else if (v->kind == ADHOC_PLIST_DICT) {
    adhoc_plist_emit_indent(x, tabs);
    if (v->u.dict.count == 0 && tabs > 0) {
      adhoc_bytes_str(x, "<dict/>\n");
      return;
    }
    adhoc_bytes_str(x, "<dict>\n");
    for (size_t i = 0; i < v->u.dict.count; ++i) {
      adhoc_plist_emit_indent(x, tabs + 1u);
      adhoc_bytes_str(x, "<key>");
      adhoc_bytes_xml_text(x, v->u.dict.entries[i].key);
      adhoc_bytes_str(x, "</key>\n");
      adhoc_plist_emit_xml_val(x, v->u.dict.entries[i].val, tabs + 1u);
    }
    adhoc_plist_emit_indent(x, tabs);
    adhoc_bytes_str(x, "</dict>\n");
  }
}

static inline void adhoc_plist_emit_der_val(struct AdhocBytes* b, const struct AdhocPlistVal* v) {
  if (v->kind == ADHOC_PLIST_BOOL) {
    uint8_t val = v->u.b ? 0xFFu : 0x00u;
    adhoc_bytes_der(b, 0x01u, &val, 1u);
  } else if (v->kind == ADHOC_PLIST_INT) {
    adhoc_bytes_der_int(b, v->u.i);
  } else if (v->kind == ADHOC_PLIST_STRING) {
    adhoc_bytes_der_string(b, v->u.s);
  } else if (v->kind == ADHOC_PLIST_ARRAY) {
    struct AdhocBytes inner = {NULL, 0, 0, false};
    for (size_t i = 0; i < v->u.arr.count; ++i) adhoc_plist_emit_der_val(&inner, v->u.arr.items[i]);
    if (inner.failed) b->failed = true;
    adhoc_bytes_der(b, 0x30u, inner.data, inner.len);
    free(inner.data);
  } else if (v->kind == ADHOC_PLIST_DICT) {
    struct AdhocBytes inner = {NULL, 0, 0, false};
    for (size_t i = 0; i < v->u.dict.count; ++i) {
      struct AdhocBytes ev = {NULL, 0, 0, false};
      adhoc_plist_emit_der_val(&ev, v->u.dict.entries[i].val);
      adhoc_bytes_der_entry(&inner, v->u.dict.entries[i].key, &ev);
      free(ev.data);
    }
    if (inner.failed) b->failed = true;
    adhoc_bytes_der(b, 0xB0u, inner.data, inner.len);
    free(inner.data);
  }
}

static inline bool adhoc_plist_emit(const struct AdhocPlistVal* root, uint8_t** xml, size_t* xml_len,
                                    uint8_t** der, size_t* der_len) {
  *xml = *der = NULL;
  *xml_len = *der_len = 0;
  if (!root || root->kind != ADHOC_PLIST_DICT) return false;

  struct AdhocBytes x = {NULL, 0, 0, false};
  adhoc_bytes_str(&x,
                  "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                  "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                  "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                  "<plist version=\"1.0\">\n");
  adhoc_plist_emit_xml_val(&x, root, 0u);
  adhoc_bytes_str(&x, "</plist>\n");

  struct AdhocBytes d = {NULL, 0, 0, false}, body = {NULL, 0, 0, false}, dict_tlv = {NULL, 0, 0, false};
  adhoc_plist_emit_der_val(&dict_tlv, root);
  static const uint8_t kVersion[] = {0x02u, 0x01u, 0x01u};
  adhoc_bytes_put(&body, kVersion, sizeof kVersion);
  adhoc_bytes_put(&body, dict_tlv.data, dict_tlv.len);
  if (dict_tlv.failed) body.failed = true;
  adhoc_bytes_der(&d, 0x70u, body.data, body.len);
  if (body.failed) d.failed = true;
  free(dict_tlv.data);
  free(body.data);
  if (x.failed || d.failed) {
    free(x.data);
    free(d.data);
    return false;
  }
  *xml = x.data;
  *xml_len = x.len;
  *der = d.data;
  *der_len = d.len;
  return true;
}

// ---- Mach-O ad-hoc signing -----------------------------------------------------------------

static inline void adhoc_track_end(uint64_t* max_end, uint64_t off, uint64_t sz) {
  if (sz == 0 || off > UINT64_MAX - sz) return;
  if (off + sz > *max_end) *max_end = off + sz;
}

static inline bool adhoc_plist_equal(const struct AdhocPlistVal* a, const struct AdhocPlistVal* b) {
  if (a == b) return true;
  if (!a || !b || a->kind != b->kind) return false;
  if (a->kind == ADHOC_PLIST_BOOL) return a->u.b == b->u.b;
  if (a->kind == ADHOC_PLIST_INT) return a->u.i == b->u.i;
  if (a->kind == ADHOC_PLIST_STRING) return strcmp(a->u.s, b->u.s) == 0;
  if (a->kind == ADHOC_PLIST_ARRAY) {
    if (a->u.arr.count != b->u.arr.count) return false;
    for (size_t i = 0; i < a->u.arr.count; ++i) {
      if (!adhoc_plist_equal(a->u.arr.items[i], b->u.arr.items[i])) return false;
    }
    return true;
  }
  if (a->kind == ADHOC_PLIST_DICT) {
    if (a->u.dict.count != b->u.dict.count) return false;
    for (size_t i = 0; i < a->u.dict.count; ++i) {
      const struct AdhocPlistVal* other = adhoc_plist_dict_find(b, a->u.dict.entries[i].key);
      if (!other || !adhoc_plist_equal(a->u.dict.entries[i].val, other)) return false;
    }
    return true;
  }
  return false;
}

enum AdhocEntsPrep {
  ADHOC_ENTS_USE_CALLER = 0,
  ADHOC_ENTS_USE_MERGED = 1,
  ADHOC_ENTS_SKIP = 2,
  ADHOC_ENTS_ERROR = 3,
};

// The XML and DER entitlement payloads of the SuperBlob at [cs_off, cs_off + cs_size), without
// their blob headers. False when the SuperBlob is not one this signer writes.
static inline bool adhoc_ents_payloads(const uint8_t* slice, size_t slice_len, uint32_t cs_off,
                                       uint32_t cs_size, const uint8_t** xml_p, size_t* xml_n,
                                       const uint8_t** der_p, size_t* der_n) {
  *xml_p = *der_p = NULL;
  *xml_n = *der_n = 0;
  if (cs_off > slice_len || cs_size > slice_len - cs_off || cs_size < 12u) return false;
  const uint8_t* sb = slice + cs_off;
  if (adhoc_be32(sb) != ADHOC_CSMAGIC_EMBEDDED_SIGNATURE) return false;
  uint32_t sb_len = adhoc_be32(sb + 4);
  uint32_t count = adhoc_be32(sb + 8);
  if (sb_len < 12u || sb_len > cs_size || count > 64u) return false;
  if (12u + (uint64_t)count * 8u > sb_len) return false;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t type = adhoc_be32(sb + 12u + (size_t)i * 8u);
    uint32_t boff = adhoc_be32(sb + 16u + (size_t)i * 8u);
    if (boff > sb_len || sb_len - boff < ADHOC_BLOB_HEADER_SIZE) return false;
    uint32_t bmagic = adhoc_be32(sb + boff);
    uint32_t blen = adhoc_be32(sb + boff + 4);
    if (blen < ADHOC_BLOB_HEADER_SIZE || blen > sb_len - boff) return false;
    const uint8_t* payload = sb + boff + ADHOC_BLOB_HEADER_SIZE;
    size_t plen = (size_t)(blen - ADHOC_BLOB_HEADER_SIZE);
    if (type == ADHOC_CSSLOT_ENTITLEMENTS) {
      if (*xml_p || bmagic != ADHOC_CSMAGIC_EMBEDDED_ENTITLEMENTS) return false;
      *xml_p = payload;
      *xml_n = plen;
    } else if (type == ADHOC_CSSLOT_DER_ENTITLEMENTS) {
      if (*der_p || bmagic != ADHOC_CSMAGIC_EMBEDDED_DER_ENTITLEMENTS) return false;
      *der_p = payload;
      *der_n = plen;
    }
  }
  return true;
}

// The caller's set is the whole set, except the two keys an install must carry over: the app
// groups the installer was asked to sign in (scripts/install-ipa.sh signs an unsigned app with a
// shared group), and the keychain group of an app that is already installed, whose saved items
// stay under it.
static inline enum AdhocEntsPrep adhoc_prepare_replace_entitlements(
    const uint8_t* slice, size_t slice_len, uint32_t cs_off, uint32_t cs_size,
    const struct AdhocSignInfo* info, uint8_t** merged_xml, size_t* merged_xml_len,
    uint8_t** merged_der, size_t* merged_der_len) {
  struct AdhocPlistVal* caller = NULL;
  struct AdhocPlistVal* existing = NULL;
  struct AdhocPlistVal* existing_der = NULL;
  const uint8_t *xml_p = NULL, *der_p = NULL;
  size_t xml_n = 0, der_n = 0;
  enum AdhocEntsPrep res = ADHOC_ENTS_ERROR;
  static const char* const kCarried[] = {"com.apple.security.application-groups"};

  const bool caller_ok = (info && info->ents_xml && info->ents_xml_len > 0)
                             ? adhoc_plist_parse_xml(info->ents_xml, info->ents_xml_len, &caller)
                             : (info && info->ents_der && info->ents_der_len > 0 &&
                                adhoc_plist_parse_der(info->ents_der, info->ents_der_len, &caller));
  if (!caller_ok) goto done;

  if (adhoc_ents_payloads(slice, slice_len, cs_off, cs_size, &xml_p, &xml_n, &der_p, &der_n)) {
    if (xml_p && !adhoc_plist_parse_xml(xml_p, xml_n, &existing)) existing = NULL;
    // A signature can carry the DER form alone, or name a key in only one of the two.
    if (der_p && !adhoc_plist_parse_der(der_p, der_n, &existing_der)) existing_der = NULL;
    if (!existing) existing = existing_der;
  }

  for (size_t i = 0; i < sizeof kCarried / sizeof kCarried[0]; ++i) {
    const struct AdhocPlistVal* held = existing ? adhoc_plist_dict_find(existing, kCarried[i]) : NULL;
    struct AdhocPlistVal* clone = NULL;
    // An app group the caller already names is the caller's to set.
    if (adhoc_plist_dict_find(caller, kCarried[i])) continue;
    if (!held && existing_der) held = adhoc_plist_dict_find(existing_der, kCarried[i]);
    if (!held) continue;
    clone = adhoc_plist_clone(held);
    if (!clone || !adhoc_plist_dict_put(caller, kCarried[i], clone)) {
      adhoc_plist_free(clone);
      goto done;
    }
  }
  adhoc_plist_sort(caller);
  if (adhoc_plist_emit(caller, merged_xml, merged_xml_len, merged_der, merged_der_len))
    res = ADHOC_ENTS_USE_MERGED;

done:
  adhoc_plist_free(caller);
  if (existing != existing_der) adhoc_plist_free(existing_der);
  adhoc_plist_free(existing);
  return res;
}

// Inspects the existing SuperBlob at [cs_off, cs_off + cs_size). If it carries neither
// application-identifier nor keychain-access-groups at the top level, merges the caller's
// keychain entitlements into any existing entitlement slots and produces sorted XML + DER.
// With info->replace_entitlements the caller's set is the whole set, apart from the keys
// adhoc_prepare_replace_entitlements carries over.
static inline enum AdhocEntsPrep adhoc_prepare_resign_entitlements(
    const uint8_t* slice, size_t slice_len, uint32_t cs_off, uint32_t cs_size,
    const struct AdhocSignInfo* info, uint8_t** merged_xml, size_t* merged_xml_len,
    uint8_t** merged_der, size_t* merged_der_len) {
  *merged_xml = *merged_der = NULL;
  *merged_xml_len = *merged_der_len = 0;
  if (info && info->replace_entitlements)
    return adhoc_prepare_replace_entitlements(slice, slice_len, cs_off, cs_size, info, merged_xml,
                                              merged_xml_len, merged_der, merged_der_len);
  const uint8_t *xml_p = NULL, *der_p = NULL;
  size_t xml_n = 0, der_n = 0;
  if (!adhoc_ents_payloads(slice, slice_len, cs_off, cs_size, &xml_p, &xml_n, &der_p, &der_n))
    return ADHOC_ENTS_SKIP;
  const bool has_xml = xml_p != NULL, has_der = der_p != NULL;
  if (!has_xml && !has_der) return ADHOC_ENTS_USE_CALLER;

  struct AdhocPlistVal *xml_dict = NULL, *der_dict = NULL, *caller_dict = NULL, *base = NULL;
  enum AdhocEntsPrep res = ADHOC_ENTS_SKIP;
  bool caller_ok = false;
  if (has_der && (!adhoc_plist_parse_der(der_p, der_n, &der_dict) || adhoc_plist_has_keychain(der_dict))) {
    goto done;
  }
  if (has_xml && (!adhoc_plist_parse_xml(xml_p, xml_n, &xml_dict) || adhoc_plist_has_keychain(xml_dict))) {
    goto done;
  }

  base = xml_dict ? xml_dict : der_dict;
  if (xml_dict && der_dict) {
    for (size_t i = 0; i < der_dict->u.dict.count; ++i) {
      const char* k = der_dict->u.dict.entries[i].key;
      const struct AdhocPlistVal* existing = adhoc_plist_dict_find(base, k);
      if (existing) {
        if (!adhoc_plist_equal(existing, der_dict->u.dict.entries[i].val)) goto done;
      } else {
        struct AdhocPlistVal* clone = adhoc_plist_clone(der_dict->u.dict.entries[i].val);
        if (!clone || !adhoc_plist_dict_put(base, k, clone)) {
          adhoc_plist_free(clone);
          res = ADHOC_ENTS_ERROR;
          goto done;
        }
      }
    }
  }

  caller_ok = (info && info->ents_xml && info->ents_xml_len > 0)
                  ? adhoc_plist_parse_xml(info->ents_xml, info->ents_xml_len, &caller_dict)
                  : (info && info->ents_der && info->ents_der_len > 0 &&
                     adhoc_plist_parse_der(info->ents_der, info->ents_der_len, &caller_dict));
  if (!caller_ok) goto done;

  for (size_t i = 0; i < caller_dict->u.dict.count; ++i) {
    const char* key = caller_dict->u.dict.entries[i].key;
    struct AdhocPlistVal* existing = (struct AdhocPlistVal*)adhoc_plist_dict_find(base, key);
    if (strcmp(key, "com.apple.developer.icloud-services") == 0 && existing &&
        existing->kind == ADHOC_PLIST_ARRAY) {
      bool has_ck = false;
      for (size_t j = 0; j < existing->u.arr.count; ++j) {
        const struct AdhocPlistVal* item = existing->u.arr.items[j];
        if (item && item->kind == ADHOC_PLIST_STRING && item->u.s &&
            (strcmp(item->u.s, "CloudKit") == 0 ||
             strcmp(item->u.s, "CloudKit-Anonymous") == 0)) {
          has_ck = true;
          break;
        }
      }
      if (!has_ck) {
        struct AdhocPlistVal* ck = adhoc_plist_new(ADHOC_PLIST_STRING, NULL);
        if (!ck || !(ck->u.s = adhoc_strdup_len("CloudKit", 8)) ||
            !adhoc_plist_arr_push(existing, ck)) {
          adhoc_plist_free(ck);
          res = ADHOC_ENTS_ERROR;
          goto done;
        }
      }
      continue;
    }
    if (strncmp(key, "com.apple.developer.icloud-", 27) == 0 && existing) {
      continue;
    }
    struct AdhocPlistVal* clone = adhoc_plist_clone(caller_dict->u.dict.entries[i].val);
    if (!clone || !adhoc_plist_dict_put(base, key, clone)) {
      adhoc_plist_free(clone);
      res = ADHOC_ENTS_ERROR;
      goto done;
    }
  }
  adhoc_plist_sort(base);
  if (!adhoc_plist_emit(base, merged_xml, merged_xml_len, merged_der, merged_der_len)) {
    res = ADHOC_ENTS_ERROR;
    goto done;
  }
  res = ADHOC_ENTS_USE_MERGED;

done:
  adhoc_plist_free(xml_dict);
  adhoc_plist_free(der_dict);
  adhoc_plist_free(caller_dict);
  return res;
}

// Signs one thin 64-bit arm64 Mach-O slice. On ADHOC_SIGN_SIGNED, *out_buf is malloc'd.
static inline enum AdhocSignResult adhoc_sign_slice(const uint8_t* slice, size_t slice_len,
                                                    const struct AdhocSignInfo* info,
                                                    uint8_t** out_buf, size_t* out_len) {
  *out_buf = NULL;
  *out_len = 0;
  if (slice_len < 32u) return ADHOC_SIGN_SKIPPED;

  uint32_t magic = adhoc_le32(slice);
  if (magic != ADHOC_MH_MAGIC_64) return ADHOC_SIGN_SKIPPED;

  uint32_t cputype = adhoc_le32(slice + 4);
  uint32_t filetype = adhoc_le32(slice + 12);
  uint32_t ncmds = adhoc_le32(slice + 16);
  uint32_t sizeofcmds = adhoc_le32(slice + 20);
  if (cputype != ADHOC_CPU_TYPE_ARM64) return ADHOC_SIGN_SKIPPED;
  if (filetype != ADHOC_MH_EXECUTE && filetype != ADHOC_MH_DYLIB &&
      filetype != ADHOC_MH_DYLINKER && filetype != ADHOC_MH_BUNDLE) {
    return ADHOC_SIGN_SKIPPED;
  }

  uint64_t cmds_end = 32u + (uint64_t)sizeofcmds;
  if (cmds_end > slice_len) return ADHOC_SIGN_ERROR;

  bool has_text = false, has_linkedit = false;
  uint64_t text_fileoff = 0, text_filesize = 0;
  uint64_t le_vmaddr = 0, le_vmsize = 0, le_fileoff = 0, le_filesize = 0;
  uint64_t le_cmd_off = 0;
  uint64_t max_vm_end_other = 0;
  uint64_t min_sect_off = UINT64_MAX;
  uint64_t max_le_end = 0;
  bool has_cs_cmd = false;
  uint64_t cs_cmd_off = 0;
  uint32_t old_cs_off = 0;
  uint32_t old_cs_size = 0;
  bool want_ents = info && ((info->ents_xml && info->ents_xml_len > 0) ||
                            (info->ents_der && info->ents_der_len > 0));

  uint64_t off = 32u;
  for (uint32_t i = 0; i < ncmds; ++i) {
    if (off + 8u > cmds_end) return ADHOC_SIGN_ERROR;
    uint32_t cmd = adhoc_le32(slice + off);
    uint32_t cmdsize = adhoc_le32(slice + off + 4);
    if (cmdsize < 8u || (cmdsize & 3u) != 0 || off + cmdsize > cmds_end) return ADHOC_SIGN_ERROR;

    if (cmd == ADHOC_LC_CODE_SIGNATURE) {
      if (cmdsize < 16u || has_cs_cmd) return ADHOC_SIGN_ERROR;
      has_cs_cmd = true;
      cs_cmd_off = off;
      old_cs_off = adhoc_le32(slice + off + 8);
      old_cs_size = adhoc_le32(slice + off + 12);
      if (old_cs_size > 0) {
        if (!want_ents || (info && info->keep_existing_signature)) {
          return ADHOC_SIGN_SKIPPED;
        }
      }
    } else if (cmd == ADHOC_LC_SEGMENT_64) {
      if (cmdsize < 72u) return ADHOC_SIGN_ERROR;
      const char* segname = (const char*)(slice + off + 8);
      uint64_t vmaddr = adhoc_le64(slice + off + 24);
      uint64_t vmsize = adhoc_le64(slice + off + 32);
      uint64_t fileoff = adhoc_le64(slice + off + 40);
      uint64_t filesize = adhoc_le64(slice + off + 48);
      uint32_t nsects = adhoc_le32(slice + off + 64);
      if (72u + (uint64_t)nsects * 80u > cmdsize) return ADHOC_SIGN_ERROR;

      if (strncmp(segname, "__LINKEDIT", 16) == 0) {
        has_linkedit = true;
        le_cmd_off = off;
        le_vmaddr = vmaddr;
        le_vmsize = vmsize;
        le_fileoff = fileoff;
        le_filesize = filesize;
      } else {
        if (strncmp(segname, "__TEXT", 16) == 0) {
          has_text = true;
          text_fileoff = fileoff;
          text_filesize = filesize;
        }
        if (vmaddr > UINT64_MAX - vmsize) return ADHOC_SIGN_ERROR;
        if (vmaddr + vmsize > max_vm_end_other) max_vm_end_other = vmaddr + vmsize;
      }
      uint64_t soff = off + 72u;
      for (uint32_t s = 0; s < nsects; ++s) {
        uint32_t sect_off = adhoc_le32(slice + soff + 48);
        if (sect_off > 0 && sect_off < min_sect_off) min_sect_off = sect_off;
        soff += 80u;
      }
    } else if (cmd == ADHOC_LC_SYMTAB) {
      if (cmdsize < 24u) return ADHOC_SIGN_ERROR;
      adhoc_track_end(&max_le_end, adhoc_le32(slice + off + 8),
                      (uint64_t)adhoc_le32(slice + off + 12) * 16u);
      adhoc_track_end(&max_le_end, adhoc_le32(slice + off + 16), adhoc_le32(slice + off + 20));
    } else if (cmd == ADHOC_LC_DYSYMTAB) {
      if (cmdsize < 80u) return ADHOC_SIGN_ERROR;
      adhoc_track_end(&max_le_end, adhoc_le32(slice + off + 32), (uint64_t)adhoc_le32(slice + off + 36) * 8u);
      adhoc_track_end(&max_le_end, adhoc_le32(slice + off + 40), (uint64_t)adhoc_le32(slice + off + 44) * 56u);
      adhoc_track_end(&max_le_end, adhoc_le32(slice + off + 48), (uint64_t)adhoc_le32(slice + off + 52) * 4u);
      adhoc_track_end(&max_le_end, adhoc_le32(slice + off + 56), (uint64_t)adhoc_le32(slice + off + 60) * 4u);
      adhoc_track_end(&max_le_end, adhoc_le32(slice + off + 64), (uint64_t)adhoc_le32(slice + off + 68) * 8u);
      adhoc_track_end(&max_le_end, adhoc_le32(slice + off + 72), (uint64_t)adhoc_le32(slice + off + 76) * 8u);
    } else if (cmd == ADHOC_LC_DYLD_INFO || cmd == ADHOC_LC_DYLD_INFO_ONLY) {
      if (cmdsize < 48u) return ADHOC_SIGN_ERROR;
      for (unsigned k = 0; k < 5; ++k) {
        adhoc_track_end(&max_le_end, adhoc_le32(slice + off + 8 + k * 8u),
                        adhoc_le32(slice + off + 12 + k * 8u));
      }
    } else if (cmd == ADHOC_LC_FUNCTION_STARTS || cmd == ADHOC_LC_DATA_IN_CODE ||
               cmd == ADHOC_LC_DYLIB_CODE_SIGN_DRS || cmd == ADHOC_LC_LINKER_OPTIMIZATION_HINT ||
               cmd == ADHOC_LC_DYLD_EXPORTS_TRIE || cmd == ADHOC_LC_DYLD_CHAINED_FIXUPS) {
      if (cmdsize < 16u) return ADHOC_SIGN_ERROR;
      adhoc_track_end(&max_le_end, adhoc_le32(slice + off + 8), adhoc_le32(slice + off + 12));
    }
    off += cmdsize;
  }
  if (off != cmds_end) return ADHOC_SIGN_ERROR;

  bool replacing = has_cs_cmd && old_cs_size > 0;
  enum AdhocSignResult layout_fail = replacing ? ADHOC_SIGN_SKIPPED : ADHOC_SIGN_ERROR;
  if (!has_text || !has_linkedit) return layout_fail;
  if (le_fileoff > slice_len || le_filesize > slice_len - le_fileoff ||
      le_fileoff + le_filesize != slice_len) {
    return layout_fail;
  }
  if (le_vmaddr < max_vm_end_other) return layout_fail;

  uint64_t copy_len = slice_len;
  uint8_t *merged_xml = NULL, *merged_der = NULL;
  size_t merged_xml_len = 0, merged_der_len = 0;
  const uint8_t* use_xml = info ? info->ents_xml : NULL;
  size_t use_xml_len = info ? info->ents_xml_len : 0u;
  const uint8_t* use_der = info ? info->ents_der : NULL;
  size_t use_der_len = info ? info->ents_der_len : 0u;

  if (replacing) {
    // Only replace an existing signature cleanly sitting at the tail of __LINKEDIT, and after
    // the load commands: only the bytes before it are kept, and the commands are written to.
    if (old_cs_off < le_fileoff || old_cs_off < max_le_end || old_cs_off < cmds_end || old_cs_off > slice_len ||
        old_cs_size > slice_len - old_cs_off) {
      return ADHOC_SIGN_SKIPPED;
    }
    for (uint64_t i = (uint64_t)old_cs_off + old_cs_size; i < slice_len; ++i) {
      if (slice[i] != 0) return ADHOC_SIGN_SKIPPED;
    }
    copy_len = old_cs_off;
    uint64_t check_off = adhoc_align_up(copy_len, 16u);
    if (check_off > UINT32_MAX || check_off < max_le_end) return ADHOC_SIGN_SKIPPED;

    enum AdhocEntsPrep prep = adhoc_prepare_resign_entitlements(
        slice, slice_len, old_cs_off, old_cs_size, info, &merged_xml, &merged_xml_len,
        &merged_der, &merged_der_len);
    if (prep == ADHOC_ENTS_SKIP) return ADHOC_SIGN_SKIPPED;
    if (prep == ADHOC_ENTS_ERROR) return ADHOC_SIGN_ERROR;
    if (prep == ADHOC_ENTS_USE_MERGED) {
      use_xml = merged_xml;
      use_xml_len = merged_xml_len;
      use_der = merged_der;
      use_der_len = merged_der_len;
    }
  }

  if (!has_cs_cmd) {
    if (cmds_end + 16u > copy_len || cmds_end + 16u > min_sect_off) {
      free(merged_xml);
      free(merged_der);
      return ADHOC_SIGN_ERROR;
    }
    for (uint64_t i = 0; i < 16u; ++i) {
      if (slice[cmds_end + i] != 0) {
        free(merged_xml);
        free(merged_der);
        return ADHOC_SIGN_ERROR;
      }
    }
  }

  uint64_t dataoff = adhoc_align_up(copy_len, 16u);
  if (dataoff > UINT32_MAX || dataoff < max_le_end) {
    free(merged_xml);
    free(merged_der);
    return ADHOC_SIGN_ERROR;
  }

  const char* identifier = info ? info->identifier : NULL;
  const char* ident = (identifier && identifier[0]) ? identifier : "app";
  size_t ident_len = strlen(ident) + 1u;
  const char* team = (info && info->team_id && info->team_id[0]) ? info->team_id : NULL;
  size_t team_len = team ? strlen(team) + 1u : 0u;
  size_t xml_len = use_xml ? use_xml_len : 0u;
  size_t der_len = use_der ? use_der_len : 0u;
  if (ident_len > 1024u || team_len > 64u || xml_len > (1u << 20) || der_len > (1u << 20)) {
    free(merged_xml);
    free(merged_der);
    return ADHOC_SIGN_ERROR;
  }
  // With entitlements come an empty requirements set and one blob for each encoding given;
  // the CodeDirectory's special slots reach down to the last of them.
  bool has_ents = xml_len > 0 || der_len > 0;
  uint32_t n_special = der_len ? ADHOC_CSSLOT_DER_ENTITLEMENTS : (has_ents ? ADHOC_CSSLOT_ENTITLEMENTS : 0u);
  uint32_t n_blobs = 1u + (has_ents ? 1u : 0u) + (xml_len ? 1u : 0u) + (der_len ? 1u : 0u);
  uint64_t req_size = has_ents ? ADHOC_REQUIREMENTS_SIZE : 0u;
  uint64_t xml_size = xml_len ? ADHOC_BLOB_HEADER_SIZE + xml_len : 0u;
  uint64_t der_size = der_len ? ADHOC_BLOB_HEADER_SIZE + der_len : 0u;

  uint64_t n_code_slots_64 = (dataoff + ADHOC_PAGE_SIZE - 1u) / ADHOC_PAGE_SIZE;
  if (n_code_slots_64 > (UINT32_MAX / ADHOC_CS_HASH_SIZE)) {
    free(merged_xml);
    free(merged_der);
    return ADHOC_SIGN_ERROR;
  }
  uint32_t n_code_slots = (uint32_t)n_code_slots_64;

  uint64_t sb_header_64 = 12u + 8u * (uint64_t)n_blobs;
  uint64_t cd_hash_offset_64 = ADHOC_CD_HEADER_SIZE + ident_len + team_len + (uint64_t)n_special * ADHOC_CS_HASH_SIZE;
  uint64_t cd_len_64 = cd_hash_offset_64 + (uint64_t)n_code_slots * ADHOC_CS_HASH_SIZE;
  uint64_t sb_len_64 = sb_header_64 + cd_len_64 + req_size + xml_size + der_size;
  uint64_t datasize_64 = adhoc_align_up(sb_len_64, 16u);
  if (datasize_64 > UINT32_MAX || dataoff > UINT64_MAX - datasize_64) {
    free(merged_xml);
    free(merged_der);
    return ADHOC_SIGN_ERROR;
  }

  uint32_t cd_hash_offset = (uint32_t)cd_hash_offset_64;
  uint32_t cd_len = (uint32_t)cd_len_64;
  uint32_t sb_len = (uint32_t)sb_len_64;
  uint32_t datasize = (uint32_t)datasize_64;
  uint64_t new_slice_len = dataoff + datasize;
  if (new_slice_len > SIZE_MAX) {
    free(merged_xml);
    free(merged_der);
    return ADHOC_SIGN_ERROR;
  }

  uint64_t new_le_filesize = new_slice_len - le_fileoff;
  uint64_t new_le_vmsize = adhoc_align_up(new_le_filesize, ADHOC_PAGE_SIZE);
  if (new_le_vmsize < le_vmsize) new_le_vmsize = le_vmsize;

  uint8_t* buf = (uint8_t*)calloc(1, (size_t)new_slice_len);
  if (!buf) {
    free(merged_xml);
    free(merged_der);
    return ADHOC_SIGN_ERROR;
  }
  memcpy(buf, slice, (size_t)copy_len);

  // Update Mach-O header, LC_CODE_SIGNATURE, and __LINKEDIT before hashing pages.
  if (has_cs_cmd) {
    adhoc_put_le32(buf + cs_cmd_off + 8, (uint32_t)dataoff);
    adhoc_put_le32(buf + cs_cmd_off + 12, datasize);
  } else {
    adhoc_put_le32(buf + 16, ncmds + 1u);
    adhoc_put_le32(buf + 20, sizeofcmds + 16u);
    adhoc_put_le32(buf + cmds_end + 0, ADHOC_LC_CODE_SIGNATURE);
    adhoc_put_le32(buf + cmds_end + 4, 16u);
    adhoc_put_le32(buf + cmds_end + 8, (uint32_t)dataoff);
    adhoc_put_le32(buf + cmds_end + 12, datasize);
  }
  adhoc_put_le64(buf + le_cmd_off + 32, new_le_vmsize);
  adhoc_put_le64(buf + le_cmd_off + 48, new_le_filesize);

  // Write CS_SuperBlob (its index, then the CodeDirectory and the other blobs in slot order).
  uint8_t* sb = buf + dataoff;
  adhoc_put_be32(sb + 0, ADHOC_CSMAGIC_EMBEDDED_SIGNATURE);
  adhoc_put_be32(sb + 4, sb_len);
  adhoc_put_be32(sb + 8, n_blobs);
  uint32_t blob_off = (uint32_t)sb_header_64, index = 12u;
  adhoc_put_be32(sb + index, ADHOC_CSSLOT_CODEDIRECTORY);
  adhoc_put_be32(sb + index + 4, blob_off);
  uint8_t* cd = sb + blob_off;
  blob_off += cd_len;
  index += 8u;
  uint8_t* special[ADHOC_CSSLOT_DER_ENTITLEMENTS + 1] = {0};
  uint32_t special_len[ADHOC_CSSLOT_DER_ENTITLEMENTS + 1] = {0};
  if (has_ents) {
    uint8_t* req = sb + blob_off;
    adhoc_put_be32(req + 0, ADHOC_CSMAGIC_REQUIREMENTS);
    adhoc_put_be32(req + 4, ADHOC_REQUIREMENTS_SIZE);
    adhoc_put_be32(req + 8, 0u);
    special[ADHOC_CSSLOT_REQUIREMENTS] = req;
    special_len[ADHOC_CSSLOT_REQUIREMENTS] = ADHOC_REQUIREMENTS_SIZE;
    adhoc_put_be32(sb + index, ADHOC_CSSLOT_REQUIREMENTS);
    adhoc_put_be32(sb + index + 4, blob_off);
    blob_off += ADHOC_REQUIREMENTS_SIZE;
    index += 8u;
  }
  if (xml_len) {
    uint8_t* b = sb + blob_off;
    adhoc_put_be32(b + 0, ADHOC_CSMAGIC_EMBEDDED_ENTITLEMENTS);
    adhoc_put_be32(b + 4, (uint32_t)xml_size);
    memcpy(b + ADHOC_BLOB_HEADER_SIZE, use_xml, xml_len);
    special[ADHOC_CSSLOT_ENTITLEMENTS] = b;
    special_len[ADHOC_CSSLOT_ENTITLEMENTS] = (uint32_t)xml_size;
    adhoc_put_be32(sb + index, ADHOC_CSSLOT_ENTITLEMENTS);
    adhoc_put_be32(sb + index + 4, blob_off);
    blob_off += (uint32_t)xml_size;
    index += 8u;
  }
  if (der_len) {
    uint8_t* b = sb + blob_off;
    adhoc_put_be32(b + 0, ADHOC_CSMAGIC_EMBEDDED_DER_ENTITLEMENTS);
    adhoc_put_be32(b + 4, (uint32_t)der_size);
    memcpy(b + ADHOC_BLOB_HEADER_SIZE, use_der, der_len);
    special[ADHOC_CSSLOT_DER_ENTITLEMENTS] = b;
    special_len[ADHOC_CSSLOT_DER_ENTITLEMENTS] = (uint32_t)der_size;
    adhoc_put_be32(sb + index, ADHOC_CSSLOT_DER_ENTITLEMENTS);
    adhoc_put_be32(sb + index + 4, blob_off);
  }
  free(merged_xml);
  free(merged_der);

  adhoc_put_be32(cd + 0, ADHOC_CSMAGIC_CODEDIRECTORY);
  adhoc_put_be32(cd + 4, cd_len);
  adhoc_put_be32(cd + 8, ADHOC_CS_VERSION);
  adhoc_put_be32(cd + 12, ADHOC_CS_ADHOC);
  adhoc_put_be32(cd + 16, cd_hash_offset);
  adhoc_put_be32(cd + 20, ADHOC_CD_HEADER_SIZE);
  adhoc_put_be32(cd + 24, n_special);
  adhoc_put_be32(cd + 28, n_code_slots);
  adhoc_put_be32(cd + 32, (uint32_t)dataoff);
  cd[36] = (uint8_t)ADHOC_CS_HASH_SIZE;
  cd[37] = (uint8_t)ADHOC_CS_HASHTYPE_SHA256;
  cd[38] = 0u;  // platform
  cd[39] = (uint8_t)ADHOC_PAGE_LOG2;
  adhoc_put_be32(cd + 40, 0u);  // spare2
  adhoc_put_be32(cd + 44, 0u);  // scatterOffset
  adhoc_put_be32(cd + 48, team ? (uint32_t)(ADHOC_CD_HEADER_SIZE + ident_len) : 0u);  // teamOffset
  adhoc_put_be32(cd + 52, 0u);  // spare3
  adhoc_put_be64(cd + 56, 0u);  // codeLimit64
  adhoc_put_be64(cd + 64, text_fileoff);
  adhoc_put_be64(cd + 72, text_filesize);
  adhoc_put_be64(cd + 80, filetype == ADHOC_MH_EXECUTE ? ADHOC_CS_EXECSEG_MAIN_BINARY : 0u);

  memcpy(cd + ADHOC_CD_HEADER_SIZE, ident, ident_len);
  if (team) memcpy(cd + ADHOC_CD_HEADER_SIZE + ident_len, team, team_len);

  // Special slot N holds the hash of the blob of type N, at hashOffset - N * hashSize; the
  // slots of blobs not present stay zero.
  for (uint32_t slot = 1; slot <= n_special; ++slot) {
    if (special[slot]) adhoc_sha256(special[slot], special_len[slot], cd + cd_hash_offset - slot * ADHOC_CS_HASH_SIZE);
  }

  // Hash each 16 KiB page of [0, dataoff).
  uint8_t* hash_dst = cd + cd_hash_offset;
  for (uint32_t i = 0; i < n_code_slots; ++i) {
    uint64_t start = (uint64_t)i * ADHOC_PAGE_SIZE;
    size_t chunk = (size_t)((dataoff - start) < ADHOC_PAGE_SIZE ? (dataoff - start) : ADHOC_PAGE_SIZE);
    adhoc_sha256(buf + start, chunk, hash_dst + (size_t)i * ADHOC_CS_HASH_SIZE);
  }

  *out_buf = buf;
  *out_len = (size_t)new_slice_len;
  return ADHOC_SIGN_SIGNED;
}

// Signs an in-memory thin or fat Mach-O buffer. On ADHOC_SIGN_SIGNED, *out_buf is malloc'd.
static inline enum AdhocSignResult adhoc_sign_buffer(const uint8_t* data, size_t len,
                                                     const struct AdhocSignInfo* info,
                                                     uint8_t** out_buf, size_t* out_len) {
  *out_buf = NULL;
  *out_len = 0;
  if (len < 32u) return ADHOC_SIGN_SKIPPED;

  if (adhoc_le32(data) == ADHOC_MH_MAGIC_64) {
    return adhoc_sign_slice(data, len, info, out_buf, out_len);
  }
  if (adhoc_be32(data) != ADHOC_FAT_MAGIC_BE) return ADHOC_SIGN_SKIPPED;

  uint32_t nfat = adhoc_be32(data + 4);
  if (nfat == 0 || nfat > 32u) return ADHOC_SIGN_SKIPPED;  // also rejects Java .class files
  uint64_t hdr_end = 8u + (uint64_t)nfat * 20u;
  if (hdr_end > len) return ADHOC_SIGN_SKIPPED;

  struct {
    uint32_t cputype;
    uint32_t cpusubtype;
    uint32_t offset;
    uint32_t size;
    uint32_t align;
    uint8_t* signed_buf;
    size_t signed_len;
  } slices[32];
  memset(slices, 0, sizeof slices);

  bool any_signed = false;
  bool all_signed = true;  // every arm64 slice of the file, for a mandatory replacement
  enum AdhocSignResult res = ADHOC_SIGN_SKIPPED;
  uint64_t cursor = hdr_end;
  uint32_t new_off[32];
  uint32_t new_sz[32];
  uint8_t* fat = NULL;

  for (uint32_t i = 0; i < nfat; ++i) {
    const uint8_t* a = data + 8u + (size_t)i * 20u;
    slices[i].cputype = adhoc_be32(a + 0);
    slices[i].cpusubtype = adhoc_be32(a + 4);
    slices[i].offset = adhoc_be32(a + 8);
    slices[i].size = adhoc_be32(a + 12);
    slices[i].align = adhoc_be32(a + 16);
    if (slices[i].align > 20u || slices[i].offset < hdr_end || slices[i].offset > len ||
        slices[i].size > len - slices[i].offset) {
      res = ADHOC_SIGN_SKIPPED;
      goto cleanup;
    }
  }

  for (uint32_t i = 0; i < nfat; ++i) {
    if (slices[i].cputype != ADHOC_CPU_TYPE_ARM64) continue;
    enum AdhocSignResult sr = adhoc_sign_slice(data + slices[i].offset, slices[i].size, info,
                                               &slices[i].signed_buf, &slices[i].signed_len);
    if (sr == ADHOC_SIGN_ERROR) {
      res = ADHOC_SIGN_ERROR;
      goto cleanup;
    }
    if (sr == ADHOC_SIGN_SIGNED) any_signed = true;
    else all_signed = false;
  }

  if (!any_signed) {
    res = ADHOC_SIGN_SKIPPED;
    goto cleanup;
  }

  for (uint32_t i = 0; i < nfat; ++i) {
    uint64_t al = 1ULL << slices[i].align;
    cursor = adhoc_align_up(cursor, al);
    size_t slen = slices[i].signed_buf ? slices[i].signed_len : (size_t)slices[i].size;
    if (cursor > UINT32_MAX || slen > UINT32_MAX || cursor + slen > UINT32_MAX) {
      res = ADHOC_SIGN_ERROR;
      goto cleanup;
    }
    new_off[i] = (uint32_t)cursor;
    new_sz[i] = (uint32_t)slen;
    cursor += slen;
  }

  if (cursor > SIZE_MAX) {
    res = ADHOC_SIGN_ERROR;
    goto cleanup;
  }
  fat = (uint8_t*)calloc(1, (size_t)cursor);
  if (!fat) {
    res = ADHOC_SIGN_ERROR;
    goto cleanup;
  }
  adhoc_put_be32(fat + 0, ADHOC_FAT_MAGIC_BE);
  adhoc_put_be32(fat + 4, nfat);
  for (uint32_t i = 0; i < nfat; ++i) {
    uint8_t* a = fat + 8u + (size_t)i * 20u;
    adhoc_put_be32(a + 0, slices[i].cputype);
    adhoc_put_be32(a + 4, slices[i].cpusubtype);
    adhoc_put_be32(a + 8, new_off[i]);
    adhoc_put_be32(a + 12, new_sz[i]);
    adhoc_put_be32(a + 16, slices[i].align);
    const uint8_t* src = slices[i].signed_buf ? slices[i].signed_buf : (data + slices[i].offset);
    memcpy(fat + new_off[i], src, new_sz[i]);
  }

  *out_buf = fat;
  *out_len = (size_t)cursor;
  // A slice left as it was shipped would keep the entitlements it declared, so a mandatory
  // replacement that could not sign one is not a replacement.
  res = (info && info->replace_entitlements && !all_signed) ? ADHOC_SIGN_ERROR : ADHOC_SIGN_SIGNED;

cleanup:
  for (uint32_t i = 0; i < nfat; ++i) free(slices[i].signed_buf);
  return res;
}

static inline bool adhoc_write_all(int fd, const uint8_t* buf, size_t len) {
  size_t done = 0;
  while (done < len) {
    ssize_t n = write(fd, buf + done, len - done);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    done += (size_t)n;
  }
  return true;
}

static inline bool adhoc_read_all(int fd, uint8_t* buf, size_t len) {
  size_t done = 0;
  while (done < len) {
    ssize_t n = read(fd, buf + done, len - done);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return false;
    done += (size_t)n;
  }
  return true;
}

// The LC_CODE_SIGNATURE range of one thin 64-bit slice.
// 1: the load commands are well formed and carry LC_CODE_SIGNATURE, whose range is in *off and
// *size. 0: they are well formed and carry none, so the file declares no entitlements. -1: they
// are malformed or truncated, and what the file declares cannot be told from them.
static inline int adhoc_slice_cs_state(const uint8_t* slice, size_t len, uint32_t* off,
                                       uint32_t* size) {
  *off = *size = 0;
  if (len < 32u || adhoc_le32(slice) != ADHOC_MH_MAGIC_64) return -1;
  uint32_t ncmds = adhoc_le32(slice + 16);
  uint32_t sizeofcmds = adhoc_le32(slice + 20);
  uint64_t end = 32u + (uint64_t)sizeofcmds;
  if (end > len) return -1;
  uint64_t p = 32u;
  for (uint32_t i = 0; i < ncmds; ++i) {
    if (p + 8u > end) return -1;
    uint32_t cmd = adhoc_le32(slice + p);
    uint32_t cmdsize = adhoc_le32(slice + p + 4);
    if (cmdsize < 8u || (cmdsize & 3u) != 0 || p + cmdsize > end) return -1;
    if (cmd == ADHOC_LC_CODE_SIGNATURE) {
      if (cmdsize < 16u) return -1;
      *off = adhoc_le32(slice + p + 8);
      *size = adhoc_le32(slice + p + 12);
      return 1;
    }
    p += cmdsize;
  }
  // The count and sizeofcmds must agree: a header that describes more commands than it counts can
  // hold an LC_CODE_SIGNATURE the loop never reaches, and answering 0 would let a reader take the
  // file for one that declares no entitlements.
  if (p != end) return -1;
  return 0;
}

static inline bool adhoc_slice_cs_range(const uint8_t* slice, size_t len, uint32_t* off,
                                        uint32_t* size) {
  return adhoc_slice_cs_state(slice, len, off, size) == 1;
}

// The strings of `key` in a parsed entitlements value, one after another, each NUL-terminated.
static inline int adhoc_plist_value_strings(const struct AdhocPlistVal* v, char* out, size_t cap) {
  if (!v || !out || cap == 0) return 0;
  if (v->kind == ADHOC_PLIST_STRING) {
    size_t n = strlen(v->u.s);
    if (n + 1 > cap) return 0;
    memcpy(out, v->u.s, n + 1);
    return 1;
  }
  if (v->kind != ADHOC_PLIST_ARRAY) return 0;
  size_t used = 0;
  int count = 0;
  for (size_t i = 0; i < v->u.arr.count; ++i) {
    const struct AdhocPlistVal* item = v->u.arr.items[i];
    if (!item || item->kind != ADHOC_PLIST_STRING) continue;
    size_t n = strlen(item->u.s);
    // A short list is not the answer the caller asked for: say so instead of dropping a group.
    if (used + n + 1 > cap) return -1;
    memcpy(out + used, item->u.s, n + 1);
    used += n + 1;
    ++count;
  }
  return count;
}

// Reads exactly `n` bytes at `off` from `fd`, or false.
static inline bool adhoc_file_read_at(int fd, uint64_t off, void* buf, size_t n) {
  uint8_t* p = (uint8_t*)buf;
  size_t got = 0;
  while (got < n) {
    const ssize_t r = pread(fd, p + got, n - got, (off_t)(off + got));
    if (r <= 0) return false;
    got += (size_t)r;
  }
  return true;
}

// The strings of `key` in the entitlements of the Mach-O open at `fd`, of `file_size` bytes: 0
// when it has none, is not a Mach-O, or does not carry that key. Only the headers, the load
// commands and the signature are read, so the size of the executable costs nothing: the signer
// takes files up to 1 GiB, and an installed executable of any size the signer accepts is read
// here. The key is looked up in the XML entitlements and, when they lack it, in the DER ones.
static inline int adhoc_fd_entitlement_strings(int fd, uint64_t file_size, const char* key,
                                               char* out, size_t cap) {
  // A negative answer means the file carries a signature this reader could not read: the caller
  // must not treat that as "no entitlements", because an update that reads nothing would give the
  // app a new group and lock it out of the items its old group holds. Zero means the signature was
  // read and does not name the key.
  uint8_t head[32];
  if (file_size < 32u || !adhoc_file_read_at(fd, 0, head, 32)) return -1;
  uint64_t slice_off = 0, slice_size = file_size;
  if (adhoc_le32(head) == ADHOC_MH_MAGIC_64) {
    // Thin: the file is the slice.
  } else if (adhoc_be32(head) == ADHOC_FAT_MAGIC_BE) {
    const uint32_t nfat = adhoc_be32(head + 4);
    if (nfat == 0u || nfat > 32u) return -1;
    bool found = false;
    uint8_t arch[20];
    for (uint32_t i = 0; i < nfat && !found; ++i) {
      if (!adhoc_file_read_at(fd, 8u + (uint64_t)i * 20u, arch, 20)) return -1;
      if (adhoc_be32(arch + 0) != ADHOC_CPU_TYPE_ARM64) continue;
      const uint32_t off = adhoc_be32(arch + 8);
      const uint32_t size = adhoc_be32(arch + 12);
      if ((uint64_t)off > file_size || (uint64_t)size > file_size - off) continue;
      slice_off = off;
      slice_size = size;
      found = true;
    }
    if (!found) return -1;
  } else {
    return -1;
  }
  uint8_t mh[32];
  if (slice_size < 32u || !adhoc_file_read_at(fd, slice_off, mh, 32)) return -1;
  if (adhoc_le32(mh) != ADHOC_MH_MAGIC_64) return -1;
  const uint32_t sizeofcmds = adhoc_le32(mh + 20);
  if (sizeofcmds == 0u || sizeofcmds > (1u << 20) || 32u + (uint64_t)sizeofcmds > slice_size)
    return -1;
  // The header and its load commands, so adhoc_slice_cs_range() reads them as it reads a slice.
  uint8_t* cmds = (uint8_t*)malloc(32u + (size_t)sizeofcmds);
  if (!cmds) return -1;
  if (!adhoc_file_read_at(fd, slice_off, cmds, 32u + (size_t)sizeofcmds)) {
    free(cmds);
    return -1;
  }
  uint32_t cs_off = 0, cs_size = 0;
  const int cs_state = adhoc_slice_cs_state(cmds, 32u + (size_t)sizeofcmds, &cs_off, &cs_size);
  free(cmds);
  // A well formed command list with no signature command declares nothing; one that cannot be
  // walked says nothing, and an update must not read that as "no entitlements".
  if (cs_state < 0) return -1;
  if (cs_state == 0) return 0;
  if (cs_size < 12u || (uint64_t)cs_off + cs_size > slice_size || cs_size > (64u << 20)) return -1;
  uint8_t* blob = (uint8_t*)malloc(cs_size);
  if (!blob) return -1;
  if (!adhoc_file_read_at(fd, slice_off + cs_off, blob, cs_size)) {
    free(blob);
    return -1;
  }
  const uint8_t *xml_p = NULL, *der_p = NULL;
  size_t xml_n = 0, der_n = 0;
  int count = 0;
  bool read_one = false;
  if (!adhoc_ents_payloads(blob, cs_size, 0, cs_size, &xml_p, &xml_n, &der_p, &der_n)) {
    // A signature in a form this reader does not know: what it declares cannot be told, so an
    // update must stop rather than replace it with a group the app never had.
    free(blob);
    return -1;
  }
  bool unreadable = false;
  if (xml_p) {
    struct AdhocPlistVal* xml_dict = NULL;
    adhoc_plist_parse_xml(xml_p, xml_n, &xml_dict);
    if (xml_dict) {
      count = adhoc_plist_value_strings(adhoc_plist_dict_find(xml_dict, key), out, cap);
      adhoc_plist_free(xml_dict);
    } else {
      // An XML value this reader does not support says nothing about the key; the DER slot may
      // still carry it, so it is tried before the file is called unreadable.
      unreadable = true;
    }
  }
  // A key the XML slot does not carry can still be in the DER slot: both are read.
  if (count == 0 && der_p) {
    struct AdhocPlistVal* der_dict = NULL;
    adhoc_plist_parse_der(der_p, der_n, &der_dict);
    if (der_dict) {
      count = adhoc_plist_value_strings(adhoc_plist_dict_find(der_dict, key), out, cap);
      adhoc_plist_free(der_dict);
    } else {
      unreadable = true;
    }
  }
  free(blob);
  // A list the caller's buffer cannot hold is not a missing key: answering 0 would name no group
  // at all, and an update would sign with one the app never had.
  if (count < 0) return -1;
  if (count > 0) return count;
  // Nothing named the key. That is an answer only if every representation present was read.
  if (unreadable) return -1;
  return 0;
}

// Whether the Mach-O at `path` carries an arm64 slice. The signer signs arm64 only, so a bundle
// whose main executable is built for another architecture (a Watch companion is arm64_32) is left
// exactly as it shipped, and an installer that requires replacement must not demand it there.
static inline bool adhoc_file_has_arm64(const char* path) {
  if (!path) return false;
  const int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  uint8_t head[32];
  bool has = false;
  if (adhoc_file_read_at(fd, 0, head, 32)) {
    if (adhoc_le32(head) == ADHOC_MH_MAGIC_64) {
      has = adhoc_le32(head + 4) == ADHOC_CPU_TYPE_ARM64;
    } else if (adhoc_be32(head) == ADHOC_FAT_MAGIC_BE) {
      const uint32_t nfat = adhoc_be32(head + 4);
      uint8_t arch[20];
      for (uint32_t i = 0; i < nfat && i < 32u && !has; ++i) {
        if (adhoc_file_read_at(fd, 8u + (uint64_t)i * 20u, arch, 20))
          has = adhoc_be32(arch) == ADHOC_CPU_TYPE_ARM64;
      }
    }
  }
  close(fd);
  return has;
}

// The strings of `key` in the entitlements of the Mach-O at `path`: 0 when it has none, is not a
// Mach-O, or does not carry that key. The installer reads an installed app's keychain group from
// its own executable before it re-signs an update.
static inline int adhoc_file_entitlement_strings(const char* path, const char* key, char* out,
                                                 size_t cap) {
  // -1 when the file could not be read at all, so a caller replacing an installed signature never
  // mistakes an unreadable file for one that declares nothing.
  if (!path || !key || !out || cap == 0) return -1;
  out[0] = 0;
  struct stat st;
  if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 32) return -1;
  const int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return -1;
  const int count = adhoc_fd_entitlement_strings(fd, (uint64_t)st.st_size, key, out, cap);
  close(fd);
  return count;
}

// Ad-hoc signs `path` in place (via atomic temp file + rename) if it is an unsigned arm64
// thin or fat Mach-O regular file (or already-signed without keychain entitlements when
// `info` supplies entitlements), with what `info` gives. Non-Mach-O files, symlinks, and
// already-satisfied binaries return ADHOC_SIGN_SKIPPED without modifying the file.
static inline enum AdhocSignResult adhoc_sign_file_info(const char* path, const struct AdhocSignInfo* info) {
  struct stat st;
  if (lstat(path, &st) != 0) return ADHOC_SIGN_ERROR;
  if (!S_ISREG(st.st_mode) || st.st_size < 32) return ADHOC_SIGN_SKIPPED;
  if ((uint64_t)st.st_size > (1ULL << 30)) return ADHOC_SIGN_SKIPPED;  // > 1 GiB

  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return ADHOC_SIGN_ERROR;

  uint8_t magic_bytes[4];
  if (!adhoc_read_all(fd, magic_bytes, 4u)) {
    close(fd);
    return ADHOC_SIGN_ERROR;
  }
  if (adhoc_le32(magic_bytes) != ADHOC_MH_MAGIC_64 &&
      adhoc_be32(magic_bytes) != ADHOC_FAT_MAGIC_BE) {
    close(fd);
    return ADHOC_SIGN_SKIPPED;
  }

  size_t fsize = (size_t)st.st_size;
  uint8_t* raw = (uint8_t*)malloc(fsize);
  if (!raw) {
    close(fd);
    return ADHOC_SIGN_ERROR;
  }
  memcpy(raw, magic_bytes, 4u);
  if (!adhoc_read_all(fd, raw + 4u, fsize - 4u)) {
    free(raw);
    close(fd);
    return ADHOC_SIGN_ERROR;
  }
  close(fd);

  uint8_t* out = NULL;
  size_t out_len = 0;
  enum AdhocSignResult res = adhoc_sign_buffer(raw, fsize, info, &out, &out_len);
  free(raw);
  if (res != ADHOC_SIGN_SIGNED) {
    // A replacement that could not finish still rebuilt what it could: the buffer is this
    // function's to free, and the daemon must not keep an executable-sized allocation per failure.
    free(out);
    return res;
  }

  const char* slash = strrchr(path, '/');
  size_t dir_len = slash ? (size_t)(slash - path + 1) : 0u;
  const char tmpl_name[] = ".idroid-sign.XXXXXX";
  char* tmp = (char*)malloc(dir_len + sizeof tmpl_name);
  if (!tmp) {
    free(out);
    return ADHOC_SIGN_ERROR;
  }
  if (dir_len > 0) memcpy(tmp, path, dir_len);
  memcpy(tmp + dir_len, tmpl_name, sizeof tmpl_name);

  mode_t mode = (st.st_mode & 07777u) ? (st.st_mode & 07777u) : 0755u;
  int wfd = mkstemp(tmp);
  if (wfd < 0) {
    free(out);
    free(tmp);
    return ADHOC_SIGN_ERROR;
  }
  (void)fcntl(wfd, F_SETFD, FD_CLOEXEC);
  bool ok = adhoc_write_all(wfd, out, out_len) && fchmod(wfd, mode) == 0;
  if (close(wfd) != 0) ok = false;
  free(out);

  if (ok && rename(tmp, path) != 0) ok = false;
  if (!ok) unlink(tmp);
  free(tmp);
  return ok ? ADHOC_SIGN_SIGNED : ADHOC_SIGN_ERROR;
}

typedef struct AdhocDylibList {
  char** names;
  size_t count;
  size_t cap;
} AdhocDylibList;

static inline void adhoc_dylib_list_free(AdhocDylibList* list) {
  if (!list) return;
  for (size_t i = 0; i < list->count; ++i) free(list->names[i]);
  free(list->names);
  list->names = NULL;
  list->count = 0;
  list->cap = 0;
}

static inline bool adhoc_dylib_list_push(AdhocDylibList* list, const char* s, size_t len) {
  if (!list || !s || len == 0) return true;
  if (list->count == list->cap) {
    size_t ncap = list->cap ? list->cap * 2u : 16u;
    char** nnames = (char**)realloc(list->names, ncap * sizeof(char*));
    if (!nnames) return false;
    list->names = nnames;
    list->cap = ncap;
  }
  char* copy = (char*)malloc(len + 1u);
  if (!copy) return false;
  memcpy(copy, s, len);
  copy[len] = '\0';
  list->names[list->count++] = copy;
  return true;
}

static inline bool adhoc_dylib_list_contains(const AdhocDylibList* list, const char* needle) {
  if (!list || !needle || !needle[0]) return false;
  for (size_t i = 0; i < list->count; ++i) {
    if (list->names[i] && strstr(list->names[i], needle) != NULL) return true;
  }
  return false;
}

static inline bool adhoc_slice_collect_dylibs(const uint8_t* hdr, size_t len, AdhocDylibList* out) {
  if (!hdr || !out || len < 32u) return false;
  if (adhoc_le32(hdr) != ADHOC_MH_MAGIC_64 || adhoc_le32(hdr + 4) != ADHOC_CPU_TYPE_ARM64) {
    return false;
  }
  uint32_t ncmds = adhoc_le32(hdr + 16);
  uint32_t sizeofcmds = adhoc_le32(hdr + 20);
  uint64_t cmds_end = 32u + (uint64_t)sizeofcmds;
  if (cmds_end > len) return false;
  uint64_t off = 32u;
  for (uint32_t i = 0; i < ncmds; ++i) {
    if (off + 8u > cmds_end) return false;
    uint32_t cmd = adhoc_le32(hdr + off);
    uint32_t cmdsize = adhoc_le32(hdr + off + 4);
    if (cmdsize < 8u || (cmdsize & 3u) != 0 || off + cmdsize > cmds_end) return false;
    if (cmd == ADHOC_LC_LOAD_DYLIB || cmd == ADHOC_LC_LOAD_WEAK_DYLIB ||
        cmd == ADHOC_LC_REEXPORT_DYLIB || cmd == ADHOC_LC_LAZY_LOAD_DYLIB ||
        cmd == ADHOC_LC_LOAD_UPWARD_DYLIB) {
      if (cmdsize >= 24u) {
        uint32_t name_off = adhoc_le32(hdr + off + 8);
        if (name_off >= 24u && name_off < cmdsize) {
          const char* s = (const char*)(hdr + off + name_off);
          size_t avail = (size_t)(cmdsize - name_off);
          const char* nul = (const char*)memchr(s, '\0', avail);
          size_t slen = nul ? (size_t)(nul - s) : avail;
          if (slen > 0 && !adhoc_dylib_list_push(out, s, slen)) return false;
        }
      }
    }
    off += cmdsize;
  }
  return true;
}

static inline bool adhoc_fd_slice_collect_dylibs(int fd, uint64_t slice_off, uint64_t slice_len,
                                                 AdhocDylibList* out) {
  if (slice_len < 32u) return false;
  uint8_t mh[32];
  if (pread(fd, mh, sizeof mh, (off_t)slice_off) != (ssize_t)sizeof mh) return false;
  if (adhoc_le32(mh) != ADHOC_MH_MAGIC_64 || adhoc_le32(mh + 4) != ADHOC_CPU_TYPE_ARM64) {
    return false;
  }
  uint32_t sizeofcmds = adhoc_le32(mh + 20);
  uint64_t total = 32u + (uint64_t)sizeofcmds;
  if (total > slice_len || total > (4u << 20)) return false;
  uint8_t* buf = (uint8_t*)malloc((size_t)total);
  if (!buf) return false;
  memcpy(buf, mh, sizeof mh);
  size_t done = 0;
  while (done < sizeofcmds) {
    ssize_t n = pread(fd, buf + 32u + done, sizeofcmds - done, (off_t)(slice_off + 32u + done));
    if (n < 0) {
      if (errno == EINTR) continue;
      free(buf);
      return false;
    }
    if (n == 0) {
      free(buf);
      return false;
    }
    done += (size_t)n;
  }
  bool ok = adhoc_slice_collect_dylibs(buf, (size_t)total, out);
  free(buf);
  return ok;
}

// Reads the arm64 load-command dylib install names of `path` (thin or fat) in a single pass.
// Non-Mach-O files are rejected after inspecting the first 8 bytes and return false.
static inline bool adhoc_macho_read_dylibs(const char* path, AdhocDylibList* out) {
  if (!out) return false;
  out->names = NULL;
  out->count = 0;
  out->cap = 0;
  if (!path) return false;
  struct stat st;
  if (lstat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 32) return false;
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  uint8_t head[8];
  bool ok = false;
  if (pread(fd, head, sizeof head, 0) == (ssize_t)sizeof head) {
    uint64_t fsize = (uint64_t)st.st_size;
    if (adhoc_le32(head) == ADHOC_MH_MAGIC_64) {
      ok = adhoc_fd_slice_collect_dylibs(fd, 0, fsize, out);
    } else if (adhoc_be32(head) == ADHOC_FAT_MAGIC_BE) {
      uint32_t nfat = adhoc_be32(head + 4);
      if (nfat > 0 && nfat <= 32u && 8u + (uint64_t)nfat * 20u <= fsize) {
        uint8_t archs[32 * 20];
        size_t alen = (size_t)nfat * 20u;
        if (pread(fd, archs, alen, 8) == (ssize_t)alen) {
          for (uint32_t i = 0; i < nfat; ++i) {
            const uint8_t* a = archs + (size_t)i * 20u;
            uint32_t cputype = adhoc_be32(a + 0);
            uint32_t soff = adhoc_be32(a + 8);
            uint32_t ssz = adhoc_be32(a + 12);
            if (cputype == ADHOC_CPU_TYPE_ARM64 && soff <= fsize && ssz <= fsize - soff) {
              if (adhoc_fd_slice_collect_dylibs(fd, soff, ssz, out)) ok = true;
            }
          }
        }
      }
    }
  }
  close(fd);
  if (!ok) adhoc_dylib_list_free(out);
  return ok;
}

// Inspects the Mach-O load commands of `path` (thin or fat arm64) without reading the full
// binary and returns true if any arm64 slice loads a dylib matching `needle`.
static inline bool adhoc_macho_links_dylib(const char* path, const char* needle) {
  if (!path || !needle || !needle[0]) return false;
  AdhocDylibList dylibs;
  if (!adhoc_macho_read_dylibs(path, &dylibs)) return false;
  bool found = adhoc_dylib_list_contains(&dylibs, needle);
  adhoc_dylib_list_free(&dylibs);
  return found;
}

typedef struct AdhocFrameworkEntry {
  char* needle;
  AdhocDylibList dylibs;
  bool links_cloudkit;
} AdhocFrameworkEntry;

typedef struct AdhocFrameworkScan {
  AdhocFrameworkEntry* items;
  size_t count;
  size_t cap;
} AdhocFrameworkScan;

static inline void adhoc_fw_scan_free(AdhocFrameworkScan* scan) {
  if (!scan) return;
  for (size_t i = 0; i < scan->count; ++i) {
    free(scan->items[i].needle);
    adhoc_dylib_list_free(&scan->items[i].dylibs);
  }
  free(scan->items);
  scan->items = NULL;
  scan->count = 0;
  scan->cap = 0;
}

static inline bool adhoc_fw_scan_push(AdhocFrameworkScan* scan, const char* needle,
                                      AdhocDylibList* dylibs, bool links_cloudkit) {
  if (!scan) return false;
  if (scan->count == scan->cap) {
    size_t ncap = scan->cap ? scan->cap * 2u : 16u;
    AdhocFrameworkEntry* nitems =
        (AdhocFrameworkEntry*)realloc(scan->items, ncap * sizeof(AdhocFrameworkEntry));
    if (!nitems) return false;
    scan->items = nitems;
    scan->cap = ncap;
  }
  char* ncopy = NULL;
  if (needle && needle[0]) {
    size_t nlen = strlen(needle);
    ncopy = (char*)malloc(nlen + 1u);
    if (!ncopy) return false;
    memcpy(ncopy, needle, nlen + 1u);
  }
  AdhocFrameworkEntry* e = &scan->items[scan->count++];
  e->needle = ncopy;
  e->dylibs = *dylibs;
  e->links_cloudkit = links_cloudkit;
  dylibs->names = NULL;
  dylibs->count = 0;
  dylibs->cap = 0;
  return true;
}

// Reads `path` once and appends it to `scan` if it is an arm64 Mach-O. Non-Mach-O resource
// files are discarded immediately and return false.
static inline bool adhoc_fw_scan_add(AdhocFrameworkScan* scan, const char* path,
                                     const char* needle) {
  if (!scan || !path) return false;
  AdhocDylibList dylibs;
  if (!adhoc_macho_read_dylibs(path, &dylibs)) return false;
  bool ck = adhoc_dylib_list_contains(&dylibs, "/CloudKit.framework/");
  if (!adhoc_fw_scan_push(scan, needle, &dylibs, ck)) {
    adhoc_dylib_list_free(&dylibs);
    return false;
  }
  return true;
}

static inline bool adhoc_binary_needs_cloudkit_scans(const AdhocDylibList* exe_dylibs,
                                                     const AdhocFrameworkScan* shared_scan,
                                                     const AdhocFrameworkScan* local_scan) {
  size_t shared_n = shared_scan ? shared_scan->count : 0;
  size_t local_n = local_scan ? local_scan->count : 0;
  size_t total = shared_n + local_n;
  if (!exe_dylibs || total == 0) return false;
  bool* ck = (bool*)calloc(total, sizeof(bool));
  size_t* queue = (size_t*)malloc(total * sizeof(size_t));
  if (!ck || !queue) {
    free(ck);
    free(queue);
    return false;
  }
  size_t qhead = 0, qtail = 0;
  bool result = false;
  for (size_t i = 0; i < total; ++i) {
    const AdhocFrameworkEntry* e =
        i < shared_n ? &shared_scan->items[i] : &local_scan->items[i - shared_n];
    if (!e->links_cloudkit) continue;
    if (i >= shared_n || (e->needle && adhoc_dylib_list_contains(exe_dylibs, e->needle))) {
      result = true;
      break;
    }
    ck[i] = true;
    queue[qtail++] = i;
  }
  while (!result && qhead < qtail) {
    size_t u = queue[qhead++];
    const AdhocFrameworkEntry* ue =
        u < shared_n ? &shared_scan->items[u] : &local_scan->items[u - shared_n];
    if (!ue->needle || !ue->needle[0]) continue;
    for (size_t v = 0; v < total; ++v) {
      if (ck[v]) continue;
      const AdhocFrameworkEntry* ve =
          v < shared_n ? &shared_scan->items[v] : &local_scan->items[v - shared_n];
      if (!adhoc_dylib_list_contains(&ve->dylibs, ue->needle)) continue;
      if (v >= shared_n || (ve->needle && adhoc_dylib_list_contains(exe_dylibs, ve->needle))) {
        result = true;
        break;
      }
      ck[v] = true;
      queue[qtail++] = v;
    }
  }
  free(ck);
  free(queue);
  return result;
}

// Cached CloudKit check for an app extension (or app) reusing an already-parsed
// `shared_scan` of the containing app's Frameworks/ directory.
static inline bool adhoc_binary_needs_cloudkit_cached(const char* exe_path,
                                                      const AdhocFrameworkScan* shared_scan,
                                                      const char* const* local_paths,
                                                      const char* const* local_needles,
                                                      size_t local_count) {
  if (!exe_path) return false;
  AdhocDylibList exe_dylibs;
  if (!adhoc_macho_read_dylibs(exe_path, &exe_dylibs)) return false;
  if (adhoc_dylib_list_contains(&exe_dylibs, "/CloudKit.framework/")) {
    adhoc_dylib_list_free(&exe_dylibs);
    return true;
  }
  AdhocFrameworkScan local_scan = {NULL, 0, 0};
  if (local_paths && local_needles) {
    for (size_t i = 0; i < local_count; ++i) {
      if (!local_paths[i]) continue;
      AdhocDylibList dylibs;
      if (!adhoc_macho_read_dylibs(local_paths[i], &dylibs)) continue;
      if (adhoc_dylib_list_contains(&dylibs, "/CloudKit.framework/")) {
        adhoc_dylib_list_free(&dylibs);
        adhoc_fw_scan_free(&local_scan);
        adhoc_dylib_list_free(&exe_dylibs);
        return true;
      }
      if (!adhoc_fw_scan_push(&local_scan, local_needles[i], &dylibs, false)) {
        adhoc_dylib_list_free(&dylibs);
      }
    }
  }
  bool result = adhoc_binary_needs_cloudkit_scans(&exe_dylibs, shared_scan, &local_scan);
  adhoc_fw_scan_free(&local_scan);
  adhoc_dylib_list_free(&exe_dylibs);
  return result;
}

// Determines whether an app or extension executable `exe_path` needs CloudKit entitlements,
// accounting for direct CloudKit linkage, embedded frameworks inside its own bundle
// (`fw_local[i] == true`), and shared frameworks loaded from the containing app
// (`fw_local[i] == false`), including transitive framework-to-framework dependencies.
// Each Mach-O candidate is read at most once, non-Mach-O resources are discarded on their
// header bytes, and direct local-framework CloudKit linkage returns immediately.
static inline bool adhoc_binary_needs_cloudkit(const char* exe_path, const char* const* fw_paths,
                                               const char* const* fw_needles, const bool* fw_local,
                                               size_t fw_count) {
  if (!exe_path) return false;
  AdhocDylibList exe_dylibs;
  if (!adhoc_macho_read_dylibs(exe_path, &exe_dylibs)) return false;
  if (adhoc_dylib_list_contains(&exe_dylibs, "/CloudKit.framework/")) {
    adhoc_dylib_list_free(&exe_dylibs);
    return true;
  }
  if (!fw_paths || !fw_needles || !fw_local || fw_count == 0) {
    adhoc_dylib_list_free(&exe_dylibs);
    return false;
  }
  AdhocFrameworkScan local_scan = {NULL, 0, 0};
  for (size_t i = 0; i < fw_count; ++i) {
    if (!fw_local[i] || !fw_paths[i]) continue;
    AdhocDylibList dylibs;
    if (!adhoc_macho_read_dylibs(fw_paths[i], &dylibs)) continue;
    if (adhoc_dylib_list_contains(&dylibs, "/CloudKit.framework/")) {
      adhoc_dylib_list_free(&dylibs);
      adhoc_fw_scan_free(&local_scan);
      adhoc_dylib_list_free(&exe_dylibs);
      return true;
    }
    if (!adhoc_fw_scan_push(&local_scan, fw_needles[i], &dylibs, false)) {
      adhoc_dylib_list_free(&dylibs);
    }
  }
  AdhocFrameworkScan shared_scan = {NULL, 0, 0};
  for (size_t i = 0; i < fw_count; ++i) {
    if (fw_local[i] || !fw_paths[i]) continue;
    adhoc_fw_scan_add(&shared_scan, fw_paths[i], fw_needles[i]);
  }
  bool result = adhoc_binary_needs_cloudkit_scans(&exe_dylibs, &shared_scan, &local_scan);
  adhoc_fw_scan_free(&shared_scan);
  adhoc_fw_scan_free(&local_scan);
  adhoc_dylib_list_free(&exe_dylibs);
  return result;
}

// ---- An app's entitlements ------------------------------------------------------------------

// The entitlements a development signature gives an app whose team is `team`: its
// application identifier, TEAM.BUNDLE_ID, which is also its keychain access group unless the
// caller keeps another one for an app that is already installed,
// its team identifier, optionally CloudKit entitlements (when the unsigned app links
// CloudKit.framework, which otherwise traps on launch), and optionally one shared app group.
// Returns the XML plist and its DER encoding (malloc'd) or false.
static inline bool adhoc_app_entitlements_full(const char* team, const char* bundle_id,
                                               const char* group, const char* const* keychain,
                                               int keychain_count, bool cloudkit, uint8_t** xml,
                                               size_t* xml_len, uint8_t** der, size_t* der_len) {
  *xml = *der = NULL;
  *xml_len = *der_len = 0;
  if (!team || !team[0] || !bundle_id || !bundle_id[0]) return false;
  size_t app_len = strlen(team) + 1u + strlen(bundle_id) + 1u;
  char* app = (char*)malloc(app_len);
  if (!app) return false;
  snprintf(app, app_len, "%s.%s", team, bundle_id);
  // The keychain access groups are the ones an installed app already carries, in order, so its
  // saved items stay reachable; a new install's is TEAM.BUNDLE_ID alone.
  const bool has_kc = keychain && keychain_count > 0;
  const int kc_n = has_kc ? keychain_count : 1;

  char* icloud = NULL;
  if (cloudkit) {
    size_t ic_len = 7u + strlen(bundle_id) + 1u;  // "iCloud." + bundle_id
    icloud = (char*)malloc(ic_len);
    if (!icloud) {
      free(app);
      return false;
    }
    snprintf(icloud, ic_len, "iCloud.%s", bundle_id);
  }

  struct AdhocBytes x = {NULL, 0, 0, false};
  adhoc_bytes_str(&x,
                  "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                  "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                  "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                  "<plist version=\"1.0\">\n<dict>\n"
                  "\t<key>application-identifier</key>\n\t<string>");
  adhoc_bytes_xml_text(&x, app);
  adhoc_bytes_str(&x, "</string>\n");
  if (cloudkit) {
    adhoc_bytes_str(&x,
                    "\t<key>com.apple.developer.icloud-container-environment</key>\n"
                    "\t<string>Production</string>\n"
                    "\t<key>com.apple.developer.icloud-container-identifiers</key>\n"
                    "\t<array>\n\t\t<string>");
    adhoc_bytes_xml_text(&x, icloud);
    adhoc_bytes_str(&x,
                    "</string>\n\t</array>\n"
                    "\t<key>com.apple.developer.icloud-services</key>\n"
                    "\t<array>\n\t\t<string>CloudKit</string>\n\t</array>\n");
  }
  adhoc_bytes_str(&x, "\t<key>com.apple.developer.team-identifier</key>\n\t<string>");
  adhoc_bytes_xml_text(&x, team);
  adhoc_bytes_str(&x, "</string>\n");
  if (group) {
    adhoc_bytes_str(&x, "\t<key>com.apple.security.application-groups</key>\n"
                        "\t<array>\n\t\t<string>");
    adhoc_bytes_xml_text(&x, group);
    adhoc_bytes_str(&x, "</string>\n\t</array>\n");
  }
  adhoc_bytes_str(&x, "\t<key>keychain-access-groups</key>\n\t<array>\n");
  for (int i = 0; i < kc_n; ++i) {
    adhoc_bytes_str(&x, "\t\t<string>");
    adhoc_bytes_xml_text(&x, has_kc ? keychain[i] : app);
    adhoc_bytes_str(&x, "</string>\n");
  }
  adhoc_bytes_str(&x, "\t</array>\n</dict>\n</plist>\n");

  // The dictionary's entries in key order, as CoreEntitlements looks them up.
  struct AdhocBytes v = {NULL, 0, 0, false}, dict = v, groups = v, body = v, d = v;
  adhoc_bytes_der_string(&v, app);
  adhoc_bytes_der_entry(&dict, "application-identifier", &v);
  if (cloudkit) {
    v.len = 0;
    adhoc_bytes_der_string(&v, "Production");
    adhoc_bytes_der_entry(&dict, "com.apple.developer.icloud-container-environment", &v);
    v.len = 0;
    groups.len = 0;
    adhoc_bytes_der_string(&groups, icloud);
    adhoc_bytes_der(&v, 0x30u, groups.data, groups.len);
    if (groups.failed) v.failed = true;
    adhoc_bytes_der_entry(&dict, "com.apple.developer.icloud-container-identifiers", &v);
    v.len = 0;
    groups.len = 0;
    adhoc_bytes_der_string(&groups, "CloudKit");
    adhoc_bytes_der(&v, 0x30u, groups.data, groups.len);
    if (groups.failed) v.failed = true;
    adhoc_bytes_der_entry(&dict, "com.apple.developer.icloud-services", &v);
    groups.len = 0;
  }
  v.len = 0;
  adhoc_bytes_der_string(&v, team);
  adhoc_bytes_der_entry(&dict, "com.apple.developer.team-identifier", &v);
  if (group) {
    v.len = 0;
    adhoc_bytes_der_string(&groups, group);
    adhoc_bytes_der(&v, 0x30u, groups.data, groups.len);
    if (groups.failed) v.failed = true;
    adhoc_bytes_der_entry(&dict, "com.apple.security.application-groups", &v);
    groups.len = 0;
  }
  v.len = 0;
  groups.len = 0;
  for (int i = 0; i < kc_n; ++i) adhoc_bytes_der_string(&groups, has_kc ? keychain[i] : app);
  adhoc_bytes_der(&v, 0x30u, groups.data, groups.len);  // SEQUENCE of the groups
  if (groups.failed) v.failed = true;
  adhoc_bytes_der_entry(&dict, "keychain-access-groups", &v);
  static const uint8_t kVersion[] = {0x02u, 0x01u, 0x01u};  // INTEGER 1
  adhoc_bytes_put(&body, kVersion, sizeof kVersion);
  adhoc_bytes_der(&body, 0xB0u, dict.data, dict.len);  // [CONTEXT 16]: a dictionary
  if (dict.failed) body.failed = true;
  adhoc_bytes_der(&d, 0x70u, body.data, body.len);     // [APPLICATION 16]
  if (body.failed) d.failed = true;
  free(app);
  free(icloud);
  free(v.data);
  free(dict.data);
  free(groups.data);
  free(body.data);
  if (x.failed || d.failed) {
    free(x.data);
    free(d.data);
    return false;
  }
  *xml = x.data;
  *xml_len = x.len;
  *der = d.data;
  *der_len = d.len;
  return true;
}

static inline bool adhoc_app_entitlements_with_group(const char* team, const char* bundle_id,
                                                     const char* group, const char* keychain,
                                                     uint8_t** xml, size_t* xml_len, uint8_t** der,
                                                     size_t* der_len) {
  const char* const one = keychain;
  return adhoc_app_entitlements_full(team, bundle_id, group, keychain ? &one : NULL,
                                     keychain ? 1 : 0, false, xml, xml_len, der, der_len);
}

static inline bool adhoc_app_entitlements(const char* team, const char* bundle_id, uint8_t** xml,
                                          size_t* xml_len, uint8_t** der, size_t* der_len) {
  return adhoc_app_entitlements_with_group(team, bundle_id, NULL, NULL, xml, xml_len, der,
                                           der_len);
}

// The entitlements an update signs an app's main executable with: the installer's set, the
// keychain access groups the installed copy carries in order, and the shared application group
// the app was installed with, which the replacement carries over. An installed copy that names no
// group is read through its application-identifier, which XNU takes as its default keychain group.
static inline bool adhoc_update_entitlements(const char* team, const char* bundle_id,
                                             const char* installed_path, const char* group,
                                             bool cloudkit, uint8_t** xml, size_t* xml_len,
                                             uint8_t** der, size_t* der_len) {
  // Every group the installed copy names is kept, however many there are: the list is sized from
  // what the file carries, and a list that cannot be held whole is an error, not a shorter set.
  const size_t cap = 1u << 20;
  char* buf = installed_path ? (char*)malloc(cap) : NULL;
  if (installed_path && !buf) return false;
  if (buf) buf[0] = 0;
  int count = buf ? adhoc_file_entitlement_strings(installed_path, "keychain-access-groups", buf, cap)
                  : 0;
  if (count == 0 && buf)
    count = adhoc_file_entitlement_strings(installed_path, "application-identifier", buf, cap);
  if (count < 0) {
    free(buf);
    return false;
  }
  const char** list = count > 0 ? (const char**)calloc((size_t)count, sizeof *list) : NULL;
  if (count > 0 && !list) {
    free(buf);
    return false;
  }
  int n = 0;
  for (const char* g = buf; buf && n < count && *g; g += strlen(g) + 1) list[n++] = g;
  const bool ok = adhoc_app_entitlements_full(team, bundle_id, group, list, n, cloudkit, xml,
                                              xml_len, der, der_len);
  free(list);
  free(buf);
  return ok;
}

// Ad-hoc signs `path` with only an identifier: no team ID, no entitlements.
static inline enum AdhocSignResult adhoc_sign_file(const char* path, const char* identifier) {
  struct AdhocSignInfo info = {identifier, NULL, NULL, 0, NULL, 0, false};
  return adhoc_sign_file_info(path, &info);
}

#ifdef __cplusplus
}
#endif

#endif  // IDROID_ADHOC_SIGN_H
