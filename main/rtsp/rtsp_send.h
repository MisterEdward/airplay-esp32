// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Ceiling for a whole reply. Capture once: every header and payload shares
// it, including across encrypted blocks. Within it, a peer that is not the
// audio owner is given up after 2 s without progress.
int64_t rtsp_send_deadline(void);
int rtsp_send_until(int fd, const uint8_t *data, size_t len, int64_t deadline,
                    bool audio_owner);

// Volatile switch for the 2 s stall limit. Off leaves only the ceiling.
bool rtsp_send_short_limit(void);
void rtsp_send_set_short_limit(bool enabled);
