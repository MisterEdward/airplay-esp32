// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Capture once for a whole reply. Every header and payload shares this
// deadline, including across encrypted blocks.
int64_t rtsp_send_deadline(void);
int rtsp_send_until(int fd, const uint8_t *data, size_t len, int64_t deadline,
                    bool audio_owner);

// Volatile comparison with a longer grace period for slow senders.
bool rtsp_send_short_limit(void);
void rtsp_send_set_short_limit(bool enabled);
