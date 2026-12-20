// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Music reports position on seeks and transitions, not every second.
// A later subscriber needs the time played since that report. Title and
// artwork updates must not reset it, and pauses do not count.
typedef struct {
  int64_t anchor_us, paused_us;
} mrp_progress_t;

static inline void mrp_progress_set(mrp_progress_t *p, int64_t now) {
  p->anchor_us = now;
  if (p->paused_us)
    p->paused_us = now;
}

static inline void mrp_progress_pause(mrp_progress_t *p, int64_t now,
                                      bool pause) {
  if (pause && !p->paused_us) {
    p->paused_us = now;
  } else if (!pause && p->paused_us) {
    if (p->anchor_us)
      p->anchor_us += now - p->paused_us;
    p->paused_us = 0;
  }
}

static inline double mrp_progress_position(mrp_progress_t p, int64_t now,
                                           double seconds,
                                           uint32_t duration) {
  int64_t until = p.paused_us ? p.paused_us : now;
  double value = seconds;
  if (p.anchor_us && until > p.anchor_us)
    value += (until - p.anchor_us) / 1000000.0;
  if (value < 0)
    return 0;
  return duration && value > duration ? duration : value;
}
