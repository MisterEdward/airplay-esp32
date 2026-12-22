// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * HomeKit controller pairings added by the Home app (/pair-add,
 * /pair-remove, /pair-list).  Home adds the speaker over a
 * transient pair-setup, then registers its controllers here.  The request
 * and reply bodies are TLV8; both functions return the reply length, 0 on a
 * malformed request. A full table returns MaxPeers.
 */
#define HAP_PAIRINGS_MAX   16
#define HAP_PAIRING_ID_MAX 64

// Whoever proved its key in pair-verify. An empty id means nobody did.
typedef struct {
  char id[HAP_PAIRING_ID_MAX + 1];
  uint8_t pk[32];
} hap_controller_t;

// Transient pair-setup encrypts a session for anybody on the network. Once an
// admin is paired, only a session verified as a current admin (`by`) may
// change the table. Requests that would change nothing still succeed for
// everybody: Home repeats known adds and removes unknown ids over transient
// sessions. Without an admin any encrypted session may add the first one, and
// `by` then becomes that admin: Home sends /configure on the same session.
size_t hap_pairings_add_remove(const uint8_t *req, size_t req_len, uint8_t *out,
                               size_t cap, hap_controller_t *by);
// The same rule for the access settings of /configure.
bool hap_pairings_may_change(const hap_controller_t *by);
// seek_mode?pairauth. Off lets every encrypted session make changes.
void hap_pairings_set_guard(bool enabled);
bool hap_pairings_get_guard(void);
size_t hap_pairings_list(uint8_t *out, size_t cap);
size_t hap_pairings_count(void);
// Forget controllers and restore the boot access defaults. Save on idle.
void hap_pairings_clear(void);

#define HAP_LIST_CAP (3 + HAP_PAIRINGS_MAX * (HAP_PAIRING_ID_MAX + 41))
#define HAP_BLOB_CAP (6 + HAP_PAIRINGS_MAX * (HAP_PAIRING_ID_MAX + 34))

typedef struct {
  char id[HAP_PAIRING_ID_MAX + 1];
  uint8_t permissions;
} hap_peer_info_t;

// The debug snapshot intentionally excludes keys.
size_t hap_pairings_info(hap_peer_info_t *peers, bool *dirty);
bool hap_pairings_lookup(const uint8_t *id, size_t len, uint8_t pk[32]);
bool hap_pairings_dirty(void);
size_t hap_pairings_snapshot(uint8_t *blob, size_t cap, uint32_t *revision);
void hap_pairings_saved(uint32_t revision);
bool hap_pairings_restore(const uint8_t *blob, size_t len);
void hap_store_init(void);

typedef struct {
  bool enabled;
  uint8_t level;
} hap_access_t;

hap_access_t hap_access_get(void);
// A missing property (-1) preserves the previous field.
bool hap_access_update(int enabled, int level);
static inline unsigned hap_access_flags(hap_access_t a) {
  return a.enabled && a.level ? 0x404 : 0x4;
}
