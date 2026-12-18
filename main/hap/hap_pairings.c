// SPDX-License-Identifier: GPL-3.0-or-later
#include "hap_pairings.h"

#include <string.h>

#include "tlv8.h"

#define TLV_TYPE_PERMISSIONS 0x0B
#define TLV_TYPE_SEPARATOR   0xFF
#define METHOD_ADD           3
#define METHOD_REMOVE        4

typedef struct {
  char id[HAP_PAIRING_ID_MAX + 1];
  uint8_t pk[32];
  uint8_t permissions;
  bool used;
} pairing_t;

static pairing_t s_pairings[HAP_PAIRINGS_MAX];

static pairing_t *find(const char *id) {
  for (int i = 0; i < HAP_PAIRINGS_MAX; i++) {
    if (s_pairings[i].used && strcmp(s_pairings[i].id, id) == 0) {
      return &s_pairings[i];
    }
  }
  return NULL;
}

static size_t state2(uint8_t *out, size_t cap, uint8_t error) {
  tlv8_encoder_t enc;
  tlv8_encoder_init(&enc, out, cap);
  if (!tlv8_encode_byte(&enc, TLV_TYPE_STATE, 2) ||
      (error && !tlv8_encode_byte(&enc, TLV_TYPE_ERROR, error))) {
    return 0;
  }
  return tlv8_encoder_size(&enc);
}

size_t hap_pairings_add_remove(const uint8_t *req, size_t req_len, uint8_t *out,
                               size_t cap) {
  size_t id_len = 0, pk_len = 0, m_len = 0, perm_len = 0;
  const uint8_t *id = tlv8_find(req, req_len, TLV_TYPE_IDENTIFIER, &id_len);
  const uint8_t *pk = tlv8_find(req, req_len, TLV_TYPE_PUBLIC_KEY, &pk_len);
  const uint8_t *m = tlv8_find(req, req_len, TLV_TYPE_METHOD, &m_len);
  const uint8_t *perm =
      tlv8_find(req, req_len, TLV_TYPE_PERMISSIONS, &perm_len);
  if (!id || id_len == 0 || id_len > HAP_PAIRING_ID_MAX) {
    return 0;
  }
  char key[HAP_PAIRING_ID_MAX + 1];
  memcpy(key, id, id_len);
  key[id_len] = '\0';
  // Remove carries no public key; add always does (as in shairport-sync).
  bool remove = (m && m_len == 1 && m[0] == METHOD_REMOVE) ||
                (!pk && !(m && m_len == 1 && m[0] == METHOD_ADD));
  pairing_t *p = find(key);
  if (remove) {
    if (p) {
      p->used = false;
    }
    return state2(out, cap, 0);
  }
  if (!pk || pk_len != 32) {
    return 0;
  }
  if (!p) {
    for (int i = 0; i < HAP_PAIRINGS_MAX && !p; i++) {
      if (!s_pairings[i].used) {
        p = &s_pairings[i];
      }
    }
    if (!p) {
      return state2(out, cap, TLV_ERROR_MAX_PEERS);
    }
  }
  memcpy(p->id, key, id_len + 1);
  memcpy(p->pk, pk, 32);
  p->permissions = perm && perm_len == 1 ? perm[0] : 1;
  p->used = true;
  return state2(out, cap, 0);
}

size_t hap_pairings_list(uint8_t *out, size_t cap) {
  tlv8_encoder_t enc;
  tlv8_encoder_init(&enc, out, cap);
  if (!tlv8_encode_byte(&enc, TLV_TYPE_STATE, 2)) {
    return 0;
  }
  bool first = true;
  for (int i = 0; i < HAP_PAIRINGS_MAX; i++) {
    const pairing_t *p = &s_pairings[i];
    if (!p->used) {
      continue;
    }
    if ((!first && !tlv8_encode(&enc, TLV_TYPE_SEPARATOR, NULL, 0)) ||
        !tlv8_encode(&enc, TLV_TYPE_IDENTIFIER, (const uint8_t *)p->id,
                     strlen(p->id)) ||
        !tlv8_encode(&enc, TLV_TYPE_PUBLIC_KEY, p->pk, 32) ||
        !tlv8_encode_byte(&enc, TLV_TYPE_PERMISSIONS, p->permissions)) {
      return 0;
    }
    first = false;
  }
  return tlv8_encoder_size(&enc);
}

size_t hap_pairings_count(void) {
  size_t n = 0;
  for (int i = 0; i < HAP_PAIRINGS_MAX; i++) {
    n += s_pairings[i].used;
  }
  return n;
}

void hap_pairings_clear(void) {
  memset(s_pairings, 0, sizeof(s_pairings));
}
