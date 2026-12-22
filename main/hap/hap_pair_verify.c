#include <string.h>

#include "hap.h"
#include "hap_internal.h"
#include "tlv8.h"

#include "esp_log.h"
#include "hap_pairings.h"
#include "mbedtls/aes.h"
#include "sodium.h"

static const char *TAG = "hap_verify";

esp_err_t hap_pair_verify_m1(hap_session_t *session, const char *device_id,
                             const uint8_t *input, size_t input_len,
                             uint8_t *output, size_t output_capacity,
                             size_t *output_len) {
  *output_len = 0;
  if (!device_id || !*device_id || strlen(device_id) > HAP_PAIRING_ID_MAX ||
      session->session_established || session->pair_verify_state ||
      session->pair_setup_state || !tlv8_valid_single(input, input_len))
    return ESP_ERR_INVALID_STATE;
  size_t state_len = 0;
  const uint8_t *state =
      tlv8_find(input, input_len, TLV_TYPE_STATE, &state_len);
  if (!state || state_len != 1 || state[0] != PAIR_VERIFY_STATE_M1) {
    ESP_LOGE(TAG, "Invalid M1 state");
    return ESP_ERR_INVALID_ARG;
  }

  size_t client_pk_len = 0;
  const uint8_t *client_pk =
      tlv8_find(input, input_len, TLV_TYPE_PUBLIC_KEY, &client_pk_len);
  if (!client_pk || client_pk_len != HAP_X25519_KEY_SIZE) {
    ESP_LOGE(TAG, "Invalid M1 public key");
    return ESP_ERR_INVALID_ARG;
  }

  memcpy(session->client_public_key, client_pk, HAP_X25519_KEY_SIZE);

  if (crypto_scalarmult(session->shared_secret, session->session_secret_key,
                        session->client_public_key) != 0) {
    ESP_LOGE(TAG, "X25519 key exchange failed");
    return ESP_FAIL;
  }

  // Home knows the accessory by the same pi as /configure and /info.
  size_t device_id_len = strlen(device_id);

  uint8_t accessory_info[128];
  size_t accessory_info_len = 0;
  memcpy(accessory_info + accessory_info_len, session->session_public_key,
         HAP_X25519_KEY_SIZE);
  accessory_info_len += HAP_X25519_KEY_SIZE;
  memcpy(accessory_info + accessory_info_len, device_id, device_id_len);
  accessory_info_len += device_id_len;
  memcpy(accessory_info + accessory_info_len, session->client_public_key,
         HAP_X25519_KEY_SIZE);
  accessory_info_len += HAP_X25519_KEY_SIZE;

  uint8_t signature[crypto_sign_BYTES];
  crypto_sign_detached(signature, NULL, accessory_info, accessory_info_len,
                       session->device_secret_key);

  uint8_t sub_tlv[256];
  tlv8_encoder_t sub_enc;
  tlv8_encoder_init(&sub_enc, sub_tlv, sizeof(sub_tlv));
  tlv8_encode(&sub_enc, TLV_TYPE_IDENTIFIER, (const uint8_t *)device_id,
              device_id_len);
  tlv8_encode(&sub_enc, TLV_TYPE_SIGNATURE, signature, crypto_sign_BYTES);

  uint8_t session_key[32];
  hap_hkdf_sha512((uint8_t *)"Pair-Verify-Encrypt-Salt", 24,
                  session->shared_secret, HAP_X25519_KEY_SIZE,
                  (uint8_t *)"Pair-Verify-Encrypt-Info", 24, session_key, 32);

  uint8_t nonce[12] = {0, 0, 0, 0, 'P', 'V', '-', 'M', 's', 'g', '0', '2'};
  uint8_t encrypted[256 + crypto_aead_chacha20poly1305_ietf_ABYTES];
  unsigned long long encrypted_len = 0;

  crypto_aead_chacha20poly1305_ietf_encrypt(encrypted, &encrypted_len, sub_tlv,
                                            tlv8_encoder_size(&sub_enc), NULL,
                                            0, NULL, nonce, session_key);

  tlv8_encoder_t enc;
  tlv8_encoder_init(&enc, output, output_capacity);
  bool ok = tlv8_encode_byte(&enc, TLV_TYPE_STATE, PAIR_VERIFY_STATE_M2) &&
            tlv8_encode(&enc, TLV_TYPE_PUBLIC_KEY, session->session_public_key,
                        HAP_X25519_KEY_SIZE) &&
            tlv8_encode(&enc, TLV_TYPE_ENCRYPTED_DATA, encrypted,
                        (size_t)encrypted_len);
  if (ok) {
    *output_len = tlv8_encoder_size(&enc);
    session->pair_verify_state = PAIR_VERIFY_STATE_M2;
    session->verify_tlv_pending = true;
    memcpy(session->encrypt_key, session_key, sizeof(session_key));
  }
  sodium_memzero(session_key, sizeof(session_key));
  return ok ? ESP_OK : ESP_ERR_NO_MEM;
}

