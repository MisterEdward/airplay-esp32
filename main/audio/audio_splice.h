// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "audio_engine_v2.h"

// Decoder worker only. The first half of the existing scratch is for AAC
// decode, the second holds a grid prefix and at most one unconfirmed packet.
#define AUDIO_SPLICE_SCRATCH (2U * AUDIO_TIMELINE_FRAME_SAMPLES)

typedef struct {
  uint32_t epoch;
  uint32_t first; // Next grid block to publish.
  uint32_t held;  // Stereo frames starting at first.
  uint32_t cut;
  bool pending;
  bool enabled;
} audio_splice_t;

// Input is one full stereo AAC packet. step is a deferred flushFromTS
// strictly inside it (relative frames), or zero. No timeline data is edited.
bool audio_splice_push(audio_splice_t *s, audio_engine_v2_t *engine,
                       uint32_t rtp, const int16_t *pcm, int16_t *scratch,
                       uint32_t step, uint32_t timeout_ms);
