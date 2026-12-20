#include "airplay_profile.h"

#include <stdio.h>
#include <string.h>

#include "base64.h"

int airplay_profile_build(int mode, uint64_t stock, airplay_profile_t *out) {
  memset(out, 0, sizeof(*out));
  out->features = stock;
  out->srcvers = AIRPLAY_STOCK_SOURCE_VERSION;
  switch (mode) {
  case AIRPLAY_PROFILE_STOCK:
    return 0;
  case AIRPLAY_PROFILE_NPI:
    // Shairport Sync's get_plist_metadata mode replaces the classic
    // artwork, progress and text flags with Now Playing over /command.
    out->features &= ~(7ULL << 15);
    out->features |= 1ULL << 50;
    /* fall through */
  case AIRPLAY_PROFILE_RCA:
    out->ext[0] = 0x10; /* bit 68 */
    /* fall through */
  case AIRPLAY_PROFILE_INFO_EX:
    out->info_fex = true;
    /* fall through */
  case AIRPLAY_PROFILE_MDC_450:
    out->srcvers = "450.1";
    /* fall through */
  case AIRPLAY_PROFILE_MDC:
    out->features |= (1ULL << 59) | (1ULL << 60);
    out->ext[1] |= 0x01; /* bit 72 */
    out->ext_len = 2;
    return 0;
  case AIRPLAY_PROFILE_HOMEPOD: {
    static const uint8_t homepod_ext[] = {0x10, 0xa1, 0xae, 0xd8, 0x0d};
    out->features |= 0x3C356BD04A7FCA00ULL;
    memcpy(out->ext, homepod_ext, sizeof(homepod_ext));
    out->ext_len = sizeof(homepod_ext);
    return 0;
  }
  default:
    return -1;
  }
}

void airplay_profile_features_str(uint64_t features, char *out, size_t cap) {
  snprintf(out, cap, "0x%X,0x%X", (unsigned)(features & 0xFFFFFFFFU),
           (unsigned)(features >> 32));
}

size_t airplay_profile_fex(const airplay_profile_t *p, char *out, size_t cap) {
  if (p->ext_len == 0 || p->ext_len > AIRPLAY_PROFILE_EXT_MAX || cap == 0) {
    return 0;
  }
  uint8_t bytes[8 + AIRPLAY_PROFILE_EXT_MAX];
  for (int i = 0; i < 8; i++) {
    bytes[i] = (uint8_t)(p->features >> (8 * i));
  }
  memcpy(bytes + 8, p->ext, p->ext_len);
  /* Leave room for the terminator: base64_encode does not write one. */
  int n = base64_encode(bytes, 8 + p->ext_len, out, cap - 1);
  if (n <= 0) {
    return 0;
  }
  size_t len = (size_t)n;
  while (len > 0 && out[len - 1] == '=') {
    len--;
  }
  out[len] = '\0';
  return len;
}
