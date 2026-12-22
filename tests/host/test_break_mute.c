// SPDX-License-Identifier: GPL-3.0-or-later
// After a lost packet the decoder's next two frames are silenced; the sound
// must then come back on a ramp. Runs the code of audio_stream.c.
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { AUDIO_GAP_FADE_FRAMES = 128 };
typedef struct {
  int decoder;
  uint8_t aac_prime_left;
  bool aac_muted;
} audio_receiver_state_t;
static bool aac = true, fade = true;
static bool audio_decoder_is_aac(int d) {
  (void)d;
  return aac;
}
static bool audio_timeline_get_gap_fade(void) {
  return fade;
}
#include "mute.inc"

static int largest_step(void) {
  audio_receiver_state_t st = {.aac_prime_left = 2};
  int last = 0, step = 0;
  for (int f = 0; f < 5; f++) {
    int16_t pcm[2048];
    for (int i = 0; i < 2048; i++)
      pcm[i] = 20000;
    mute_after_break(&st, pcm, 1024, 2);
    for (int i = 0; i < 1024; i++) {
      assert(!aac || (f < 2 ? pcm[2 * i] == 0 : pcm[2 * i] > 0));
      assert(f != 3 || pcm[2 * i] == 20000);
      step = abs(pcm[2 * i] - last) > step ? abs(pcm[2 * i] - last) : step;
      last = pcm[2 * i];
    }
  }
  return step;
}

int main(void) {
  assert(largest_step() < 200);
  fade = false; // seek_mode?gapfade=0
  assert(largest_step() == 20000);
  aac = false; // nothing is silenced, so nothing may be ramped
  fade = true;
  assert(largest_step() == 20000);
  puts("sound returns on a ramp after a lost packet");
  return 0;
}
