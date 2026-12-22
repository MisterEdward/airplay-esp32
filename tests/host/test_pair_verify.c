// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sodium.h>

#include "hap.h"
#include "hap_internal.h"
#include "hap_pairings.h"
#include "tlv8.h"

enum trial { OK, WRONG, UNKNOWN, SHORT, BAD_TAG, DUPLICATE, NO_M1, REMOVED };

static void derive(uint8_t *out, const uint8_t *secret, const char *salt,
                   const char *info) {
  assert(!hap_hkdf_sha512((const uint8_t *)salt, strlen(salt), secret, 32,
                          (const uint8_t *)info, strlen(info), out, 32));
}

static void trial(enum trial mode) {
  hap_session_t s = {0};
  uint8_t pk[32], sk[64], cp[32], cs[32], req[256], resp[256], key[32],
      secret[32];
  uint8_t plain[256], sig[64], message[128], ct[256];
  const uint8_t id[] = "Controller";
  const char *pi = "12345678-1000-4000-8000-000000000123";
  size_t n, len;
  tlv8_encoder_t e;
  hap_pairings_clear();
  assert(!crypto_box_keypair(cp, cs));
  assert(!crypto_box_keypair(s.session_public_key, s.session_secret_key));
  assert(!crypto_sign_keypair(s.device_public_key, s.device_secret_key));
  assert(!crypto_sign_keypair(pk, sk));
  tlv8_encoder_init(&e, req, sizeof(req));
  assert(tlv8_encode_byte(&e, 0, 3) && tlv8_encode(&e, 1, id, sizeof(id) - 1) &&
         tlv8_encode(&e, 3, pk, 32));
  if (mode != UNKNOWN)
    assert(hap_pairings_add_remove(req, e.size, resp, sizeof(resp), NULL) == 3);
  tlv8_encoder_init(&e, req, sizeof(req));
  assert(tlv8_encode_byte(&e, 6, 1) && tlv8_encode(&e, 3, cp, 32));
  assert(hap_pair_verify_m1(&s, pi, req, e.size, resp, sizeof(resp), &n) ==
         ESP_OK);
  assert(!s.session_established && s.verify_tlv_pending);
  const uint8_t *ap = tlv8_find(resp, n, 3, &len);
  assert(ap && len == 32 && !crypto_scalarmult(secret, cs, ap));
  derive(key, secret, "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info");
  const uint8_t *encrypted = tlv8_find(resp, n, 5, &len);
  unsigned long long m;
  assert(encrypted && !crypto_aead_chacha20poly1305_ietf_decrypt(
                          plain, &m, NULL, encrypted, len, NULL, 0,
                          (const uint8_t *)"\0\0\0\0PV-Msg02", key));
  const uint8_t *accessory = tlv8_find(plain, m, 1, &len);
  assert(accessory && len == strlen(pi) && !memcmp(accessory, pi, len));
  memcpy(message, ap, 32);
  memcpy(message + 32, pi, len);
  memcpy(message + 32 + len, cp, 32);
  const uint8_t *signature = tlv8_find(plain, m, 10, &len);
  assert(signature && len == 64 &&
         !crypto_sign_verify_detached(signature, message, 64 + strlen(pi),
                                      s.device_public_key));
  memcpy(message, cp, 32);
  memcpy(message + 32, id, sizeof(id) - 1);
  memcpy(message + 32 + sizeof(id) - 1, ap, 32);
  assert(!crypto_sign_detached(sig, NULL, message, 64 + sizeof(id) - 1, sk));
  if (mode == WRONG)
    sig[7] ^= 1;
  tlv8_encoder_init(&e, plain, sizeof(plain));
  assert(tlv8_encode(&e, 1, id, sizeof(id) - 1) &&
         tlv8_encode(&e, 10, sig, 64));
  if (mode == DUPLICATE)
    assert(tlv8_encode(&e, 1, id, sizeof(id) - 1));
  assert(!crypto_aead_chacha20poly1305_ietf_encrypt(
      ct, &m, plain, e.size, NULL, 0, NULL, (const uint8_t *)"\0\0\0\0PV-Msg03",
      key));
  if (mode == BAD_TAG)
    ct[m - 1] ^= 1;
  if (mode == NO_M1)
    s.verify_tlv_pending = false;
  if (mode == REMOVED)
    hap_pairings_clear();
  tlv8_encoder_init(&e, req, sizeof(req));
  assert(tlv8_encode_byte(&e, 6, 3) && tlv8_encode(&e, 5, ct, m));
  int result = hap_pair_verify_m3(&s, req, e.size - (mode == SHORT), resp,
                                  sizeof(resp), &n);
  assert(!s.verify_tlv_pending && !memcmp(resp, "\x06\x01\x04", 3));
  if (mode == OK) {
    assert(result == ESP_OK && n == 3 && s.session_established);
    assert(!strcmp(s.controller.id, (const char *)id) &&
           !memcmp(s.controller.pk, pk, 32));
    assert(!s.encrypt_nonce && !s.decrypt_nonce && !s.pair_setup_transient);
    assert(!memcmp(s.shared_secret, secret, 32));
    derive(key, secret, "Control-Salt", "Control-Read-Encryption-Key");
    assert(!memcmp(key, s.encrypt_key, 32));
    derive(key, secret, "Control-Salt", "Control-Write-Encryption-Key");
    assert(!memcmp(key, s.decrypt_key, 32));
  } else {
    assert(result != ESP_OK && n == 6 && !s.session_established);
    assert(!s.controller.id[0]);
    assert(!memcmp(resp + 3, "\x07\x01\x02", 3));
    assert(sodium_is_zero(s.shared_secret, 32) &&
           sodium_is_zero(s.encrypt_key, 32));
  }
}
int main(void) {
  assert(sodium_init() >= 0);
  for (int i = OK; i <= REMOVED; i++)
    trial(i);
  // The raw exchange skips the signature and must not keep an identity.
  hap_session_t raw = {.controller = {.id = "Controller"}};
  uint8_t in[68] = {0}, out[64];
  size_t n;
  hap_pair_verify_m3_raw(&raw, in, sizeof(in), out, sizeof(out), &n);
  assert(!raw.controller.id[0]);
  puts("HAP pair-verify passed (8 trials, real libsodium)");
}
