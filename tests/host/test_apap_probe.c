/* Host tests for the APAP/MDC probe helpers: the sanitized bplist dump and
 * the temporary capability profiles. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "airplay_profile.h"
#include "audio_stream.h"
#include "plist.h"
#include "bplist_dump.h"
#include "bplist_stream_reply.h"

/* plistlib binary dump of a SETUP-like dictionary (see
 * docs/MDC.md): streams[0] with shk, streamConnections, a seed, plus
 * deviceID, groupUUID, a 60-character name and timingPeerInfo. */
#define MODEL "AudioAccessory5,1"
#define PI    "00000000-0000-0000-0000-000000000000"

static const unsigned char k_setup[] = {
#include "setup_fixture.inc"
};

/* The iPhone (iOS 27.3) stream SETUP shape after bit 59 is advertised:
 * supportsDynamicStreamID and streamConnections {RTP}. */
static const unsigned char k_setup_rtp[] = {
#include "setup_rtp_fixture.inc"
};

/* Profile 3 shape: RTP plus MediaDataControl with a seed >= 2^63. */
static const unsigned char k_setup_mdc[] = {
#include "setup_mdc_fixture.inc"
};

/* A legacy stream SETUP without streamConnections. */
static const unsigned char k_setup_legacy[] = {
#include "setup_legacy_fixture.inc"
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
  expect(out, "name: str(60) <redacted>");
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

  /* Profile 3 is profile 1 with source version 450.1. */
  airplay_profile_t p1;
  assert(airplay_profile_build(AIRPLAY_PROFILE_MDC, stock, &p1) == 0);
  assert(strcmp(p1.srcvers, AIRPLAY_STOCK_SOURCE_VERSION) == 0);
  assert(airplay_profile_build(AIRPLAY_PROFILE_MDC_450, stock, &p) == 0);
  assert(p.features == p1.features && p.ext_len == p1.ext_len &&
         memcmp(p.ext, p1.ext, p.ext_len) == 0);
  assert(strcmp(p.srcvers, "450.1") == 0);

  assert(airplay_profile_build(AIRPLAY_PROFILE_COUNT, stock, &p) == -1);
  assert(airplay_profile_build(7, stock, &p) == -1);
}

/* Only the unrelated stream reply builder references this dependency. */
bool audio_stream_uses_buffer(audio_stream_type_t type) {
  return type == AUDIO_STREAM_BUFFERED;
}

static void test_info(void) {
  const uint64_t stock = 0x0001C340405C4A00ULL;
  uint8_t out[1024], pk[32] = {0};
  char dump[2048], name[65];
  memset(name, 'A', sizeof(name) - 1);
  name[sizeof(name) - 1] = 0;
  for (int mode = 0; mode < AIRPLAY_PROFILE_COUNT; ++mode) {
    airplay_profile_t p;
    char fex[32] = {0};
    assert(airplay_profile_build(mode, stock, &p) == 0);
    assert(airplay_txt_features(p.features, false) == p.features);
    assert(airplay_txt_features(p.features, true) == (p.features & ~0x200ULL));
    if (mode == AIRPLAY_PROFILE_RCA) {
      char txt[32];
      airplay_profile_features_str(airplay_txt_features(p.features, true), txt,
                                   sizeof(txt));
      assert(strcmp(txt, "0x405C4800,0x1801C340") == 0);
    }
    assert(p.info_fex == (mode >= AIRPLAY_PROFILE_INFO_EX));
    /* Profile 5 adds extended bit 68 (receiver chooses anchor). */
    const char *want_fex =
        mode == AIRPLAY_PROFILE_RCA ? "AEpcQEDDARgQAQ" : "AEpcQEDDARgAAQ";
    if (mode == AIRPLAY_PROFILE_NPI) {
      want_fex = "AEpcQEDDBRgQAQ";
      assert(airplay_profile_build(mode, stock | 0x38000, &p) == 0);
      assert(p.features == 0x1805C340405C4A00ULL);
    }
    if (p.info_fex) {
      assert(airplay_profile_fex(&p, fex, sizeof(fex)) == 14);
      assert(strcmp(fex, want_fex) == 0);
      assert(strcmp(p.srcvers, "450.1") == 0);
    }
    const char *id = "00:11:22:33:44:55";
    size_t n =
        bplist_build_info_response(out, sizeof(out), id, name, pk, sizeof(pk),
                                   p.features, 2, p.srcvers, fex, MODEL, PI, 4);
    assert(n > 0 && n <= sizeof(out));
    bplist_dump_sanitized(out, n, dump, sizeof(dump));
    expect(dump, "statusFlags: int 4");
    expect(dump, "features: int ");
    expect(dump, "audioLatencies: array[2]");
    if (p.info_fex) {
      expect(dump, "dict{13}");
      char want[64];
      snprintf(want, sizeof(want), "featuresEx: \"%s\"", want_fex);
      expect(dump, want);
    } else {
      expect(dump, "dict{12}");
      reject(dump, "featuresEx");
    }
    for (size_t cap = 0; cap < n; ++cap) {
      assert(bplist_build_info_response(out, cap, id, name, pk, sizeof(pk),
                                        p.features, 2, p.srcvers, fex, MODEL,
                                        PI, 4) == 0);
    }
  }
}

