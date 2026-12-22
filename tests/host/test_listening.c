// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_envelope.h"
#include "audio_peq.h"
#include "listening.h"
#include "playback_gain.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static double response(float hz, int level) {
  listening_t tone = {0};
  double before = 0, after = 0;
  for (int i = 0; i < 24000; i++) {
    float frame[2] = {sinf(6.2831853f * hz * i / 48000), 0};
    float x = frame[0];
    listening_process(&tone, frame, 1, level, LISTEN_LOUDNESS);
    assert(frame[1] == 0);
    if (i > 12000) {
      before += x * x;
      after += frame[0] * frame[0];
    }
  }
  return 10 * log10(after / before);
}
int main(void) {
  assert(sizeof(render_sample_t) == 4 && sizeof(wire_sample_t) == 4);
  int previous = 0;
  for (int q = 0; q <= 32768; q++) {
    int level = listening_gain(q, LISTEN_FINE);
    assert(level >= previous && level <= q && listening_gain(q, 0) == q);
    previous = level;
  }
  assert(previous == 32768);
  assert(listening_pack(-32768) == INT32_MIN);
  assert(listening_pack(32768) == INT32_MAX);
  assert(listening_pack(NAN) == 0 && listening_pack(.5f) == 32768);
  assert(response(60, 32768) == 0 && response(12000, 16384) == 0);
  assert(playback_gain(0.35f) == 2298 && playback_gain(1.f / 16.f) == 128);
  assert(response(60, 2298) == 0 && response(12000, 2298) == 0);
  assert(response(60, 3000) == 0 && response(12000, 3000) == 0);
  double low = response(60, 128), mid = response(1000, 128),
         high = response(12000, 128);
  printf("Low-level compensation 60 Hz %.2f, 1 kHz %.2f, 12 kHz %.2f dB\n", low,
         mid, high);
  assert(low > 3 && low < 5 && mid < .7 && high > 1 && high < 3);
  double part = response(60, 1200);
  printf("35%% taper at 1200: 60 Hz %.2f dB\n", part);
  assert(part > .5 && part < low);
  assert(response(60, 1728) > 0 && response(60, 1728) < part);
  peq_runtime_t rt;
  peq_runtime_init(&rt);
  peq_design_t design = {.active = true, .gain = {.5f, .5f}};
  float pcm[706] = {0};
  peq_process(&rt, &design, pcm, 353);
  peq_runtime_reset(&rt); // Skip the warm-up.
  pcm[0] = 1;
  pcm[1] = -1;
  peq_process(&rt, NULL, pcm, 353);
  assert(pcm[0] == .5f && pcm[1] == -.5f);
  audio_envelope_t env;
  audio_envelope_init(&env, 48000, 1, 1);
  audio_envelope_fade_in(&env);
  audio_envelope_apply(&env, pcm, 353, 1024);
  pcm[0] = .5f;
  pcm[1] = -.5f;
  audio_envelope_apply(&env, pcm, 353, 1024);
  assert(listening_pack(pcm[0]) == 1024 && listening_pack(pcm[1]) == -1024);
  audio_envelope_cut(&env);
  memset(pcm, 1, sizeof(pcm));
  audio_envelope_apply(&env, pcm, 353, 1024);
  for (unsigned i = 0; i < 706; i++)
    assert(pcm[i] == 0);
  puts("32-bit listening path passed");
}