static bool check_controller(hap_session_t *s, const uint8_t *plain, size_t n) {
  size_t id_len, sig_len;
  if (!tlv8_valid_single(plain, n))
    return false;
  const uint8_t *id = tlv8_find(plain, n, TLV_TYPE_IDENTIFIER, &id_len);
  const uint8_t *sig = tlv8_find(plain, n, TLV_TYPE_SIGNATURE, &sig_len);
  uint8_t pk[crypto_sign_PUBLICKEYBYTES];
  if (!sig || sig_len != crypto_sign_BYTES ||
      !hap_pairings_lookup(id, id_len, pk))
    return false;
  uint8_t transcript[2 * HAP_X25519_KEY_SIZE + HAP_PAIRING_ID_MAX];
  memcpy(transcript, s->client_public_key, 32);
  memcpy(transcript + 32, id, id_len);
  memcpy(transcript + 32 + id_len, s->session_public_key, 32);
  if (crypto_sign_verify_detached(sig, transcript, 64 + id_len, pk) != 0)
    return false;
  // The lookup accepted the id, so it fits and has no zero byte inside.
  memcpy(s->controller.id, id, id_len);
  s->controller.id[id_len] = '\0';
  memcpy(s->controller.pk, pk, sizeof(pk));
  return true;
}

esp_err_t hap_pair_verify_m3(hap_session_t *session, const uint8_t *input,
                             size_t input_len, uint8_t *output,
                             size_t output_capacity, size_t *output_len) {
  *output_len = 0;
  if (session->session_established || output_capacity < 6)
    return ESP_ERR_INVALID_STATE;
  bool pending = session->verify_tlv_pending &&
                 session->pair_verify_state == PAIR_VERIFY_STATE_M2;
  session->verify_tlv_pending = false;
  session->controller = (hap_controller_t){0};
  size_t state_len, encrypted_len;
  const uint8_t *state =
      tlv8_find(input, input_len, TLV_TYPE_STATE, &state_len);
  const uint8_t *encrypted =
      tlv8_find(input, input_len, TLV_TYPE_ENCRYPTED_DATA, &encrypted_len);
  // Identifier (up to 64 B), signature and tag fit in a single TLV.
  uint8_t plaintext[255];
  unsigned long long len = 0;
  static const uint8_t nonce[12] = {0,   0,   0,   0,   'P', 'V',
                                    '-', 'M', 's', 'g', '0', '3'};
  bool valid = pending && tlv8_valid_single(input, input_len) && state &&
               state_len == 1 && state[0] == PAIR_VERIFY_STATE_M3 &&
               encrypted &&
               crypto_aead_chacha20poly1305_ietf_decrypt(
                   plaintext, &len, NULL, encrypted, encrypted_len, NULL, 0,
                   nonce, session->encrypt_key) == 0 &&
               check_controller(session, plaintext, (size_t)len);
  sodium_memzero(plaintext, sizeof(plaintext));

  tlv8_encoder_t enc;
  tlv8_encoder_init(&enc, output, output_capacity);
  tlv8_encode_byte(&enc, TLV_TYPE_STATE, PAIR_VERIFY_STATE_M4);
  session->pair_verify_state = PAIR_VERIFY_STATE_M4;
  if (!valid) {
    sodium_memzero(session->encrypt_key, sizeof(session->encrypt_key));
    sodium_memzero(session->shared_secret, sizeof(session->shared_secret));
    tlv8_encode_byte(&enc, TLV_TYPE_ERROR, TLV_ERROR_AUTHENTICATION);
    *output_len = tlv8_encoder_size(&enc);
    return ESP_ERR_INVALID_STATE;
  }
  hap_hkdf_sha512((uint8_t *)"Control-Salt", 12, session->shared_secret,
                  HAP_X25519_KEY_SIZE, (uint8_t *)"Control-Read-Encryption-Key",
                  27, session->encrypt_key, 32);
  hap_hkdf_sha512((uint8_t *)"Control-Salt", 12, session->shared_secret,
                  HAP_X25519_KEY_SIZE,
                  (uint8_t *)"Control-Write-Encryption-Key", 28,
                  session->decrypt_key, 32);
  session->encrypt_nonce = session->decrypt_nonce = 0;
  hap_derive_event_keys(session, session->shared_secret, HAP_X25519_KEY_SIZE);
  session->session_established = true;
  *output_len = tlv8_encoder_size(&enc);
  return ESP_OK;
}

