// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * HomeKit controller pairings added by the Home app (/pair-add,
 * /pair-remove, /pair-list).  RAM only for now: Home adds the speaker over a
 * transient pair-setup, then registers its controllers here.  The request
 * and reply bodies are TLV8; both functions return the reply length, 0 on a
 * malformed request or a full table.
 */
#define HAP_PAIRINGS_MAX   16
#define HAP_PAIRING_ID_MAX 64

size_t hap_pairings_add_remove(const uint8_t *req, size_t req_len, uint8_t *out,
                               size_t cap);
size_t hap_pairings_list(uint8_t *out, size_t cap);
size_t hap_pairings_count(void);
void hap_pairings_clear(void);
