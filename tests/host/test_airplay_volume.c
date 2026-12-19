// SPDX-License-Identifier: GPL-3.0-or-later
#include "playback_gain.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
  assert(airplay_playback_gain(-144) == 0);
  assert(airplay_playback_gain(-30) == 0);
  assert(airplay_playback_gain(NAN) == 0);
  assert(airplay_playback_gain(-29.999f) == 128);
  assert(airplay_playback_gain(-28.125f) == 128);
  assert(airplay_playback_gain(-28.12f) == 128);
  assert(airplay_playback_gain(0) == 17090);
  assert(airplay_playback_gain(1) == 17090);
  int previous = 0;
  for (int i = 1; i <= 3000; i++) {
    float db = (i - 3000) / 100.f;
    int gain = airplay_playback_gain(db);
    assert(gain >= previous && gain >= 128 && gain <= 17090);
    double old_position = sqrt(gain / 32768.);
    double t = fmax(0., (i / 3000. - .0625) / .9375);
    double expected = .0625 + (sqrt(17090. / 32768.) - .0625) * t;
    assert(fabs(old_position - expected) < .00013);
    previous = gain;
  }
  assert(usb_playback_gain(101) == 17090);
  for (int i = 0; i <= 100; i++) {
    int diff = usb_playback_gain(i) - airplay_playback_gain((i - 100) * .3f);
    assert(diff >= -1 && diff <= 1);
  }
  for (int n = 0; n <= 16; n++) {
    int q = airplay_playback_gain(-30.f + n * 1.875f);
    printf("iPhone %2d/16 -> original %.2f%% (q15=%d)\n", n,
           sqrt(q / 32768.) * 100, q);
  }
}
