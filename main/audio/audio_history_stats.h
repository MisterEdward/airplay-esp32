// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdint.h>

// Outcomes accumulate for the life of the engine. The final four fields
// describe the latest buffered resume, including reads after the decision.
typedef struct {
  uint32_t armed;
  uint32_t miss_snapshot;
  uint32_t miss_window;
  uint32_t miss_epoch;
  uint32_t miss_disabled;
  uint32_t miss_discontinuity;
  const char *last;
  uint32_t past_frames;
  uint32_t available_frames;
  uint32_t served_frames;
} audio_history_stats_t;
