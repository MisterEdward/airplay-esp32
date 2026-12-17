#include "mdc_codec.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

const uint8_t mdc_empty_dict_plist[42] = {
    'b', 'p', 'l', 'i', 's', 't', '0', '0', 0xd0, 0x08, 0, 0, 0, 0,
    0,   0,   1,   1,   0,   0,   0,   0,   0,    0,    0, 1, 0, 0,
    0,   0,   0,   0,   0,   0,   0,   0,   0,    0,    0, 0, 0, 9};

static uint64_t be(const uint8_t *p, size_t n) {
  uint64_t v = 0;
  for (size_t i = 0; i < n; i++) {
    v = (v << 8) | p[i];
  }
  return v;
}

static void put_be(uint8_t *p, uint64_t v, size_t n) {
  for (size_t i = 0; i < n; i++) {
    p[i] = (uint8_t)(v >> (8 * (n - 1 - i)));
  }
}

bool mdc_parse_header(const uint8_t *msg, size_t len, size_t max,
                      mdc_header_t *h) {
  if (!msg || len < MDC_HEADER_BYTES) {
    return false;
  }
  h->total_len = (uint32_t)be(msg, 4);
  h->kind = (uint32_t)be(msg + 4, 4);
  h->param = be(msg + 8, 8);
  h->command = (uint32_t)be(msg + 16, 4);
  h->request_id = be(msg + 20, 8);
  h->status = (int32_t)(uint32_t)be(msg + 28, 4);
  return h->total_len >= MDC_HEADER_BYTES && h->total_len <= max;
}

size_t mdc_build_reply(uint8_t *out, size_t cap, uint64_t param,
                       uint64_t request_id, int32_t status,
                       const uint8_t *plist, size_t plist_len) {
  size_t total = MDC_HEADER_BYTES + plist_len;
  if (!out || total > cap || total > UINT32_MAX || (plist_len && !plist)) {
    return 0;
  }
  put_be(out, total, 4);
  put_be(out + 4, MDC_KIND_RPLY, 4);
  put_be(out + 8, param, 8);
  put_be(out + 16, 0, 4);
  put_be(out + 20, request_id, 8);
  put_be(out + 28, (uint32_t)status, 4);
  if (plist_len) {
    memcpy(out + MDC_HEADER_BYTES, plist, plist_len);
  }
  return total;
}

size_t mdc_salt(uint64_t seed, char *out, size_t cap) {
  int n = snprintf(out, cap, "DataStream-Salt%" PRIu64, seed);
  return (n > 0 && (size_t)n < cap) ? (size_t)n : 0;
}

void mdc_fourcc_str(uint32_t v, char out[5]) {
  for (int i = 0; i < 4; i++) {
    uint8_t c = (uint8_t)(v >> (24 - 8 * i));
    out[i] = (c >= 0x20 && c < 0x7f) ? (char)c : '.';
  }
  out[4] = '\0';
}

void mdc_nonce(uint64_t counter, uint8_t nonce[12]) {
  memset(nonce, 0, 4);
  for (int i = 0; i < 8; i++) {
    nonce[4 + i] = (uint8_t)(counter >> (8 * i));
  }
}
