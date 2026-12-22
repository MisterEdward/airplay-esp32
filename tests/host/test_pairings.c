// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "hap_pairings.h"
#include "tlv8.h"

static size_t request(uint8_t *buf, size_t cap, int method, const char *id,
                      const uint8_t *pk) {
  tlv8_encoder_t e;
  tlv8_encoder_init(&e, buf, cap);
  assert(tlv8_encode_byte(&e, TLV_TYPE_STATE, 1));
  assert(tlv8_encode_byte(&e, TLV_TYPE_METHOD, (uint8_t)method));
  assert(tlv8_encode(&e, TLV_TYPE_IDENTIFIER, (const uint8_t *)id, strlen(id)));
  if (pk) {
    assert(tlv8_encode(&e, TLV_TYPE_PUBLIC_KEY, pk, 32));
    assert(tlv8_encode_byte(&e, 0x0B, 1));
  }
  return tlv8_encoder_size(&e);
}

// A device on the network that only did a transient pair-setup, against a
// speaker already paired with a Home.
static void strangers(void) {
  uint8_t req[256], out[256], home_pk[32], pk[32];
  hap_controller_t home = {.id = "home"}, guest = {.id = "guest"};
  size_t len;
  memset(home_pk, 0x11, 32);
  memset(pk, 0x22, 32);
  memcpy(home.pk, home_pk, 32);
  memcpy(guest.pk, pk, 32);
  hap_pairings_clear();

  // The first controller comes in over a transient session, and Home sends
  // /configure right after it on that session (22 Dec, sid 5: refusing that
  // made Home report "Unable to Add Accessory").
  hap_controller_t adder = {0}, late = {0};
  assert(hap_pairings_may_change(&adder));
  len = request(req, sizeof(req), 3, "home", home_pk);
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), &adder) == 3);
  assert(hap_pairings_may_change(&adder));
  // Repeating the add with the key from /pair-list grants nothing.
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), &late) == 3);
  assert(!late.id[0] && !hap_pairings_may_change(&late));
  assert(!hap_pairings_may_change(NULL) && hap_pairings_may_change(&home));

  // Home was recorded repeating these over transient sessions.
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), NULL) == 3);
  len = request(req, sizeof(req), 4, "unknown", NULL);
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), NULL) == 3);

  uint8_t before[HAP_BLOB_CAP], after[HAP_BLOB_CAP];
  uint32_t rev, rev2;
  const size_t size = hap_pairings_snapshot(before, sizeof(before), &rev);
  hap_controller_t wrong_key = {.id = "home"}, nobody = {0};
  hap_controller_t *who[] = {NULL, &nobody, &guest, &wrong_key};
  for (int i = 0; i < 4; i++) {
    len = request(req, sizeof(req), 4, "home", NULL);
    assert(hap_pairings_add_remove(req, len, out, sizeof(out), who[i]) == 6 &&
           out[3] == TLV_TYPE_ERROR && out[5] == TLV_ERROR_AUTHENTICATION);
    len = request(req, sizeof(req), 3, "guest", pk);
    assert(hap_pairings_add_remove(req, len, out, sizeof(out), who[i]) == 6 &&
           out[5] == TLV_ERROR_AUTHENTICATION);
    assert(!hap_pairings_may_change(who[i]));
  }
  assert(hap_pairings_snapshot(after, sizeof(after), &rev2) == size &&
         !memcmp(before, after, size) && rev == rev2);

  // The admin adds a member without admin rights, who cannot promote itself.
  len = request(req, sizeof(req), 3, "guest", pk);
  req[len - 1] = 0;
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), &home) == 3 &&
         hap_pairings_count() == 2 && !hap_pairings_may_change(&guest));
  req[len - 1] = 1;
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), &guest) == 6);
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), &home) == 3 &&
         hap_pairings_may_change(&guest));

  // A removed admin loses its rights on a session that is still open.
  len = request(req, sizeof(req), 4, "guest", NULL);
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), &home) == 3 &&
         !hap_pairings_may_change(&guest));
  len = request(req, sizeof(req), 4, "home", NULL);
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), &home) == 3 &&
         hap_pairings_count() == 0 && hap_pairings_may_change(NULL));

  // A table with no admin left must not lock everybody out.
  len = request(req, sizeof(req), 3, "guest", pk);
  req[len - 1] = 0;
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), NULL) == 3 &&
         hap_pairings_may_change(NULL));
}