static void test_connections(void) {
  uint32_t mask = 0;
  bool dyn = true;
  assert(bplist_stream_connections(k_setup_rtp, sizeof(k_setup_rtp), 0, &mask,
                                   &dyn));
  assert(mask == BPLIST_CONN_RTP && dyn);
  assert(!bplist_stream_connections(k_setup_rtp, sizeof(k_setup_rtp), 1, &mask,
                                    &dyn));
  assert(bplist_stream_connections(k_setup, sizeof(k_setup), 0, &mask, &dyn));
  assert(mask == (BPLIST_CONN_APAP | BPLIST_CONN_MDC) && !dyn);
  assert(bplist_stream_apap_key(k_setup, sizeof(k_setup)));
  assert(!bplist_stream_apap_key(k_setup_mdc, sizeof(k_setup_mdc)));
  assert(!bplist_stream_connections(k_setup_legacy, sizeof(k_setup_legacy), 0,
                                    &mask, &dyn));
  assert(mask == 0 && !dyn);
  assert(!bplist_stream_connections((const uint8_t *)"x", 1, 0, &mask, &dyn));

  assert(bplist_stream_connections(k_setup_mdc, sizeof(k_setup_mdc), 0, &mask,
                                   &dyn));
  assert(mask == (BPLIST_CONN_RTP | BPLIST_CONN_MDC) && dyn);
  uint64_t seed = 0;
  assert(bplist_stream_mdc_seed(k_setup_mdc, sizeof(k_setup_mdc), 0, &seed));
  assert(seed == 0xF123456789ABCDEFULL);
  assert(!bplist_stream_mdc_seed(k_setup_rtp, sizeof(k_setup_rtp), 0, &seed));
  assert(!bplist_stream_mdc_seed(k_setup_mdc, sizeof(k_setup_mdc), 1, &seed));
  unsigned char mbuf[sizeof(k_setup_mdc)];
  for (int round = 0; round < 20000; round++) {
    memcpy(mbuf, k_setup_mdc, sizeof(mbuf));
    mbuf[rand() % sizeof(mbuf)] = (unsigned char)rand();
    (void)bplist_stream_mdc_seed(mbuf, sizeof(mbuf), 0, &seed);
  }

  /* Mutations must stay in bounds. */
  unsigned char buf[sizeof(k_setup_rtp)];
  srand(11);
  for (int round = 0; round < 20000; round++) {
    memcpy(buf, k_setup_rtp, sizeof(buf));
    buf[rand() % sizeof(buf)] = (unsigned char)rand();
    (void)bplist_stream_connections(buf, sizeof(buf), 0, &mask, &dyn);
  }
}

