// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Evaluate once per second so the trims/s field keeps its original meaning.
typedef struct {
  int64_t last_us;
  int64_t detail_until_us;
  uint32_t steps;
} audio_playout_log_t;

static inline bool audio_playout_log_due(audio_playout_log_t *log,
                                         int64_t now_us, uint32_t raw_abs_us,
                                         uint32_t trims, uint32_t steps,
                                         bool holes) {
  if (!log->last_us || holes || steps != log->steps)
    log->detail_until_us = now_us + 30000000LL;
  log->steps = steps;
  if (now_us > log->detail_until_us && !trims && raw_abs_us < 1000 &&
      now_us - log->last_us < 10000000LL)
    return false;
  log->last_us = now_us;
  return true;
}
