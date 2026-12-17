// SPDX-License-Identifier: GPL-3.0-or-later
// Buffered APAP codec against vectors produced by macOS 27.2.1's own
// AirPlaySupport (APSAPAPEncodeUIntV, APSCryptorChaCha20Poly1305Create with
// the in-packet nonce, APSEncryptedAPAPBBufCreateWithAPAPBBuf).  See
// docs/APAP.md for how they were generated.  Build with -DTEST_WITH_SODIUM
// and libsodium to also check the decryption (tests/host/apap_sodium.sh).
#include "audio_apap.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#ifdef TEST_WITH_SODIUM
#include <sodium.h>
#include "audio_apap_open.h"
#endif

static const struct {
  uint64_t value;
  size_t len;
  const char *bytes;
} varints[] = {
    {0x0ULL, 1, "\x00"},
    {0x1ULL, 1, "\x01"},
    {0x7fULL, 1, "\x7f"},
    {0x80ULL, 2, "\x81\x00"},
    {0xffULL, 2, "\x81\x7f"},
    {0x12cULL, 2, "\x82\x2c"},
    {0x3fffULL, 2, "\xff\x7f"},
    {0x4000ULL, 3, "\x81\x80\x00"},
    {0x1fffffULL, 3, "\xff\xff\x7f"},
    {0x200000ULL, 4, "\x81\x80\x80\x00"},
    {0x100000000ULL, 5, "\x90\x80\x80\x80\x00"},
    {0x7fffffffffffffffULL, 9, "\xff\xff\xff\xff\xff\xff\xff\xff\x7f"},
    {0xffffffffffffffffULL, 10, "\x81\xff\xff\xff\xff\xff\xff\xff\xff\x7f"},
};

// Plain record: time 218763539/44100, seq 0x408f22, empty extension list,
// 40 media bytes "ABC..." (i % 26).  Key a0 a1 .. bf.  Records 0 and 1 of one
// cryptor (nonce counters 0 and 1).
static const char *sealed_hex[] = {
    "000000000d0a11130000ac44408f2289a6ff06bd64ab8098ac9bacdac225d6d623ed56af95"
    "efef5ff6eb24316113bdbc3f2309e7cebb4addcfa4923b3c2115bc2235e130bbcf663d0000"
    "000000000000",
    "000000000d0a11130000ac44408f228dd0ff85af43b801fff04a85d507f4e973cfbb748c09"
    "a65be584effd129246e44c33818b9e1a21178dd9cd114fe5d7d830beb5867f391f11e60100"
    "000000000000",
};

static size_t unhex(const char *s, uint8_t *out) {
  size_t n = strlen(s) / 2;
  for (size_t i = 0; i < n; i++) {
    unsigned b = 0;
    sscanf(s + 2 * i, "%2x", &b);
    out[i] = (uint8_t)b;
  }
  return n;
}

static void test_varints(void) {
  for (size_t i = 0; i < sizeof(varints) / sizeof(varints[0]); i++) {
    uint64_t v = 0;
    size_t used = 0;
    const uint8_t *b = (const uint8_t *)varints[i].bytes;
    assert(apap_varint(b, varints[i].len, &v, &used) == APAP_OK);
    assert(v == varints[i].value && used == varints[i].len);
    // Truncated: every proper prefix of a multi-byte varint needs more.
    for (size_t cut = 0; cut < varints[i].len; cut++) {
      assert(apap_varint(b, cut, &v, &used) == APAP_ERR_VARINT);
    }
  }
  uint64_t v = 0;
  size_t used = 0;
  // 2^64: one group too many.
  assert(
      apap_varint((const uint8_t *)"\x82\x80\x80\x80\x80\x80\x80\x80\x80\x00",
                  10, &v, &used) == APAP_ERR_VARINT);
  // Eleven continuation bytes.
  assert(apap_varint((const uint8_t *)"\x80\x80\x80\x80\x80\x80\x80\x80\x80\x80"
                                      "\x00",
                     11, &v, &used) == APAP_ERR_VARINT);
  // Trailing bytes after the value are left alone.
  assert(apap_varint((const uint8_t *)"\x81\x00\xff", 3, &v, &used) ==
             APAP_OK &&
         v == 128 && used == 2);
}

