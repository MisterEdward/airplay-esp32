// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdint.h>
#include "rtsp_events.h"

// RTP clocks wrap every 2^32 samples. For a 32-bit report use the nearest
// signed offset. Some senders instead supply extended monotonic timestamps.
static inline int64_t rtsp_sample_delta(uint64_t stamp, uint64_t start) {
  if (stamp <= UINT32_MAX && start <= UINT32_MAX) {
    uint32_t delta = (uint32_t)stamp - (uint32_t)start;
    return delta <= INT32_MAX ? (int64_t)delta : delta - (INT64_C(1) << 32);
  }
  uint64_t diff = stamp >= start ? stamp - start : start - stamp;
  if (diff > INT64_MAX)
    return 0;
  return stamp >= start ? (int64_t)diff : -(int64_t)diff;
}

static inline void rtsp_apply_progress(rtsp_metadata_t *meta, uint64_t start,
                                       uint64_t current, uint64_t end,
                                       uint32_t rate) {
  int64_t length = rtsp_sample_delta(end, start);
  if (!rate || length <= 0 || length / rate > UINT32_MAX)
    return;
  int64_t samples = rtsp_sample_delta(current, start);
  if (samples > length)
    samples = length;
  meta->duration_secs = (uint32_t)(length / rate);
  // iOS can announce a new song just before it starts. Keep the lead in
  // milliseconds so the clock reaches zero at the correct instant.
  if (samples < 0) {
    meta->position_secs = 0;
    meta->position_fraction_ms =
        samples < -(int64_t)rate * 32 ? 0 : (int16_t)(samples * 1000 / rate);
  } else {
    meta->position_secs = (uint32_t)(samples / rate);
    meta->position_fraction_ms = (int16_t)((samples % rate) * 1000 / rate);
  }
}
