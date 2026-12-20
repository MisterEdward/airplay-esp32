// SPDX-License-Identifier: GPL-3.0-or-later
#include "mrp_progress.h"
#include "rtsp_progress.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

int main(void) {
  rtsp_metadata_t m = {0};
  // Captured at two iPhone track transitions, before the first sample.
  rtsp_apply_progress(&m, 3982464885, 3982461457, 3990861877, 44100);
  assert(m.duration_secs == 190 && !m.position_secs);
  assert(m.position_fraction_ms == -77);
  rtsp_apply_progress(&m, 817075869, 817071063, 825287994, 44100);
  assert(m.duration_secs == 186 && !m.position_secs);
  assert(m.position_fraction_ms == -108);
  double position = m.position_secs + m.position_fraction_ms / 1000.0;
  mrp_progress_t clock = {0};
  mrp_progress_set(&clock, 1000000);
  assert(mrp_progress_position(clock, 1050000, position, 186) == 0);
  assert(fabs(mrp_progress_position(clock, 2000000, position, 186) - .892) <
         .00001);
  mrp_progress_pause(&clock, 2000000, true);
  assert(fabs(mrp_progress_position(clock, 4000000, position, 186) - .892) <
         .00001);
  // Cross wrap, then check the same position in extended timestamp units.
  uint64_t wrap = UINT64_C(1) << 32;
  rtsp_apply_progress(&m, wrap - 48000, 12000, 96000, 48000);
  assert(m.duration_secs == 3 && m.position_secs == 1 &&
         m.position_fraction_ms == 250);
  rtsp_apply_progress(&m, wrap - 48000, wrap + 12000, wrap + 96000, 48000);
  assert(m.duration_secs == 3 && m.position_secs == 1 &&
         m.position_fraction_ms == 250);
  rtsp_apply_progress(&m, 12000, wrap - 12000, 108000, 48000);
  assert(!m.position_secs && m.position_fraction_ms == -500);
  rtsp_apply_progress(&m, 12000, 12000, 108000, 48000);
  assert(!m.position_secs && !m.position_fraction_ms);
  rtsp_apply_progress(&m, 12000, 108500, 108000, 48000);
  assert(m.position_secs == 2 && !m.position_fraction_ms);
  puts("PASS: RTP pre-roll, pause, clock wrap and extended progress");
}
