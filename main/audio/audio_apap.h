// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/*
 * Buffered APAP record codec: pure parsing, no ESP-IDF, host-tested.
 *
 * Wire format (docs/APAP.md), one record per TCP frame:
 *
 *   u32 BE frame length, counting these 4 bytes
 *   15-byte header, plaintext:
 *     i64 BE media time value
 *     u32 BE media time scale
 *     u24 BE sequence number
 *   ChaCha20-Poly1305 ciphertext of the plain body
 *   16-byte Poly1305 tag
 *   8-byte nonce counter, little-endian
 *
 * AEAD: AAD = header bytes 0..11 (time value + scale, not the sequence),
 * nonce = 4 zero bytes || the 8 trailing counter bytes, key = the stream key.
 *
 * Plain body: extension items, each varint type (non-zero), varint length,
 * then that many bytes; a single varint 0 ends the list; the rest of the body
 * is media data (one AAC access unit).  Varints are big-endian base-128:
 * 7 bits per byte, most significant group first, high bit set on every byte
 * except the last.
 *
 * Crypto stays with the caller (libsodium on the board); this module only
 * locates the pieces, so it can be tested against vectors without a library.
 */

#include <stddef.h>
#include <stdint.h>

#define APAP_LENGTH_BYTES        4
#define APAP_HEADER_BYTES        15
#define APAP_AAD_BYTES           12
#define APAP_TAG_BYTES           16
#define APAP_NONCE_COUNTER_BYTES 8
#define APAP_NONCE_BYTES         12
#define APAP_VARINT_MAX_BYTES    10

#define APAP_OK            0
#define APAP_NEED_MORE     1    // incomplete input: read more bytes, retry
#define APAP_ERR_ARG       (-1) // NULL pointer
#define APAP_ERR_LENGTH    (-2) // impossible length
#define APAP_ERR_TIME      (-3) // media time scale outside 1..INT32_MAX
#define APAP_ERR_VARINT    (-4) // truncated or overflowing varint
#define APAP_ERR_EXTENSION (-5) // item longer than the body, or no end

typedef struct {
  int64_t time_value; // media time = time_value / time_scale seconds
  uint32_t time_scale;
  uint32_t seq; // 24 bits
} apap_header_t;

typedef struct {
  const uint8_t *aad; // APAP_AAD_BYTES, inside the record
  const uint8_t *ciphertext;
  size_t ciphertext_len;
  const uint8_t *tag;              // APAP_TAG_BYTES, inside the record
  uint8_t nonce[APAP_NONCE_BYTES]; // ready for crypto_aead_..._ietf
  uint64_t nonce_counter;          // the trailing counter as a number
} apap_sealed_t;

// TCP framing.  APAP_OK and *frame_len (prefix included) once the 4-byte
// prefix is present; APAP_NEED_MORE before; APAP_ERR_LENGTH if the length
// cannot hold an empty sealed record or exceeds max_frame.
int apap_frame_length(const uint8_t *buf, size_t avail, size_t max_frame,
                      size_t *frame_len);

// Header of a record (the frame without its length prefix).
int apap_parse_header(const uint8_t *record, size_t record_len,
                      apap_header_t *header);

// Locate AAD, ciphertext, tag and build the nonce for a sealed record.
int apap_split_sealed(const uint8_t *record, size_t record_len,
                      apap_sealed_t *sealed);

// One big-endian base-128 varint.  *used = bytes consumed on APAP_OK.
int apap_varint(const uint8_t *p, size_t len, uint64_t *value, size_t *used);

// Extension item callback.  Return non-zero to stop parsing with that value.
typedef int (*apap_extension_cb)(uint64_t type, const uint8_t *data, size_t len,
                                 void *ctx);

// Walk the decrypted body: call cb (may be NULL) per extension item, then
// point *media at the media bytes that follow the terminator.
int apap_parse_body(const uint8_t *body, size_t body_len, apap_extension_cb cb,
                    void *ctx, const uint8_t **media, size_t *media_len);
