// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "audio_clock_map.h"
#include "ptp_clock.h"

typedef struct {
  uint32_t played, muted; // source frames during the unlocked interval
} audio_handover_t;

// Called only for an existing playing cursor. No new acquisition, no
// extension of an expired window and no projection for a different anchor.
static inline ptp_playout_t
audio_handover_read(audio_handover_t *h, uint64_t timeline, bool continuing,
                    uint32_t frames, int64_t *offset) {
  ptp_playout_t state =
      ptp_clock_playout(timeline, continuing && !h->muted, offset);
  if (state == PTP_HOLDOVER) {
    h->played += frames;
  } else if (state == PTP_UNAVAILABLE) {
    h->muted += frames;
  }
  return state;
}

// Use the same signed error as "acquire", before advancing the cursor.
// Keep playing only within 100 us of the fully locked schedule. Otherwise
// spend one render on the existing exact re-acquisition path.
static inline bool audio_handover_reacquire(const audio_handover_t *h,
                                            const audio_clock_map_t *map,
                                            uint32_t cursor, int64_t network_ns,
                                            int64_t *error_us) {
  int64_t due;
  if (!audio_clock_map_rtp_to_network(map, cursor, &due)) {
    *error_us = 0;
    return true;
  }
  int64_t delta = network_ns - due;
  *error_us = delta / 1000;
  return h->muted || delta < -100000 || delta > 100000;
}