static void test_reply(void) {
  uint8_t out[512];
  char dump[2048];
  bplist_stream_reply_t r = {.type = 103,
                             .has_stream_id = true,
                             .stream_id = 0x1234567890ABCDEFLL,
                             .has_buffer_size = true,
                             .audio_buffer_size = 524288,
                             .rtp_port = 61347};
  size_t n = bplist_build_stream_reply_v2(out, sizeof(out), &r);
  assert(n > 0);
  bplist_dump_sanitized(out, n, dump, sizeof(dump));
  const char *want = "- dict{1}\n"
                     "  streams: array[1]\n"
                     "    - dict{4}\n"
                     "      type: int 103\n"
                     "      streamID: int 1311768467294899695\n"
                     "      audioBufferSize: int 524288\n"
                     "      streamConnections: dict{1}\n"
                     "        streamConnectionTypeRTP: dict{1}\n"
                     "          streamConnectionKeyPort: int 61347\n";
  if (strcmp(dump, want) != 0) {
    fprintf(stderr, "reply dump:\n%s", dump);
    abort();
  }
  uint32_t mask = 0;
  bool dyn = false;
  assert(bplist_stream_connections(out, n, 0, &mask, &dyn));
  assert(mask == BPLIST_CONN_RTP);

  /* Optional connections and a minimal reply. */
  r.rtcp_port = 56620;
  r.mdc_port = 7001;
  r.has_stream_id = false;
  n = bplist_build_stream_reply_v2(out, sizeof(out), &r);
  assert(n > 0);
  assert(bplist_stream_connections(out, n, 0, &mask, &dyn));
  assert(mask == (BPLIST_CONN_RTP | BPLIST_CONN_RTCP | BPLIST_CONN_MDC));
  bplist_dump_sanitized(out, n, dump, sizeof(dump));
  expect(dump, "streamConnectionTypeRTCP: dict{1}");
  reject(dump, "streamID");

  /* Too small a buffer or no RTP port gives 0, never a partial plist. */
  for (size_t cap = 0; cap < n; cap++) {
    assert(bplist_build_stream_reply_v2(out, cap, &r) == 0);
  }
  r.rtp_port = 0;
  assert(bplist_build_stream_reply_v2(out, sizeof(out), &r) == 0);
  r.apap_port = 61347;
  assert(!bplist_build_stream_reply_v2(out, sizeof(out), &r)); // RTCP
  r.rtcp_port = 0;
  r.has_stream_id = true;
  n = bplist_build_stream_reply_v2(out, 384, &r);
  assert(n > 0 && n <= 384);
  assert(bplist_stream_connections(out, n, 0, &mask, &dyn));
  assert(mask == (BPLIST_CONN_APAP | BPLIST_CONN_MDC));
  bplist_dump_sanitized(out, n, dump, sizeof dump);
  expect(dump, "streamConnectionTypeAPAP: dict{1}");
  expect(dump, "streamConnectionKeyPort: int 61347");
  expect(dump, "streamConnectionKeyPort: int 7001");
  reject(dump, "dataPort");
  reject(dump, "streamConnectionTypeRTP");
  assert(!bplist_build_stream_reply_v2(out, n - 1, &r));
  r.mdc_port = 0;
  assert(!bplist_build_stream_reply_v2(out, sizeof out, &r));
}

