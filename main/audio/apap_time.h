// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Both MDC and APAP address the same media timeline, often at different
// scales. Round once, then use the low 32 bits on the engine sample grid.
// Split whole seconds before multiplication to handle long and negative times.
static inline bool apap_sample(int64_t value, int64_t scale, uint32_t rate,
                               uint32_t *out) {
  if (!out || scale <= 0 || scale > INT32_MAX ||
      (rate != 44100 && rate != 48000))
    return false;
  int64_t rem = (value % scale) * rate;
  rem += rem < 0 ? -(scale / 2) : scale / 2;
  *out = (uint32_t)(value / scale) * rate + (uint32_t)(rem / scale);
  return true;
}
