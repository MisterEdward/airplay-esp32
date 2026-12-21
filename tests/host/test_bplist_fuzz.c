// SPDX-License-Identifier: GPL-3.0-or-later
// Malformed plists from the network must never be read out of bounds. Run
// under ASan: every body lives in an allocation of its exact size.
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "plist.h"

static const uint8_t setup[] = {
#include "setup_fixture.inc"
};
static const uint8_t legacy[] = {
#include "setup_legacy_fixture.inc"
};
static const uint8_t mdc[] = {
#include "setup_mdc_fixture.inc"
};
static const uint8_t rtp[] = {
#include "setup_rtp_fixture.inc"
};
static const struct {
  const uint8_t *data;
  size_t len;
} fixtures[] = {{setup, sizeof(setup)},
                {legacy, sizeof(legacy)},
                {mdc, sizeof(mdc)},
                {rtp, sizeof(rtp)}};

static unsigned long bodies;

static void on_string(const char *str, void *ctx) {
  *(size_t *)ctx += strlen(str);
}

static void read_all(const uint8_t *data, size_t len) {
  uint8_t *p = malloc(len ? len : 1);
  assert(p);
  memcpy(p, data, len);
  ++bodies;

  static const char *const keys[] = {"streams", "type", "shk",     "ekey",
                                     "eiv",     "rate", "rtpTime", "absent"};
  uint8_t out[64];
  char str[64];
  int64_t i;
  double d;
  size_t n;
  bool b;
  const uint8_t *ref;
  for (size_t k = 0; k < sizeof(keys) / sizeof(keys[0]); ++k) {
    const char *key = keys[k];
    if (bplist_find_data(p, len, key, out, sizeof(out), &n))
      assert(n <= sizeof(out));
    if (bplist_find_data_deep(p, len, key, out, sizeof(out), &n))
      assert(n <= sizeof(out));
    bplist_find_int(p, len, key, &i);
    bplist_find_real(p, len, key, &d);
    bplist_find_string(p, len, key, str, sizeof(str));
    bplist_find_nested_bool(p, len, "params", key, &b);
    if (bplist_find_nested_data_ref(p, len, NULL, key, &ref, &n))
      assert(ref >= p && n <= len && (size_t)(ref - p) <= len - n);
  }
  size_t streams;
  if (bplist_get_streams_count(p, len, &streams))
    assert(streams <= len);
  for (size_t s = 0; s < streams + 1 && s < 4; ++s) {
    size_t a;
    size_t e;
    size_t h;
    bplist_get_stream_info(p, len, s, &i, &a, &e, &h);
    bplist_kv_info_t kv[16];
    if (bplist_get_stream_kv_info(p, len, s, kv, 16, &n))
      assert(n <= 16);
  }
  uint8_t eiv[16];
  uint8_t shk[32];
  size_t eiv_len;
  size_t shk_len;
  bplist_find_stream_crypto(p, len, 103, out, sizeof(out), &n, eiv, sizeof(eiv),
                            &eiv_len, shk, sizeof(shk), &shk_len);
  size_t total = 0;
  bplist_for_each_string(p, len, on_string, &total);
  free(p);
}

static uint32_t rng = 0x1221;
static uint32_t next(void) {
  rng ^= rng << 13;
  rng ^= rng >> 17;
  rng ^= rng << 5;
  return rng;
}

static void put64(uint8_t *p, uint64_t v) {
  for (int i = 7; i >= 0; --i, v >>= 8)
    p[i] = (uint8_t)v;
}

// Counts whose byte size wraps a 32-bit or 64-bit size_t.
static void huge_counts(void) {
  static const uint8_t types[] = {0x4F, 0x5F, 0x6F, 0xAF, 0xDF};
  static const uint64_t counts[] = {0x80000000,         0x100000000,
                                    0x7FFFFFFFFFFFFFFF, 0x8000000000000000,
                                    0xFFFFFFFFFFFFFFFF, 0xFFFFFFFFFFFFFFE0};
  for (size_t t = 0; t < sizeof(types); ++t)
    for (size_t c = 0; c < sizeof(counts) / sizeof(counts[0]); ++c) {
      // {"streams": <type with a huge count>}
      uint8_t p[8 + 3 + 8 + 10 + 3 + 32] = "bplist00";
      uint8_t *w = p + 8;
      memcpy(w, "\xD1\x01\x02\x57streams", 11);
      w[11] = types[t];
      w[12] = 0x13;
      put64(w + 13, counts[c]);
      memcpy(w + 21, "\x08\x0B\x13", 3);
      uint8_t *trailer = p + sizeof(p) - 32;
      trailer[6] = trailer[7] = 1;
      put64(trailer + 8, 3);
      put64(trailer + 24, 29);
      read_all(p, sizeof(p));
      size_t n;
      assert(!bplist_get_streams_count(p, sizeof(p), &n) && n == 0);
      // The same count on the top-level dictionary.
      p[8] = 0xDF;
      read_all(p, sizeof(p));
    }
}

// 40 arrays, each full of references to the next: 14^10 paths by depth alone.
static void reference_bomb(void) {
  uint8_t p[8 + 40 * 15 + 40 * 2 + 32] = "bplist00";
  for (int i = 0; i < 40; ++i) {
    uint8_t *a = p + 8 + i * 15;
    a[0] = 0xAE;
    memset(a + 1, i < 39 ? i + 1 : 0, 14);
    p[608 + i * 2] = (uint8_t)((8 + i * 15) >> 8);
    p[609 + i * 2] = (uint8_t)(8 + i * 15);
  }
  uint8_t *trailer = p + sizeof(p) - 32;
  trailer[6] = 2;
  trailer[7] = 1;
  put64(trailer + 8, 40);
  put64(trailer + 24, 608);
  read_all(p, sizeof(p));
}

int main(void) {
  huge_counts();
  reference_bomb();
  static uint8_t p[4096];
  for (size_t f = 0; f < sizeof(fixtures) / sizeof(fixtures[0]); ++f) {
    const uint8_t *src = fixtures[f].data;
    const size_t len = fixtures[f].len;
    assert(len <= sizeof(p));
    size_t streams;
    assert(bplist_get_streams_count(src, len, &streams));
    for (size_t n = 0; n <= len; ++n) {
      read_all(src, n);
      memcpy(p, src, n);
      if (n >= 40) { // cut in the middle, trailer intact
        memcpy(p + n - 32, src + len - 32, 32);
        read_all(p, n);
      }
    }
    memcpy(p, src, len);
    for (size_t at = 8; at < len; ++at) {
      static const uint8_t values[] = {0x00, 0x01, 0x0F, 0x1F,
                                       0x7F, 0x80, 0xFF};
      for (size_t v = 0; v < sizeof(values); ++v) {
        p[at] = values[v];
        read_all(p, len);
      }
      p[at] = src[at];
    }
    for (int round = 0; round < 20000; ++round) {
      memcpy(p, src, len);
      for (uint32_t edits = 1 + next() % 6; edits; --edits) {
        // Half of the edits hit the offset table or the trailer.
        size_t span = next() & 1 ? len - 8 : 32 + len / 6;
        p[len - 1 - next() % span] = (uint8_t)next();
      }
      read_all(p, len);
    }
  }
  printf("PASS: %lu malformed plists read within bounds\n", bodies);
  return 0;
}
