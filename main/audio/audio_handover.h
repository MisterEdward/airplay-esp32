// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "audio_scheduler.h"
#include "ptp_clock.h"

typedef struct {
  uint32_t control;
  bool interrupted;
  uint32_t played, muted; // source frames during the unlocked interval
} audio_handover_t;

// Called only for an existing playing cursor (which may have started on a
// provisional offset). No extension of an expired window and no projection
// for a different anchor.
static inline ptp_playout_t
audio_handover_read(audio_handover_t *h, uint64_t timeline, bool continuing,
                    uint32_t frames, int64_t *offset) {
  ptp_playout_t state =
      ptp_clock_playout(timeline, continuing && !h->muted, offset);
  if (state == PTP_HOLDOVER || state == PTP_PROVISIONAL) {
    h->played += frames;
  } else if (state == PTP_UNAVAILABLE) {
    h->muted += frames;
  }
  return state;
}

// Use the same signed error as "acquire", before advancing the cursor.
// Within 100 us continue unchanged. Otherwise correct or reacquire.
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

// 5.8 ms at 44.1 kHz. Limit skipped or repeated music to 25 ms (about
// 12 minutes apart at 35 ppm), even if more PCM could be replayed.
#define AUDIO_HANDOVER_OVERLAP  256U
#define AUDIO_HANDOVER_LIMIT_NS 25000000LL

// Only called on the first fully locked render, after the 100 us test.
// Errors outside this narrow case still take the exact recovery path.
static inline bool
audio_handover_prepare(const audio_handover_t *h, uint32_t control,
                       audio_scheduler_t *s, audio_timeline_t *ring,
                       const audio_clock_map_t *map, int64_t now, int16_t *old,
                       int16_t *scratch, int *residual_us) {
  const uint32_t epoch = s->epoch;
  uint32_t target;
  int64_t due;
  if (!h->played || h->muted || h->interrupted || h->control != control ||
      s->state != AUDIO_SCHED_PLAYING || s->reacquire_requested ||
      s->drift_step_fade_out || s->drift_step_hold || s->drift_step_fade_in ||
      !audio_clock_map_rtp_to_network(map, s->cursor_rtp, &due) ||
      now - due > AUDIO_HANDOVER_LIMIT_NS ||
      now - due < -AUDIO_HANDOVER_LIMIT_NS ||
      !audio_clock_map_network_to_rtp(map, now, &target) ||
      !audio_clock_map_rtp_to_network(map, target, &due) ||
      !audio_timeline_prepare_overlap(ring, epoch, s->cursor_rtp, target,
                                      s->preroll_samples, old, scratch,
                                      AUDIO_HANDOVER_OVERLAP) ||
      s->epoch != epoch || s->state != AUDIO_SCHED_PLAYING ||
      s->reacquire_requested)
    return false;
  audio_scheduler_realign(s, target);
  *residual_us = (int)((now - due) / 1000);
  return true;
}