int main(void) {
  strangers();
  // The table itself, without the rule about who may change it.
  hap_pairings_set_guard(false);
  uint8_t req[256], out[1536], pk[32];
  size_t n, len;
  memset(pk, 0xAB, sizeof(pk));
  hap_pairings_clear();
  n = hap_pairings_list(out, sizeof(out));
  assert(n == 3 && out[0] == TLV_TYPE_STATE && out[2] == 2);
  // add two, re-add one (update), remove one
  n = hap_pairings_add_remove(out, 0, out, sizeof(out), NULL);
  assert(n == 0); // no identifier
  len = request(req, sizeof(req), 3, "A1B2-controller", pk);
  n = hap_pairings_add_remove(req, len, out, sizeof(out), NULL);
  assert(n == 3 && out[2] == 2 && hap_pairings_count() == 1);
  len = request(req, sizeof(req), 3, "second", pk);
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), NULL) == 3);
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), NULL) == 3);
  assert(hap_pairings_count() == 2);
  n = hap_pairings_list(out, sizeof(out));
  // state + 2 x (id + pk + perm) + 1 separator
  assert(n == 3 + (2 + 15 + 34 + 3) + 2 + (2 + 6 + 34 + 3));
  size_t l;
  const uint8_t *v = tlv8_find(out, n, 0xFF, &l);
  assert(v && l == 0);
  len = request(req, sizeof(req), 4, "A1B2-controller", NULL);
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), NULL) == 3);
  assert(hap_pairings_count() == 1);
  // full table answers MaxPeers
  for (int i = 0; i < HAP_PAIRINGS_MAX + 2; i++) {
    char id[16];
    snprintf(id, sizeof(id), "c%d", i);
    len = request(req, sizeof(req), 3, id, pk);
    n = hap_pairings_add_remove(req, len, out, sizeof(out), NULL);
    assert(n == 3 || (n == 6 && out[3] == TLV_TYPE_ERROR &&
                      out[5] == TLV_ERROR_MAX_PEERS));
  }
  assert(hap_pairings_count() == HAP_PAIRINGS_MAX);
  assert(hap_pairings_list(out, sizeof(out)) > 0);
  uint8_t blob[HAP_BLOB_CAP], got[32], list[HAP_LIST_CAP];
  uint32_t rev;
  hap_pairings_clear();
  char id[65];
  memset(id, 'x', 64);
  id[64] = 0;
  for (int i = 0; i < 16; i++) {
    id[0] = 'A' + i;
    len = request(req, sizeof(req), 3, id, pk);
    assert(hap_pairings_add_remove(req, len, out, sizeof(out), NULL) == 3);
  }
  assert(hap_pairings_list(list, sizeof(list)) == sizeof(list) - 2);
  assert(hap_pairings_dirty());
  assert(hap_pairings_snapshot(blob, sizeof(blob), &rev) == sizeof(blob));
  hap_pairings_clear();
  assert(hap_pairings_restore(blob, sizeof(blob)));
  assert(!hap_pairings_dirty() && hap_pairings_count() == 16);
  assert(hap_pairings_lookup((uint8_t *)id, 64, got) && !memcmp(got, pk, 32));
  for (size_t i = 0; i < sizeof(blob); i++)
    assert(!hap_pairings_restore(blob, i));
  blob[2] = 99;
  assert(!hap_pairings_restore(blob, sizeof(blob)));
  blob[2] = 2;
  blob[7 + 98] = blob[7];
  assert(!hap_pairings_restore(blob, sizeof(blob)));
  assert(hap_pairings_count() == 16 && !hap_pairings_dirty());
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), NULL) == 3 &&
         !hap_pairings_dirty());
  pk[1]++;
  len = request(req, sizeof(req), 3, id, pk);
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), NULL) == 6 &&
         out[5] == TLV_ERROR_AUTHENTICATION);
  assert(!hap_pairings_dirty());
  len = request(req, sizeof(req), 4, id, NULL);
  req[len] = 1;
  assert(!hap_pairings_add_remove(req, len + 1, out, sizeof(out), NULL));
  assert(hap_pairings_snapshot(blob, sizeof(blob), &rev));
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), NULL) == 3);
  hap_pairings_saved(rev);
  assert(hap_pairings_dirty());
  n = hap_pairings_snapshot(blob, sizeof(blob), &rev);
  hap_pairings_saved(rev);
  assert(!hap_pairings_dirty() && hap_pairings_restore(blob, n));
  assert(hap_pairings_count() == 15 &&
         !hap_pairings_lookup((uint8_t *)id, 64, got));
  assert(hap_access_get().enabled && hap_access_get().level == 0);
  assert(hap_access_flags(hap_access_get()) == 4);
  assert(!hap_access_update(-1, -1) && !hap_pairings_dirty());
  assert(hap_access_update(-1, 1));
  assert(hap_access_flags(hap_access_get()) == 0x404);
  assert(!hap_access_update(1, 1));
  assert(hap_access_update(0, -1));
  assert(hap_access_flags(hap_access_get()) == 4 &&
         hap_access_get().level == 1);
  n = hap_pairings_snapshot(blob, sizeof(blob), &rev);
  assert(hap_access_update(1, 2) &&
         hap_access_flags(hap_access_get()) == 0x404);
  assert(!hap_access_update(0, 3) && hap_access_get().enabled);
  assert(hap_pairings_restore(blob, n));
  assert(!hap_access_get().enabled && hap_access_get().level == 1 &&
         !hap_pairings_dirty());
  blob[5] = 3;
  assert(!hap_pairings_restore(blob, n));
  assert(!hap_access_get().enabled && hap_access_get().level == 1);
  assert(hap_access_update(1, 0) && hap_access_flags(hap_access_get()) == 4);
  // An old in-flight save must not mark the reset as durable.
  assert(hap_access_update(0, 2));
  assert(hap_pairings_snapshot(blob, sizeof(blob), &rev));
  hap_pairings_clear();
  hap_pairings_saved(rev);
  assert(hap_pairings_dirty() && hap_pairings_count() == 0);
  assert(hap_access_get().enabled && hap_access_get().level == 0);
  n = hap_pairings_snapshot(blob, sizeof(blob), &rev);
  assert(n == 6);
  hap_pairings_saved(rev);
  assert(!hap_pairings_dirty() && hap_pairings_restore(blob, n));
  assert(!hap_pairings_count() && hap_access_flags(hap_access_get()) == 4);
  len = request(req, sizeof(req), 3, "second", pk);
  assert(hap_pairings_add_remove(req, len, out, sizeof(out), NULL) == 3);
  assert(hap_pairings_count() == 1 && hap_pairings_dirty());
  puts("HAP pairings passed");
  return 0;
}