esp_err_t hap_pair_verify_m1_raw(hap_session_t *session, const uint8_t *input,
                                 size_t input_len, uint8_t *output,
                                 size_t output_capacity, size_t *output_len) {
  const uint8_t *client_epk;

  if (input_len >= 68) {
    client_epk = input + 4;
  } else if (input_len >= 64) {
    client_epk = input;
  } else if (input_len >= 32) {
    client_epk = input;
  } else {
    ESP_LOGE(TAG, "Input too short for pair-verify: %zu", input_len);
    return ESP_ERR_INVALID_ARG;
  }

  memcpy(session->client_public_key, client_epk, HAP_X25519_KEY_SIZE);

  if (crypto_scalarmult(session->shared_secret, session->session_secret_key,
                        session->client_public_key) != 0) {
    ESP_LOGE(TAG, "X25519 key exchange failed");
    return ESP_FAIL;
  }

  uint8_t aes_key[16];
  uint8_t aes_iv[16];

  {
    crypto_hash_sha512_state state;
    uint8_t hash[64];
    crypto_hash_sha512_init(&state);
    crypto_hash_sha512_update(&state, (const uint8_t *)"Pair-Verify-AES-Key",
                              19);
    crypto_hash_sha512_update(&state, session->shared_secret, 32);
    crypto_hash_sha512_final(&state, hash);
    memcpy(aes_key, hash, sizeof(aes_key));
  }

  {
    crypto_hash_sha512_state state;
    uint8_t hash[64];
    crypto_hash_sha512_init(&state);
    crypto_hash_sha512_update(&state, (const uint8_t *)"Pair-Verify-AES-IV",
                              18);
    crypto_hash_sha512_update(&state, session->shared_secret, 32);
    crypto_hash_sha512_final(&state, hash);
    memcpy(aes_iv, hash, sizeof(aes_iv));
  }

  uint8_t signed_data[64];
  memcpy(signed_data, session->session_public_key, 32);
  memcpy(signed_data + 32, session->client_public_key, 32);

  uint8_t signature[64];
  crypto_sign_detached(signature, NULL, signed_data, sizeof(signed_data),
                       session->device_secret_key);

  if (output_capacity < 96) {
    ESP_LOGE(TAG, "Output buffer too small for M2 (need 96, have %zu)",
             output_capacity);
    return ESP_ERR_NO_MEM;
  }

  memcpy(output, session->session_public_key, 32);

  mbedtls_aes_context aes_ctx;
  mbedtls_aes_init(&aes_ctx);
  mbedtls_aes_setkey_enc(&aes_ctx, aes_key, 128);

  uint8_t stream_block[16] = {0};
  size_t nc_off = 0;
  uint8_t nonce_counter[16];
  memcpy(nonce_counter, aes_iv, sizeof(nonce_counter));

  mbedtls_aes_crypt_ctr(&aes_ctx, sizeof(signature), &nc_off, nonce_counter,
                        stream_block, signature, output + 32);
  mbedtls_aes_free(&aes_ctx);

  *output_len = 96;
  session->pair_verify_state = PAIR_VERIFY_STATE_M2;

  memcpy(session->encrypt_key, aes_key, sizeof(aes_key));
  memcpy(session->decrypt_key, aes_iv, sizeof(aes_iv));

  return ESP_OK;
}

