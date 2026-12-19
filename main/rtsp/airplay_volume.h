// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <math.h>
#include <stdint.h>
#include <string.h>

// The AirPlay value is a slider coordinate. Store and echo it unchanged.
// Map only at the output boundary, including when restoring a saved volume.
static inline int32_t airplay_playback_gain(float db, const char *model) {
  if (!isfinite(db) || db <= -30.0f)
    return 0;

  float position = db >= 0.0f ? 1.0f : (db + 30.0f) / 30.0f;
#ifdef CONFIG_FABLE_HIFI
  if (model && strncmp(model, "iPhone", 6) == 0) {
    // Measured on this speaker with Fine volume off. Use the logged Q15
    // endpoints (128 and 17090), since the log rounds dB to two decimals.
    // Interpolate on the original slider BEFORE its perceptual taper.
    const float minimum = 0.0625f;
    const float maximum = 0.72218101f;
    // A hardware step is 1/16. All nonzero touch positions below it
    // share the minimum. The other fifteen intervals are equally spaced.
    const float first = 1.f / 16.f;
    float t = position <= first ? 0.f : (position - first) / (1.f - first);
    position = minimum + t * (maximum - minimum);
    return (int32_t)(position * position * 32768.0f + 0.5f);
  }
#else
  (void)model;
#endif
  return (int32_t)(position * position * 32768.0f);
}
