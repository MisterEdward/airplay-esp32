/* Host tests for the APAP/MDC probe helpers: the sanitized bplist dump and
 * the temporary capability profiles. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "airplay_profile.h"
#include "bplist_dump.h"

/* plistlib binary dump of a SETUP-like dictionary (see
 * docs/MDC.md): streams[0] with shk, streamConnections, a seed, plus
 * deviceID, groupUUID, a 60-character name and timingPeerInfo. */
static const unsigned char k_setup[] = {
#include "setup_fixture.inc"
};

static void expect(const char *dump, const char *needle) {
  if (!strstr(dump, needle)) {
    fprintf(stderr, "missing \"%s\" in:\n%s\n", needle, dump);
    abort();
  }
}

static void reject(const char *dump, const char *needle) {
  if (strstr(dump, needle)) {
    fprintf(stderr, "unexpected \"%s\" in:\n%s\n", needle, dump);
    abort();
  }
}

static void test_dump(void) {
  char out[4096];
  size_t n = bplist_dump_sanitized(k_setup, sizeof(k_setup), out, sizeof(out));
  assert(n == strlen(out));
  expect(out, "dict{5}");
  expect(out, "streams: array[1]");
  expect(out, "type: int 103");
  expect(out, "sr: int 48000");
  expect(out, "shk: data(32)");
  expect(out, "rate: real 1.5");
  expect(out, "streamConnectionKeyEncryptionSeed: int <redacted>");
  expect(out, "streamConnectionKeyUseStreamEncryptionKey: true");
  expect(out, "streamConnectionKeyTransportProtocol: \"TCP\"");
  expect(out, "deviceID: str(17) <redacted>");
  expect(out, "groupUUID: str(9) <redacted>");
  expect(out, "\"NNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNNN\"...");
  expect(out, "- \"192.168.68.105\"");
  reject(out, "1234567890123");
  reject(out, "AA:BB");
  reject(out, "!");

  /* Truncation keeps a terminated buffer with a marker. */
  char small[64];
  n = bplist_dump_sanitized(k_setup, sizeof(k_setup), small, sizeof(small));
  assert(n == strlen(small) && n < sizeof(small));
  expect(small, "...\n");

  /* Non-plists and broken trailers are reported, not walked. */
  n = bplist_dump_sanitized((const uint8_t *)"hello", 5, out, sizeof(out));
  expect(out, "! not a bplist");

  /* Mutated inputs must never read out of bounds (run under ASan). */
  unsigned char buf[sizeof(k_setup)];
  srand(7);
  for (int round = 0; round < 20000; round++) {
    memcpy(buf, k_setup, sizeof(buf));
    int flips = 1 + rand() % 4;
    for (int f = 0; f < flips; f++) {
      buf[rand() % sizeof(buf)] = (unsigned char)rand();
    }
    size_t cut = sizeof(buf) - (size_t)(rand() % 8 == 0 ? rand() % 40 : 0);
    n = bplist_dump_sanitized(buf, cut, out, sizeof(out));
    assert(n == strlen(out));
  }
}

static void test_profiles(void) {
  const uint64_t stock = 0x0001C340405C4A00ULL;
  airplay_profile_t p;
  char s[32];
  char fex[32];

  assert(airplay_profile_build(AIRPLAY_PROFILE_STOCK, stock, &p) == 0);
  airplay_profile_features_str(p.features, s, sizeof(s));
  assert(strcmp(s, "0x405C4A00,0x1C340") == 0);
  assert(airplay_profile_fex(&p, fex, sizeof(fex)) == 0);

  assert(airplay_profile_build(AIRPLAY_PROFILE_MDC, stock, &p) == 0);
  airplay_profile_features_str(p.features, s, sizeof(s));
  assert(strcmp(s, "0x405C4A00,0x1801C340") == 0);
  assert(airplay_profile_fex(&p, fex, sizeof(fex)) > 0);
  /* 00 4a 5c 40 40 c3 01 18 00 01 */
  assert(strcmp(fex, "AEpcQEDDARgAAQ") == 0);

  /* The HomePod profile reproduces the HomePod's own fex when the stock
   * words are a subset of it; here they are OR-ed with Fable's. */
  assert(airplay_profile_build(AIRPLAY_PROFILE_HOMEPOD, 0, &p) == 0);
  assert(airplay_profile_fex(&p, fex, sizeof(fex)) > 0);
  assert(strcmp(fex, "AMp/StBrNTwQoa7YDQ") == 0);
  assert(airplay_profile_build(AIRPLAY_PROFILE_HOMEPOD, stock, &p) == 0);
  assert(p.features == (stock | 0x3C356BD04A7FCA00ULL));

  /* A buffer exactly the encoded size has no room for the terminator. */
  assert(airplay_profile_build(AIRPLAY_PROFILE_MDC, stock, &p) == 0);
  assert(airplay_profile_fex(&p, fex, 16) == 0);
  assert(airplay_profile_fex(&p, fex, 17) == 14);

  assert(airplay_profile_build(7, stock, &p) == -1);
}

int main(void) {
  test_dump();
  test_profiles();
  printf("APAP probe helpers passed\n");
  return 0;
}
