// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "audio_apap.h"

#define APAP_ERR_AUTH (-6)

// Authenticate a complete record (length prefix already consumed). Media
// aliases scratch until the caller copies it into the decode queue.
int apap_open_record(const uint8_t *record, size_t len, const uint8_t key[32],
                     uint8_t *scratch, size_t capacity, apap_header_t *header,
                     const uint8_t **media, size_t *media_len);
