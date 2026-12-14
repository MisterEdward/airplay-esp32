// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_envelope.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

enum { RATE = 48000, BLOCK = 384, UNITY = 32768 };

static void test_start(void) {
  audio_envelope_t env;
  audio_envelope_init(&env, RATE, 150, 100);
  int16_t pcm[BLOCK * 2] = {0};
  // Priming must leave the entire ramp available.
  for (int i = 0; i < 5; ++i) {
    assert(!audio_envelope_start_media(&env, pcm, BLOCK, true));
    assert(!audio_envelope_apply(&env, pcm, BLOCK, UNITY));
    assert(audio_envelope_is_silent(&env) && env.level_q23 == 0);
  }
  // Even a single LSB at the end of either channel starts the whole block.
  for (int ch = 0; ch < 2; ++ch) {
    pcm[2 * (BLOCK - 1) + ch] = ch ? -1 : 1;
    assert(audio_envelope_start_media(&env, pcm, BLOCK, true));
    audio_envelope_apply(&env, pcm, BLOCK, 0);
    assert(env.level_q23 == BLOCK * env.step_q23);
    audio_envelope_cut(&env);
  }
  // Legacy mode starts on zeros. Neither mode restarts an ongoing ramp.
  assert(audio_envelope_start_media(&env, pcm, BLOCK, false));
  audio_envelope_apply(&env, pcm, BLOCK, UNITY);
  assert(!audio_envelope_start_media(&env, pcm, BLOCK, true));
  audio_envelope_fade_out(&env);
  int32_t level = env.level_q23;
  assert(audio_envelope_start_media(&env, pcm, BLOCK, true));
  assert(env.level_q23 == level && env.step_q23 > 0);
  for (int i = 0; i < 20; ++i)
    audio_envelope_apply(&env, pcm, BLOCK, UNITY);
  assert(audio_envelope_state(&env) == ENVELOPE_OPEN);
  assert(!audio_envelope_start_media(&env, pcm, BLOCK, true));
  assert(audio_envelope_state(&env) == ENVELOPE_OPEN);
}

static void test_wait_limit(void) {
  audio_envelope_t env;
  audio_envelope_init(&env, RATE, 150, 100);
  int16_t pcm[BLOCK * 2] = {0};
  // Two consecutive flushes, each after 48 ms of silent media. Neither
  // partial wait can count towards the next position.
  for (int epoch = 0; epoch < 3; ++epoch) {
    for (int i = 0; i < 6; ++i) {
      assert(!audio_envelope_start_media(&env, pcm, BLOCK, true));
      assert(!audio_envelope_apply(&env, pcm, BLOCK, UNITY));
    }
    if (epoch < 2)
      audio_envelope_cut(&env);
  }
  // At frame 2400 the remaining 288 frames of this block advance the ramp.
  assert(audio_envelope_start_media(&env, pcm, BLOCK, true));
  assert(!audio_envelope_apply(&env, pcm, BLOCK, UNITY));
  assert(env.level_q23 == (7 * BLOCK - 2400) * env.step_q23);
  audio_envelope_cut(&env);
  for (int i = 0; i < 6; ++i)
    assert(!audio_envelope_start_media(&env, pcm, BLOCK, true));
  audio_envelope_fade_out(&env); // Pause while still waiting.
  for (int i = 0; i < 6; ++i)
    assert(!audio_envelope_start_media(&env, pcm, BLOCK, true));
  assert(audio_envelope_start_media(&env, pcm, 96, true));
  audio_envelope_apply(&env, pcm, 96, UNITY);
  assert(env.level_q23 == 0);
  audio_envelope_apply(&env, pcm, 1, UNITY);
  assert(env.level_q23 == env.step_q23);
}

// An 80 Hz tone starting at its peak after an all-zero prefix. Measure the
// discontinuity at onset, not the normal slope of the sine later in the ramp.
static int onset(int zeros, bool wait_for_pcm) {
  audio_envelope_t env;
  audio_envelope_init(&env, RATE, 150, 100);
  int starts = 0;
  for (int pos = 0; pos <= zeros; pos += BLOCK) {
    int16_t pcm[BLOCK * 2] = {0};
    for (int i = 0; i < BLOCK; ++i) {
      int t = pos + i - zeros;
      if (t >= 0)
        pcm[2 * i] = pcm[2 * i + 1] =
            (int16_t)lround(26000 * cos(2 * acos(-1) * 80 * t / RATE));
    }
    starts += audio_envelope_start_media(&env, pcm, BLOCK, wait_for_pcm);
    audio_envelope_apply(&env, pcm, BLOCK, UNITY);
    if (pos + BLOCK > zeros) {
      assert(starts == 1);
      return abs(pcm[2 * (zeros - pos)]);
    }
  }
  abort();
}

int main(void) {
  test_start();
  test_wait_limit();
  int worst[2] = {0};
  for (int n = 38 * 48; n <= 46 * 48; ++n) {
    for (int mode = 0; mode <= 1; ++mode) {
      int jump = onset(n, mode);
      if (jump > worst[mode])
        worst[mode] = jump;
    }
  }
  assert(worst[0] == 5838 && worst[1] == 213);
  assert(onset(43 * 48, true) == 30);
  assert(onset(5 * BLOCK, true) == 0);
  assert(onset(259 * 48, false) == 26000 && onset(259 * 48, true) == 26000);
  printf("fade onset (legacy / first PCM): 43 ms %d / %d, "
         "max over 38-46 ms %d / %d, 259 ms %d / %d\n",
         onset(43 * 48, false), onset(43 * 48, true), worst[0], worst[1],
         onset(259 * 48, false), onset(259 * 48, true));
}