static void test_frame(void) {
  uint8_t b[4] = {0, 0, 0, 0};
  size_t n = 0;
  assert(apap_frame_length(b, 3, 4096, &n) == APAP_NEED_MORE);
  b[3] = 4 + 15 + 16 + 8; // smallest sealed record: empty body
  assert(apap_frame_length(b, 4, 4096, &n) == APAP_OK && n == 43);
  b[3] = 42;
  assert(apap_frame_length(b, 4, 4096, &n) == APAP_ERR_LENGTH);
  b[2] = 0x10; // 4096 + 42
  assert(apap_frame_length(b, 4, 4096, &n) == APAP_ERR_LENGTH);
  assert(apap_frame_length(b, 4, 8192, &n) == APAP_OK && n == 4138);
}

#ifdef TEST_WITH_SODIUM
// Seek on the same socket. Skip several sender-side counters and consume
// a 44-byte marker before the first AAC access unit of the new segment.
static void test_restart(void) {
  uint8_t rec[96] = {0}, key[32] = {0}, buf[48], nonce[12] = {0};
  uint8_t plain[] = {5, 2, 0xaa, 0xbb, 0, 1, 2, 3};
  for (int i = 0; i < 2; i++) {
    size_t n = i ? sizeof(plain) : 1;
    rec[11] = 1;
    rec[14] = (uint8_t)(i + 11);
    nonce[4] = (uint8_t)(i + 104);
    const uint8_t zero = 0;
    assert(crypto_aead_chacha20poly1305_ietf_encrypt(
               rec + 15, NULL, i ? plain : &zero, n, rec, 12, NULL, nonce,
               key) == 0);
    size_t len = 15 + n + 16 + 8;
    memcpy(rec + len - 8, nonce + 4, 8);
    apap_header_t h;
    const uint8_t *media;
    size_t size;
    assert(apap_open_record(rec, len, key, buf, sizeof buf, &h, &media,
                            &size) == APAP_OK);
    assert(size == (i ? 3U : 0U));
    if (i)
      assert(!memcmp(media, plain + 5, 3));
    else
      assert(len + 4 == 44);
  }
}
#endif

static void test_sealed(void) {
  for (int r = 0; r < 2; r++) {
    uint8_t rec[128];
    size_t len = unhex(sealed_hex[r], rec);
    assert(len == 15 + 41 + 16 + 8);
    apap_header_t h;
    assert(apap_parse_header(rec, len, &h) == APAP_OK);
    assert(h.time_value == 218763539 && h.time_scale == 44100 &&
           h.seq == 0x408f22);
    apap_sealed_t s;
    assert(apap_split_sealed(rec, len, &s) == APAP_OK);
    assert(s.aad == rec && s.ciphertext == rec + 15 && s.ciphertext_len == 41);
    assert(s.tag == rec + 15 + 41 && s.nonce_counter == (uint64_t)r);
    static const uint8_t zero4[4] = {0};
    assert(memcmp(s.nonce, zero4, 4) == 0 && s.nonce[4] == r);
#ifdef TEST_WITH_SODIUM
    uint8_t key[32];
    for (int i = 0; i < 32; i++) {
      key[i] = (uint8_t)(0xa0 + i);
    }
    uint8_t body[64];
    assert(crypto_aead_chacha20poly1305_ietf_decrypt_detached(
               body, NULL, s.ciphertext, s.ciphertext_len, s.tag, s.aad,
               APAP_AAD_BYTES, s.nonce, key) == 0);
    const uint8_t *media = NULL;
    size_t media_len = 0;
    assert(apap_parse_body(body, s.ciphertext_len, NULL, NULL, &media,
                           &media_len) == APAP_OK);
    assert(media == body + 1 && media_len == 40);
    for (int i = 0; i < 40; i++) {
      assert(media[i] == 'A' + i % 26);
    }
    assert(apap_open_record(rec, len, key, body, sizeof(body), &h, &media,
                            &media_len) == APAP_OK);
    assert(media_len == 40 && media[0] == 'A' && h.time_scale == 44100);
    assert(apap_open_record(rec, len, key, body, 40, &h, &media, &media_len) ==
           APAP_ERR_LENGTH);
    rec[len - 9] ^= 1;
    assert(apap_open_record(rec, len, key, body, sizeof body, &h, &media,
                            &media_len) == APAP_ERR_AUTH);
    assert(!media && !media_len);
    rec[len - 9] ^= 1;
    // The sequence is not authenticated; the time is.
    rec[14] ^= 1;
    assert(crypto_aead_chacha20poly1305_ietf_decrypt_detached(
               body, NULL, s.ciphertext, s.ciphertext_len, s.tag, s.aad,
               APAP_AAD_BYTES, s.nonce, key) == 0);
    rec[11] ^= 1;
    assert(crypto_aead_chacha20poly1305_ietf_decrypt_detached(
               body, NULL, s.ciphertext, s.ciphertext_len, s.tag, s.aad,
               APAP_AAD_BYTES, s.nonce, key) != 0);
#endif
  }
  uint8_t rec[64] = {0};
  apap_header_t h;
  apap_sealed_t s;
  assert(apap_parse_header(rec, 14, &h) == APAP_ERR_LENGTH);
  assert(apap_parse_header(rec, 15, &h) == APAP_ERR_TIME); // scale 0
  rec[8] = 0x80;                                           // scale 2^31
  assert(apap_parse_header(rec, 15, &h) == APAP_ERR_TIME);
  rec[8] = 0;
  rec[11] = 1;
  rec[0] = 0xff; // negative times are valid CMTime values
  assert(apap_parse_header(rec, 15, &h) == APAP_OK && h.time_value < 0);
  assert(apap_split_sealed(rec, 38, &s) == APAP_ERR_LENGTH);
  assert(apap_split_sealed(rec, 39, &s) == APAP_OK && s.ciphertext_len == 0);
}

