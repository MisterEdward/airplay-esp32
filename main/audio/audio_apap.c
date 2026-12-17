// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_apap.h"

#include <string.h>

#define APAP_SEALED_OVERHEAD \
  (APAP_HEADER_BYTES + APAP_TAG_BYTES + APAP_NONCE_COUNTER_BYTES)

static uint64_t be_read(const uint8_t *p, size_t n) {
  uint64_t v = 0;
  for (size_t i = 0; i < n; i++) {
    v = (v << 8) | p[i];
  }
  return v;
}

int apap_frame_length(const uint8_t *buf, size_t avail, size_t max_frame,
                      size_t *frame_len) {
  if (!buf || !frame_len) {
    return APAP_ERR_ARG;
  }
  if (avail < APAP_LENGTH_BYTES) {
    return APAP_NEED_MORE;
  }
  uint64_t len = be_read(buf, APAP_LENGTH_BYTES);
  if (len < APAP_LENGTH_BYTES + APAP_SEALED_OVERHEAD || len > max_frame) {
    return APAP_ERR_LENGTH;
  }
  *frame_len = (size_t)len;
  return APAP_OK;
}

int apap_parse_header(const uint8_t *record, size_t record_len,
                      apap_header_t *header) {
  if (!record || !header) {
    return APAP_ERR_ARG;
  }
  if (record_len < APAP_HEADER_BYTES) {
    return APAP_ERR_LENGTH;
  }
  uint64_t scale = be_read(record + 8, 4);
  // CMTime: int32 timescale, and a zero scale is an invalid time.
  if (scale == 0 || scale > INT32_MAX) {
    return APAP_ERR_TIME;
  }
  header->time_value = (int64_t)be_read(record, 8);
  header->time_scale = (uint32_t)scale;
  header->seq = (uint32_t)be_read(record + 12, 3);
  return APAP_OK;
}

int apap_split_sealed(const uint8_t *record, size_t record_len,
                      apap_sealed_t *sealed) {
  if (!record || !sealed) {
    return APAP_ERR_ARG;
  }
  if (record_len < APAP_SEALED_OVERHEAD) {
    return APAP_ERR_LENGTH;
  }
  const uint8_t *counter = record + record_len - APAP_NONCE_COUNTER_BYTES;
  sealed->aad = record;
  sealed->ciphertext = record + APAP_HEADER_BYTES;
  sealed->ciphertext_len = record_len - APAP_SEALED_OVERHEAD;
  sealed->tag = counter - APAP_TAG_BYTES;
  memset(sealed->nonce, 0, APAP_NONCE_BYTES - APAP_NONCE_COUNTER_BYTES);
  memcpy(sealed->nonce + APAP_NONCE_BYTES - APAP_NONCE_COUNTER_BYTES, counter,
         APAP_NONCE_COUNTER_BYTES);
  uint64_t n = 0;
  for (int i = APAP_NONCE_COUNTER_BYTES - 1; i >= 0; i--) {
    n = (n << 8) | counter[i];
  }
  sealed->nonce_counter = n;
  return APAP_OK;
}

int apap_varint(const uint8_t *p, size_t len, uint64_t *value, size_t *used) {
  if (!p || !value || !used) {
    return APAP_ERR_ARG;
  }
  uint64_t v = 0;
  for (size_t i = 0; i < len && i < APAP_VARINT_MAX_BYTES; i++) {
    if (v > (UINT64_MAX >> 7)) {
      return APAP_ERR_VARINT;
    }
    v = (v << 7) | (p[i] & 0x7fU);
    if (!(p[i] & 0x80U)) {
      *value = v;
      *used = i + 1;
      return APAP_OK;
    }
  }
  return APAP_ERR_VARINT;
}

int apap_parse_body(const uint8_t *body, size_t body_len, apap_extension_cb cb,
                    void *ctx, const uint8_t **media, size_t *media_len) {
  if (!body || !media || !media_len) {
    return APAP_ERR_ARG;
  }
  size_t pos = 0;
  for (;;) {
    uint64_t type = 0;
    uint64_t len = 0;
    size_t used = 0;
    if (pos >= body_len) {
      return APAP_ERR_EXTENSION; // no terminator
    }
    if (apap_varint(body + pos, body_len - pos, &type, &used) != APAP_OK) {
      return APAP_ERR_VARINT;
    }
    pos += used;
    if (type == 0) {
      break;
    }
    if (apap_varint(body + pos, body_len - pos, &len, &used) != APAP_OK) {
      return APAP_ERR_VARINT;
    }
    pos += used;
    if (len > body_len - pos) {
      return APAP_ERR_EXTENSION;
    }
    if (cb) {
      int stop = cb(type, body + pos, (size_t)len, ctx);
      if (stop) {
        return stop;
      }
    }
    pos += (size_t)len;
  }
  *media = body + pos;
  *media_len = body_len - pos;
  return APAP_OK;
}
