// SPDX-License-Identifier: GPL-3.0-or-later
#include "hap_pairings.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "tlv8.h"

#define TLV_TYPE_PERMISSIONS 0x0B
#define TLV_TYPE_SEPARATOR   0xFF
#define METHOD_ADD           3
#define METHOD_REMOVE        4
#define PERMISSION_ADMIN     0x01

typedef struct {
  char id[HAP_PAIRING_ID_MAX + 1];
  uint8_t pk[32];
  uint8_t permissions;
  bool used;
} pairing_t;

static pairing_t s_pairings[HAP_PAIRINGS_MAX];

static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t s_revision, s_saved;
static hap_access_t s_access = {.enabled = true};

hap_access_t hap_access_get(void) {
  pthread_mutex_lock(&s_lock);
  hap_access_t a = s_access;
  pthread_mutex_unlock(&s_lock);
  return a;
}

bool hap_access_update(int enabled, int level) {
  if (enabled < -1 || enabled > 1 || level < -1 || level > 2)
    return false;
  pthread_mutex_lock(&s_lock);
  hap_access_t old = s_access;
  if (enabled >= 0)
    s_access.enabled = enabled;
  if (level >= 0)
    s_access.level = level;
  bool changed = old.enabled != s_access.enabled || old.level != s_access.level;
  if (changed)
    s_revision++;
  pthread_mutex_unlock(&s_lock);
  return changed;
}

static bool valid_id(const uint8_t *id, size_t len) {
  return id && len && len <= HAP_PAIRING_ID_MAX && !memchr(id, 0, len);
}

static pairing_t *find(const char *id) {
  for (int i = 0; i < HAP_PAIRINGS_MAX; i++) {
    if (s_pairings[i].used && strcmp(s_pairings[i].id, id) == 0) {
      return &s_pairings[i];
    }
  }
  return NULL;
}

static bool s_guard = true;

void hap_pairings_set_guard(bool enabled) {
  __atomic_store_n(&s_guard, enabled, __ATOMIC_RELAXED);
}

bool hap_pairings_get_guard(void) {
  return __atomic_load_n(&s_guard, __ATOMIC_RELAXED);
}

static bool have_admin_locked(void) {
  for (int i = 0; i < HAP_PAIRINGS_MAX; i++)
    if (s_pairings[i].used && (s_pairings[i].permissions & PERMISSION_ADMIN))
      return true;
  return false;
}

static bool may_change_locked(const hap_controller_t *by) {
  if (!hap_pairings_get_guard() || !have_admin_locked())
    return true;
  // The session may have outlived its pairing.
  const pairing_t *p = by && by->id[0] ? find(by->id) : NULL;
  return p && (p->permissions & PERMISSION_ADMIN) && !memcmp(p->pk, by->pk, 32);
}

