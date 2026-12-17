// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_apap_open.h"
#include "sodium.h"

int apap_open_record(const uint8_t *record, size_t len, const uint8_t key[32],
                     uint8_t *scratch, size_t capacity, apap_header_t *header,
                     const uint8_t **media, size_t *media_len) {
  if (!key || !scratch || !media || !media_len || !header)
    return APAP_ERR_ARG;
  *media = NULL;
  *media_len = 0;
  apap_sealed_t s;
  if (apap_split_sealed(record, len, &s) || !s.ciphertext_len ||
      s.ciphertext_len > capacity)
    return APAP_ERR_LENGTH;
  if (crypto_aead_chacha20poly1305_ietf_decrypt_detached(
          scratch, NULL, s.ciphertext, s.ciphertext_len, s.tag, s.aad,
          APAP_AAD_BYTES, s.nonce, key) != 0)
    return APAP_ERR_AUTH;
  if (apap_parse_header(record, len, header))
    return APAP_ERR_TIME;
  return apap_parse_body(scratch, s.ciphertext_len, NULL, NULL, media,
                         media_len);
}
