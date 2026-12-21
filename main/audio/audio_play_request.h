// SPDX-License-Identifier: GPL-3.0-or-later
// What the sender last asked for: play or stop. The render task finishes a
// pause some time after it was requested. If a resume lands while it is doing
// so, the pause must not have the last word, or the speaker stays silent
// until the next pause and play.
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Bit 0 is the wanted state, the rest counts requests.
typedef struct {
  uint32_t value;
} audio_play_request_t;

static inline uint32_t audio_play_request_get(audio_play_request_t *r) {
  return __atomic_load_n(&r->value, __ATOMIC_SEQ_CST);
}

// Control tasks, before they apply the state.
static inline void audio_play_request_set(audio_play_request_t *r, bool play) {
  uint32_t old = audio_play_request_get(r);
  while (!__atomic_compare_exchange_n(
      &r->value, &old, ((old | 1U) + 1U) | (play ? 1U : 0U), false,
      __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
  }
}

// Render task, after it paused: true while a request newer than *seen still
// has to be applied again, in *play.
static inline bool audio_play_request_changed(audio_play_request_t *r,
                                              uint32_t *seen, bool *play) {
  const uint32_t now = audio_play_request_get(r);
  if (now == *seen) {
    return false;
  }
  *seen = now;
  *play = now & 1U;
  return true;
}
