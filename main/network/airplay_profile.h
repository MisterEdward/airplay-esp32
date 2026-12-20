#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Temporary capability profiles for the APAP/MDC discovery probe.
 *   0  stock Fable features
 *   1  stock + bit 59 (stream connection setup) + bit 60 (audio media data
 *      control) + extended bit 72 (buffered APAP), advertised through "fex"
 *   2  stock OR the HomePod mini words 0x4A7FCA00,0x3C356BD0 and its
 *      extended bytes (fex=AMp/StBrNTwQoa7YDQ)
 *   3  profile 1 with source version 450.1: senders only treat a receiver
 *      as SupportsAudioMediaDataControl from 450.1 (AirPlaySender
 *      isSourceVersionAtLeast(4500100)); it also crosses the 381.9
 *      metadata-features threshold
 *   4  profile 3 with the same fex string in /info as featuresEx
 *   5  profile 4 plus extended bit 68: AirPlaySender reports
 *      SupportsReceiverChoosesAnchor from bit 68 and then, for a solo,
 *      non-cluster buffered stream, starts with strt (receiver anchor)
 *      instead of srat
 */
#define AIRPLAY_PROFILE_STOCK   0
#define AIRPLAY_PROFILE_MDC     1
#define AIRPLAY_PROFILE_HOMEPOD 2
#define AIRPLAY_PROFILE_MDC_450 3
#define AIRPLAY_PROFILE_INFO_EX 4
#define AIRPLAY_PROFILE_RCA     5
// Mode 6 keeps the RCA timing profile but requests plist metadata.
#define AIRPLAY_PROFILE_NPI     6
#define AIRPLAY_PROFILE_COUNT   7
#define AIRPLAY_PROFILE_EXT_MAX 8

typedef struct {
  uint64_t features;
  uint8_t ext[AIRPLAY_PROFILE_EXT_MAX]; /* feature bits 64.. little-endian */
  size_t ext_len;
  bool info_fex;       /* Include featuresEx in /info. */
  const char *srcvers; /* srcvers / vs / Server: AirTunes/<srcvers> */
} airplay_profile_t;

#define AIRPLAY_STOCK_SOURCE_VERSION "377.40.00"

/* Returns 0, or -1 for an unknown mode. */
int airplay_profile_build(int mode, uint64_t stock, airplay_profile_t *out);

/* Apple Music on Windows selects classic RAOP when bit 9 is absent
 * from the legacy TXT field. Leave the extended profile intact for AP2. */
static inline uint64_t airplay_txt_features(uint64_t features, bool classic) {
  return classic ? features & ~(1ULL << 9) : features;
}

/* "0x<lo>,0x<hi>" as used by the "features" and "ft" TXT keys. */
void airplay_profile_features_str(uint64_t features, char *out, size_t cap);

/* Unpadded base64 of the 8 little-endian feature bytes plus the extended
 * bytes, as in the "fex" TXT key.  Returns the length, or 0 when the
 * profile has no extended bits or the buffer is too small. */
size_t airplay_profile_fex(const airplay_profile_t *p, char *out, size_t cap);