struct seen {
  int n;
  uint64_t types[4];
  size_t lens[4];
};

static int collect(uint64_t type, const uint8_t *data, size_t len, void *ctx) {
  (void)data;
  struct seen *s = ctx;
  s->types[s->n] = type;
  s->lens[s->n] = len;
  s->n++;
  return type == 99 ? 7 : 0;
}

static void test_body(void) {
  // Item 5 (3 bytes), item 200 (varint 81 48, 0 bytes), end, media "xy".
  const uint8_t body[] = {0x05, 0x03, 'a',  'b', 'c', 0x81,
                          0x48, 0x00, 0x00, 'x', 'y'};
  struct seen s = {0};
  const uint8_t *media = NULL;
  size_t media_len = 0;
  assert(apap_parse_body(body, sizeof(body), collect, &s, &media, &media_len) ==
         APAP_OK);
  assert(s.n == 2 && s.types[0] == 5 && s.lens[0] == 3 && s.types[1] == 200 &&
         s.lens[1] == 0);
  assert(media == body + 9 && media_len == 2);
  // Terminator only: media may be empty (extension-only records).
  assert(apap_parse_body(body + 7, 1, NULL, NULL, &media, &media_len) ==
             APAP_OK &&
         media_len == 0);
  // No terminator, item overrunning the body, truncated length varint.
  assert(apap_parse_body(body, 5, NULL, NULL, &media, &media_len) ==
         APAP_ERR_EXTENSION);
  assert(apap_parse_body(body, 4, NULL, NULL, &media, &media_len) ==
         APAP_ERR_EXTENSION);
  assert(apap_parse_body(body, 6, NULL, NULL, &media, &media_len) ==
         APAP_ERR_VARINT);
  assert(apap_parse_body(body, 0, NULL, NULL, &media, &media_len) ==
         APAP_ERR_EXTENSION);
  // The callback can stop the walk.
  const uint8_t stop[] = {99, 0, 0};
  memset(&s, 0, sizeof(s));
  assert(apap_parse_body(stop, sizeof(stop), collect, &s, &media, &media_len) ==
         7);
}

int main(void) {
  test_varints();
  test_frame();
  test_sealed();
  test_body();
#ifdef TEST_WITH_SODIUM
  test_restart();
  printf("APAP codec passed (with libsodium decryption)\n");
#else
  printf("APAP codec passed\n");
#endif
  return 0;
}
