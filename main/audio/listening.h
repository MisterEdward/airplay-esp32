// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <math.h>

enum { LISTEN_LOUDNESS = 1, LISTEN_FINE = 2 };
typedef struct {
  float low[2], mid[2], mix;
} listening_t;

static inline int32_t listening_gain(int32_t q, unsigned flags) {
  // A monotonic quadratic taper. Identical endpoints, no gain increase.
  if (!(flags & LISTEN_FINE))
    return q;
  return ((uint32_t)q * (32768U + q) + 32768) / 65536;
}

// Two complementary one-pole shelves at 130 Hz and 5 kHz for 48 kHz PCM.
// Max boost +4.6/+2.3 dB through the lowest volume step (Q15 128), taper to
// flat at Q15 2298: 35% of the shared sender bar (playback_gain(0.35)), or
// about 48% with Fine on. The boost follows how loud it plays, not the bar.
// Keep both channels on the same smoothing trajectory across UI changes.
static inline void listening_process(listening_t *state, float *pcm,
                                     size_t frames, int32_t q, unsigned flags) {
  float target =
      (flags & LISTEN_LOUDNESS) ? (2298.f - q) * (1.f / 2170.f) : 0.f;
  target = fminf(1.f, fmaxf(0.f, target));
  if (!target && !state->mix)
    return;
  for (size_t i = 0; i < frames; i++) {
    state->mix += (target - state->mix) * 0.0007f;
    // Also bound the compensation during a rapid upward volume step.
    float m = fminf(state->mix, (32768 - q) * (1.f / 30470.f));
    for (int c = 0; c < 2; c++) {
      float x = pcm[2 * i + c];
      state->low[c] += .0168735f * (x - state->low[c]);
      state->mid[c] += .4802974f * (x - state->mid[c]);
      pcm[2 * i + c] =
          x + m * (.7f * state->low[c] + .3f * (x - state->mid[c]));
    }
  }
  if (!target && state->mix < .000001f)
    *state = (listening_t){0};
}

static inline int32_t listening_pack(float x) {
  if (!isfinite(x))
    return 0;
  if (x >= 32768.f)
    return INT32_MAX;
  if (x <= -32768.f)
    return INT32_MIN;
  return (int32_t)(x * 65536.f);
}
