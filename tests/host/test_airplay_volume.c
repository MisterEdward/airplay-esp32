// SPDX-License-Identifier: GPL-3.0-or-later
#include "airplay_volume.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
  const char *phone = "iPhone13,1";
  assert(airplay_playback_gain(-144, phone) == 0);
  assert(airplay_playback_gain(-30, phone) == 0);
  assert(airplay_playback_gain(NAN, phone) == 0);
  assert(airplay_playback_gain(-29.999f, phone) == 128);
  assert(airplay_playback_gain(-28.125f, phone) == 128);
  assert(airplay_playback_gain(-28.12f, phone) == 128);
  assert(airplay_playback_gain(0, phone) == 17090);
  assert(airplay_playback_gain(1, phone) == 17090);
  int previous = 0;
  for (int i = 1; i <= 3000; i++) {
    float db = (i - 3000) / 100.f;
    int gain = airplay_playback_gain(db, phone);
    assert(gain >= previous && gain >= 128 && gain <= 17090);
    double old_position = sqrt(gain / 32768.);
    double t = fmax(0., (i / 3000. - .0625) / .9375);
    double expected = .0625 + (sqrt(17090. / 32768.) - .0625) * t;
    assert(fabs(old_position - expected) < .00013);
    previous = gain;
    float x = (db + 30.f) / 30.f;
    int original = (int)(x * x * 32768.f);
    assert(airplay_playback_gain(db, NULL) == original);
    assert(airplay_playback_gain(db, "MacBookPro18,3") == original);
    assert(airplay_playback_gain(db, "Windows") == original);
  }
  for (int n = 0; n <= 16; n++) {
    int q = airplay_playback_gain(-30.f + n * 1.875f, phone);
    printf("iPhone %2d/16 -> original %.2f%% (q15=%d)\n", n,
           sqrt(q / 32768.) * 100, q);
  }
}