esp_err_t hap_pair_verify_m3_raw(hap_session_t *session, const uint8_t *input,
                                 size_t input_len, uint8_t *output,
                                 size_t output_capacity, size_t *output_len) {
  (void)output_capacity;
  // This path does not check the signature, so it identifies nobody.
  session->controller = (hap_controller_t){0};

  const uint8_t *encrypted_sig;

  if (input_len >= 68) {
    encrypted_sig = input + 4;
  } else if (input_len >= 64) {
    encrypted_sig = input;
  } else {
    ESP_LOGE(TAG, "Input too short for M3: %zu", input_len);
    return ESP_ERR_INVALID_ARG;
  }

  uint8_t aes_key[16];
  uint8_t aes_iv[16];

  {
    crypto_hash_sha512_state state;
    uint8_t hash[64];
    crypto_hash_sha512_init(&state);
    crypto_hash_sha512_update(&state, (const uint8_t *)"Pair-Verify-AES-Key",
                              19);
    crypto_hash_sha512_update(&state, session->shared_secret, 32);
    crypto_hash_sha512_final(&state, hash);
    memcpy(aes_key, hash, sizeof(aes_key));
  }

  {
    crypto_hash_sha512_state state;
    uint8_t hash[64];
    crypto_hash_sha512_init(&state);
    crypto_hash_sha512_update(&state, (const uint8_t *)"Pair-Verify-AES-IV",
                              18);
    crypto_hash_sha512_update(&state, session->shared_secret, 32);
    crypto_hash_sha512_final(&state, hash);
    memcpy(aes_iv, hash, sizeof(aes_iv));
  }

  uint8_t client_signature[64];
  mbedtls_aes_context aes_ctx;
  mbedtls_aes_init(&aes_ctx);
  mbedtls_aes_setkey_enc(&aes_ctx, aes_key, 128);

  uint8_t stream_block[16] = {0};
  size_t nc_off = 0;
  uint8_t nonce_counter[16];
  memcpy(nonce_counter, aes_iv, sizeof(nonce_counter));

  mbedtls_aes_crypt_ctr(&aes_ctx, sizeof(client_signature), &nc_off,
                        nonce_counter, stream_block, encrypted_sig,
                        client_signature);
  mbedtls_aes_free(&aes_ctx);

  ESP_LOGW(TAG, "Skipping signature verification (transient pairing)");

  hap_hkdf_sha512((uint8_t *)"Control-Salt", 12, session->shared_secret,
                  HAP_X25519_KEY_SIZE, (uint8_t *)"Control-Read-Encryption-Key",
                  27, session->decrypt_key, 32);

  hap_hkdf_sha512((uint8_t *)"Control-Salt", 12, session->shared_secret,
                  HAP_X25519_KEY_SIZE,
                  (uint8_t *)"Control-Write-Encryption-Key", 28,
                  session->encrypt_key, 32);

  session->encrypt_nonce = 0;
  session->decrypt_nonce = 0;

  *output_len = 0;
  hap_derive_event_keys(session, session->shared_secret, HAP_X25519_KEY_SIZE);
  session->pair_verify_state = PAIR_VERIFY_STATE_M4;
  session->session_established = true;

  return ESP_OK;
}
