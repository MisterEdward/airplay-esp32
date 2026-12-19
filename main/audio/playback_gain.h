// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <math.h>
#include <stdint.h>

#ifdef CONFIG_FABLE_HIFI
// Interpolate between measured slider positions before the perceptual taper.
// Keep the first hardware step and all smaller nonzero positions at Q15 128.
// The upper endpoint is sqrt(17090 / 32768), measured with Fine volume off.
static inline int32_t playback_gain(float position) {
  if (!isfinite(position) || position <= 0.f)
    return 0;
  if (position >= 1.f)
    return 17090;
  const float first = 1.f / 16.f;
  float t = position <= first ? 0.f : (position - first) / (1.f - first);
  float level = first + t * (0.72218101f - first);
  return (int32_t)(level * level * 32768.f + .5f);
}
#endif

// Store and echo the raw AirPlay command, including across reconnects.
static inline int32_t airplay_playback_gain(float db) {
  if (!isfinite(db) || db <= -30.f)
    return 0;
  float position = db >= 0.f ? 1.f : (db + 30.f) / 30.f;
#ifdef CONFIG_FABLE_HIFI
  return playback_gain(position);
#else
  return (int32_t)(position * 32768.f * position);
#endif
}

// The UAC driver reports -50..0 dB as 0..100.
static inline int32_t usb_playback_gain(uint32_t percent) {
  if (percent > 100)
    percent = 100;
#ifdef CONFIG_FABLE_HIFI
  return playback_gain((float)percent / 100.f);
#else
  float db = ((float)percent - 100.f) / 2.f;
  return percent ? (int32_t)(powf(10.f, db / 20.f) * 32768.f) : 0;
#endif
}
