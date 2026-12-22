// SPDX-License-Identifier: GPL-3.0-or-later
// Requests that land while a pause is being finished are applied, in order.
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>

#include "audio_play_request.h"

#define ESP_LOGI(tag, ...) ((void)0)
static audio_play_request_t play_request;
static bool engine;
static int landing; // requests still to come, each during a step
static void land(void) {
  if (landing)
    audio_play_request_set(&play_request, landing-- & 1);
}
static void audio_receiver_pause(void) {
  engine = false;
  land();
}
static void apply_playing(bool playing) {
  engine = playing;
  land();
}
#include "finish.inc"

int main(void) {
  for (int n = 0; n < 6; n++) {
    engine = true;
    audio_play_request_set(&play_request, false);
    const uint32_t seen = audio_play_request_get(&play_request);
    landing = n;
    audio_receiver_finish_pause(seen);
    assert(landing == 0 && engine == (n > 0)); // the last one is a play
  }
  puts("a play during the end of a pause wins");
  return 0;
}
