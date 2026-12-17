#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Media Data Control (MDC) message codec: pure helpers for the channel
 * described in docs/MDC.md (confirmed against macOS's own
 * APMediaDataControlServer).
 *
 * Transport: HAP-style blocks, u16 LE plaintext length (<= 1024), the
 * ChaCha20-Poly1305 ciphertext and a 16-byte tag, AAD = the two length bytes,
 * nonce = 4 zero bytes + u64 LE per-direction counter.
 *
 * Message: 32-byte big-endian header followed by a binary plist dictionary.
 *   0  u32 total length, header included
 *   4  kind: 'sync' (wants a reply), 'asyn', 'rply'
 *   8  u64 parameter
 *   16 u32 command FourCC (0 in replies)
 *   20 u64 request id (echoed in the reply)
 *   28 u32 status (OSStatus) in replies
 */
#define MDC_HEADER_BYTES 32
#define MDC_BLOCK_MAX    1024
#define MDC_TAG_BYTES    16
#define MDC_KEY_BYTES    32

#define MDC_FOURCC(a, b, c, d)                                            \
  (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | \
   (uint32_t)(d))
#define MDC_KIND_SYNC MDC_FOURCC('s', 'y', 'n', 'c')
#define MDC_KIND_ASYN MDC_FOURCC('a', 's', 'y', 'n')
#define MDC_KIND_RPLY MDC_FOURCC('r', 'p', 'l', 'y')

typedef struct {
  uint32_t total_len;
  uint32_t kind;
  uint64_t param;
  uint32_t command;
  uint64_t request_id;
  int32_t status;
} mdc_header_t;

/* Parse a header; false if len < 32 or total_len is not in [32, max]. */
bool mdc_parse_header(const uint8_t *msg, size_t len, size_t max,
                      mdc_header_t *h);

/* Reply header plus plist.  Returns the message length or 0. */
size_t mdc_build_reply(uint8_t *out, size_t cap, uint64_t param,
                       uint64_t request_id, int32_t status,
                       const uint8_t *plist, size_t plist_len);

/* A binary plist of an empty dictionary (42 bytes). */
extern const uint8_t mdc_empty_dict_plist[42];

/* "DataStream-Salt<seed in decimal>"; returns the length or 0. */
size_t mdc_salt(uint64_t seed, char *out, size_t cap);

/* FourCC as printable text (non-printables as '.'); out has room for 5. */
void mdc_fourcc_str(uint32_t v, char out[5]);

/* AEAD nonce for counter n. */
void mdc_nonce(uint64_t counter, uint8_t nonce[12]);
