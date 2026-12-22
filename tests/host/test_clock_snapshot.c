// SPDX-License-Identifier: GPL-3.0-or-later
// A seek clears the clock map while a block is being rendered. The render must
// finish with the map it started with: a sample rate of 0 is a divisor there.
#include <assert.h>
#include <stdio.h>

#include "fakes_timeline.h"
#include "audio_timeline.c"
#include "audio_scheduler.h"

static bool clear_now;
static size_t hooked_render(audio_scheduler_t *s, audio_timeline_t *t,
                            const audio_clock_map_t *map, int64_t now,
                            int16_t *out, size_t samples, uint8_t channels,
                            size_t *concealed);
#define audio_scheduler_render hooked_render
#define TAG                    ENGINE_TAG // audio_timeline.c has its own
#include "../../main/audio/audio_engine_v2.c"
#undef audio_scheduler_render
#undef TAG

enum { READ = 352, RATE = 44100 };
int64_t fake_now_us = 1000000;
static audio_engine_v2_t e;

void audio_trace_start_stall(const audio_engine_v2_t *engine, int64_t now_us,
                             size_t blocks) {
  (void)engine;
  (void)now_us;
  (void)blocks;
}

static size_t hooked_render(audio_scheduler_t *s, audio_timeline_t *t,
                            const audio_clock_map_t *map, int64_t now,
                            int16_t *out, size_t samples, uint8_t channels,
                            size_t *concealed) {
  if (clear_now)
    reset_clock_map(&e); // the RTSP task, right now
  assert(map->valid && map->sample_rate == RATE);
  return audio_scheduler_render(s, t, map, now, out, samples, channels,
                                concealed);
}

int main(void) {
  const audio_format_t format = {.sample_rate = RATE, .channels = 2};
  const int64_t base_ns = 225493998506898LL;
  assert(audio_engine_v2_init(&e, &format, 1024, 192) == ESP_OK);
  const uint32_t id = audio_engine_v2_begin_epoch(&e, fake_now_us);
  assert(audio_engine_v2_set_anchor(&e, 5000, (uint64_t)base_ns, 0));
  audio_engine_v2_set_playing(&e, true);
  int16_t pcm[2048], out[2 * READ];
  for (int i = 0; i < 2048; i++)
    pcm[i] = 1000;
  for (uint32_t i = 0; i < 40; i++)
    assert(audio_engine_v2_push_pcm_wait(&e, id, 5000 + i * 1024, pcm, 1024, 2,
                                         0));
  int64_t frame = 0;
  for (; frame < 20 * READ; frame += READ) {
    fake_now_us = 1000000 + frame * 1000000 / RATE;
    assert(audio_engine_v2_render(&e, base_ns + frame * 1000000000 / RATE,
                                  "ptp", out, READ) == READ);
  }
  assert(e.scheduler.state == AUDIO_SCHED_PLAYING);
  clear_now = true;
  assert(audio_engine_v2_render(&e, base_ns + frame * 1000000000 / RATE, "ptp",
                                out, READ) == READ);
  assert(e.scheduler.state == AUDIO_SCHED_PLAYING && out[2 * READ - 1] == 1000);
  assert(!audio_engine_v2_clock_map(&e).valid);
  printf("clock map cleared mid-render: the block is unharmed\n");
  return 0;
}