// Same shapes as the 164-byte Home add and 89-byte clientPID query.
static void test_home(void) {
  static const uint8_t add[] = {
      0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd1, 0x01, 0x02, 0x5f,
      0x10, 0x17, 0x43, 0x6f, 0x6e, 0x66, 0x69, 0x67, 0x75, 0x72, 0x61, 0x74,
      0x69, 0x6f, 0x6e, 0x44, 0x69, 0x63, 0x74, 0x69, 0x6f, 0x6e, 0x61, 0x72,
      0x79, 0xd4, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x5f, 0x10,
      0x14, 0x41, 0x63, 0x63, 0x65, 0x73, 0x73, 0x5f, 0x43, 0x6f, 0x6e, 0x74,
      0x72, 0x6f, 0x6c, 0x5f, 0x4c, 0x65, 0x76, 0x65, 0x6c, 0x59, 0x63, 0x6c,
      0x69, 0x65, 0x6e, 0x74, 0x50, 0x49, 0x44, 0x58, 0x50, 0x61, 0x73, 0x73,
      0x77, 0x6f, 0x72, 0x64, 0x5f, 0x10, 0x18, 0x45, 0x6e, 0x61, 0x62, 0x6c,
      0x65, 0x5f, 0x48, 0x4b, 0x5f, 0x41, 0x63, 0x63, 0x65, 0x73, 0x73, 0x5f,
      0x43, 0x6f, 0x6e, 0x74, 0x72, 0x6f, 0x6c, 0x10, 0x00, 0x10, 0x7b, 0x50,
      0x09, 0x08, 0x0b, 0x25, 0x2e, 0x45, 0x4f, 0x58, 0x73, 0x75, 0x77, 0x78,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x0b, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x79};
  static const uint8_t query[] = {
      0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0xd1, 0x01, 0x02, 0x5f,
      0x10, 0x17, 0x43, 0x6f, 0x6e, 0x66, 0x69, 0x67, 0x75, 0x72, 0x61, 0x74,
      0x69, 0x6f, 0x6e, 0x44, 0x69, 0x63, 0x74, 0x69, 0x6f, 0x6e, 0x61, 0x72,
      0x79, 0xd1, 0x03, 0x04, 0x59, 0x63, 0x6c, 0x69, 0x65, 0x6e, 0x74, 0x50,
      0x49, 0x44, 0x10, 0x7b, 0x08, 0x0b, 0x25, 0x28, 0x32, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x05, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x00, 0x34};
  bplist_home_t fields;
  assert(bplist_home_configuration(add, sizeof(add), &fields));
  assert(fields.enabled == 1 && fields.level == 0 && fields.password_set == 0);
  assert(bplist_home_configuration(query, sizeof(query), &fields));
  assert(fields.enabled == -1 && fields.level == -1 &&
         fields.password_set == -1);
  for (size_t i = 0; i < sizeof(add); i++)
    assert(!bplist_home_configuration(add, i, &fields));
  uint8_t changed[sizeof(add)];
  memcpy(changed, add, sizeof(add));
  changed[116] = 1;
  assert(bplist_home_configuration(changed, sizeof(changed), &fields) &&
         fields.level == 1);
  changed[116] = 3;
  assert(!bplist_home_configuration(changed, sizeof(changed), &fields));
  uint8_t reply[1024], pk[32] = {0};
  char dump[2048];
  size_t n = bplist_build_configure_response(reply, sizeof(reply), PI, pk, 32,
                                             "Bedroom Speakers", true, 0);
  assert(n == 252);
  n = bplist_build_configure_response(reply, sizeof(reply), PI, pk, 32,
                                      "Bedroom Speakers", false, 1);
  bplist_dump_sanitized(reply, n, dump, sizeof(dump));
  expect(dump, "Enable_HK_Access_Control: false");
  expect(dump, "Access_Control_Level: int 1");
  n = bplist_build_info_response(reply, sizeof(reply), "00:11:22:33:44:55",
                                 "Test", pk, 32, 1, 2, "450.1", "", MODEL, PI,
                                 0x404);
  bplist_dump_sanitized(reply, n, dump, sizeof(dump));
  expect(dump, "statusFlags: int 1028");
}
int main(void) {
  test_home();
  test_dump();
  test_connections();
  test_reply();
  test_profiles();
  test_info();
  printf("APAP probe helpers passed\n");
  return 0;
}