bool hap_pairings_may_change(const hap_controller_t *by) {
  pthread_mutex_lock(&s_lock);
  bool allowed = may_change_locked(by);
  pthread_mutex_unlock(&s_lock);
  return allowed;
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

static size_t change_locked(const uint8_t *req, size_t req_len, uint8_t *out,
                            size_t cap, hap_controller_t *by) {
  if (!tlv8_valid_single(req, req_len))
    return 0;
  size_t id_len = 0, pk_len = 0, m_len = 0, perm_len = 0;
  const uint8_t *id = tlv8_find(req, req_len, TLV_TYPE_IDENTIFIER, &id_len);
  const uint8_t *pk = tlv8_find(req, req_len, TLV_TYPE_PUBLIC_KEY, &pk_len);
  const uint8_t *m = tlv8_find(req, req_len, TLV_TYPE_METHOD, &m_len);
  const uint8_t *perm =
      tlv8_find(req, req_len, TLV_TYPE_PERMISSIONS, &perm_len);
  if (!valid_id(id, id_len) || cap < 3 || !m || m_len != 1 ||
      (m[0] != METHOD_ADD && m[0] != METHOD_REMOVE)) {
    return 0;
  }
  char key[HAP_PAIRING_ID_MAX + 1];
  memcpy(key, id, id_len);
  key[id_len] = '\0';
  pairing_t *p = find(key);
  if (m[0] == METHOD_REMOVE) {
    if (p) {
      if (!may_change_locked(by))
        return state2(out, cap, TLV_ERROR_AUTHENTICATION);
      memset(p, 0, sizeof(*p));
      s_revision++;
    }
    return state2(out, cap, 0);
  }
  if (!pk || pk_len != 32 || (perm && perm_len != 1)) {
    return 0;
  }
  uint8_t permissions = perm ? perm[0] : 0;
  if (p) {
    // Changing an existing key requires an explicit remove, then add.
    if (memcmp(p->pk, pk, 32)) {
      return state2(out, cap, TLV_ERROR_AUTHENTICATION);
    }
    if (p->permissions == permissions) {
      return state2(out, cap, 0);
    }
  }
  if (!may_change_locked(by))
    return state2(out, cap, TLV_ERROR_AUTHENTICATION);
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
  // Only the session that really adds the first admin takes its identity. The
  // no-op reply above must not, since anybody can read the keys with
  // /pair-list.
  if (by && (permissions & PERMISSION_ADMIN) && !have_admin_locked()) {
    memcpy(by->id, key, id_len + 1);
    memcpy(by->pk, pk, 32);
  }
  memcpy(p->id, key, id_len + 1);
  memcpy(p->pk, pk, 32);
  p->permissions = permissions;
  s_revision++;
  p->used = true;
  return state2(out, cap, 0);
}

size_t hap_pairings_add_remove(const uint8_t *req, size_t len, uint8_t *out,
                               size_t cap, hap_controller_t *by) {
  pthread_mutex_lock(&s_lock);
  size_t n = change_locked(req, len, out, cap, by);
  pthread_mutex_unlock(&s_lock);
  return n;
}

static size_t list_locked(uint8_t *out, size_t cap) {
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

size_t hap_pairings_list(uint8_t *out, size_t cap) {
  pthread_mutex_lock(&s_lock);
  size_t n = list_locked(out, cap);
  pthread_mutex_unlock(&s_lock);
  return n;
}

size_t hap_pairings_info(hap_peer_info_t *peers, bool *dirty) {
  size_t n = 0;
  pthread_mutex_lock(&s_lock);
  for (int i = 0; i < HAP_PAIRINGS_MAX; i++) {
    const pairing_t *p = &s_pairings[i];
    if (p->used) {
      if (peers) {
        memcpy(peers[n].id, p->id, sizeof(p->id));
        peers[n].permissions = p->permissions;
      }
      n++;
    }
  }
  if (dirty)
    *dirty = s_revision != s_saved;
  pthread_mutex_unlock(&s_lock);
  return n;
}

size_t hap_pairings_count(void) {
  return hap_pairings_info(NULL, NULL);
}

bool hap_pairings_lookup(const uint8_t *id, size_t len, uint8_t pk[32]) {
  if (!valid_id(id, len))
    return false;
  char key[HAP_PAIRING_ID_MAX + 1];
  memcpy(key, id, len);
  key[len] = 0;
  pthread_mutex_lock(&s_lock);
  pairing_t *p = find(key);
  if (p)
    memcpy(pk, p->pk, 32);
  pthread_mutex_unlock(&s_lock);
  return p != NULL;
}

void hap_pairings_clear(void) {
  pthread_mutex_lock(&s_lock);
  memset(s_pairings, 0, sizeof(s_pairings));
  s_access = (hap_access_t){.enabled = true};
  s_revision++;
  pthread_mutex_unlock(&s_lock);
}

bool hap_pairings_dirty(void) {
  pthread_mutex_lock(&s_lock);
  bool dirty = s_revision != s_saved;
  pthread_mutex_unlock(&s_lock);
  return dirty;
}

// NVS supplies the CRC. Store only used slots, without compiler padding.
// HK, format version, count, enabled, level, then {id length, id, Ed25519
// public key, perms}.
size_t hap_pairings_snapshot(uint8_t *blob, size_t cap, uint32_t *revision) {
  if (cap < HAP_BLOB_CAP)
    return 0;
  memcpy(blob, "HK", 2);
  blob[2] = 2;
  blob[3] = 0;
  size_t pos = 6;
  pthread_mutex_lock(&s_lock);
  blob[4] = s_access.enabled;
  blob[5] = s_access.level;
  for (int i = 0; i < HAP_PAIRINGS_MAX; i++) {
    const pairing_t *p = &s_pairings[i];
    if (!p->used)
      continue;
    size_t n = strlen(p->id);
    blob[pos++] = n;
    memcpy(blob + pos, p->id, n);
    pos += n;
    memcpy(blob + pos, p->pk, 32);
    pos += 32;
    blob[pos++] = p->permissions;
    blob[3]++;
  }
  *revision = s_revision;
  pthread_mutex_unlock(&s_lock);
  return pos;
}

void hap_pairings_saved(uint32_t revision) {
  pthread_mutex_lock(&s_lock);
  if (revision == s_revision)
    s_saved = revision;
  pthread_mutex_unlock(&s_lock);
}

bool hap_pairings_restore(const uint8_t *blob, size_t len) {
  if (len < 4 || memcmp(blob, "HK", 2) || (blob[2] != 1 && blob[2] != 2) ||
      blob[3] > HAP_PAIRINGS_MAX)
    return false;
  hap_access_t access = {.enabled = true};
  if (blob[2] == 2) {
    if (len < 6 || blob[4] > 1 || blob[5] > 2)
      return false;
    access.enabled = blob[4];
    access.level = blob[5];
  }
  pairing_t *next = calloc(HAP_PAIRINGS_MAX, sizeof(*next));
  if (!next)
    return false;
  size_t pos = blob[2] == 1 ? 4 : 6;
  for (int i = 0; i < blob[3]; i++) {
    if (pos == len)
      goto bad;
    size_t n = blob[pos++];
    if (len - pos < n + 33 || !valid_id(blob + pos, n))
      goto bad;
    memcpy(next[i].id, blob + pos, n);
    for (int j = 0; j < i; j++) {
      if (!strcmp(next[i].id, next[j].id))
        goto bad;
    }
    pos += n;
    memcpy(next[i].pk, blob + pos, 32);
    pos += 32;
    next[i].permissions = blob[pos++];
    next[i].used = true;
  }
  if (pos != len)
    goto bad;
  pthread_mutex_lock(&s_lock);
  memcpy(s_pairings, next, sizeof(s_pairings));
  s_access = access;
  s_saved = ++s_revision;
  pthread_mutex_unlock(&s_lock);
  free(next);
  return true;
bad:
  free(next);
  return false;
}
