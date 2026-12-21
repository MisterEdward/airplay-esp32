// SPDX-License-Identifier: GPL-3.0-or-later
// Drive the real I2S loop one millisecond at a time, including Play or
// FLUSH inside a 6 ms pause. The normal 353-frame pulls span that edge.
#include <assert.h>
#include "fakes_output.h"
#include "audio_output.c"

enum { MS = 48, STOP = 180, PLAY = 300, END = 760, ONE = 1 << 23 };
enum scenario { TOGGLE, REVERSE, FLUSH, SEEK, PRIME, HANDOVER, IDLE_USB };
static enum scenario test;
static bool fast;
static int pulls, writes, paused, pause_at;
static int16_t output[END][2 * MS];
static int32_t level[END], step[END];
int64_t fake_now_us;

static esp_err_t i2s_channel_write(i2s_chan_handle_t handle, const void *data,
                                   size_t bytes, size_t *written,
                                   TickType_t wait) {
  (void)handle;
  (void)wait;
  assert(writes < END);
  assert(bytes == sizeof(output[0]) ||
         (test == IDLE_USB && writes == 0 && bytes == FRAME_SAMPLES * 4));
  memcpy(output[writes++], data, sizeof(output[0]));
  *written = bytes;
  return ESP_OK;
}

uint32_t audio_receiver_play_request(void) {
  return 0;
}
void audio_receiver_finish_pause(uint32_t seen) {
  (void)seen;
  assert(audio_envelope_is_silent(&s_env));
  paused++;
  pause_at = pulls;
}

static size_t pull(int16_t *p, size_t n, bool *media) {
  int b = pulls++;
  assert(b < END && n >= MS);
  level[b] = s_env.level_q23;
  step[b] = s_env.step_q23;
  if (b == END - 1)
    playback_running = false;
  *media = true;
  if (test == HANDOVER) {
    if (b == 160)
      audio_output_set_source_volume(AUDIO_SOURCE_AIRPLAY, 12288, false);
    if (b == STOP - 1)
      audio_output_select_source(AUDIO_SOURCE_EXTERNAL);
    if (b == 459)
      audio_output_select_source(AUDIO_SOURCE_AIRPLAY);
  } else if (test == IDLE_USB && b == 0) {
    audio_output_select_source(AUDIO_SOURCE_AIRPLAY);
    return 0;
  } else if (test == TOGGLE || test == REVERSE || test == FLUSH ||
             test == SEEK) {
    if (b == STOP - 1)
      audio_output_pause(); // next control poll
    if (test == TOGGLE) {
      if (b == 10 || b == STOP + 2)
        audio_output_set_ramp(!audio_output_get_ramp());
      if (b == PLAY)
        audio_output_resume();
      if (paused && b < PLAY)
        *media = false;
    }
    if (test == REVERSE && b == STOP + 3)
      audio_output_resume();
    if ((test == FLUSH && b == STOP + 3) || (test == SEEK && b == STOP + 48))
      audio_output_flush();
    if (test == SEEK && b == STOP + 49)
      audio_output_resume();
    if (test == SEEK && paused && b < STOP + 49)
      *media = false;
  }
  for (int i = 0; i < 2 * MS; ++i)
    p[i] = *media && !(test == PRIME && b < 60) ? 24000 : 0;
  return MS;
}

size_t audio_receiver_read_ex(int16_t *p, size_t n, bool *media) {
  return pull(p, n, media);
}

static size_t usb_pull(int16_t *p, size_t n, void *ctx) {
  (void)ctx;
  bool media;
  return pull(p, n, &media);
}

static void check_start(int start, int ms) {
  int32_t inc = ONE / (ms * MS);
  for (int b = 1; b <= ms; b++)
    assert(level[start + b] == inc * MS * b);
  assert(level[start + ms + 1] == ONE);
}

static void run(void) {
  pulls = writes = paused = pause_at = 0;
  s_stats = (audio_output_stats_t){0};
  audio_output_resume();
  audio_output_set_ramp(fast);
  audio_output_set_source_volume(AUDIO_SOURCE_AIRPLAY, 32768, true);
  audio_output_select_source(test == IDLE_USB ? AUDIO_SOURCE_EXTERNAL
                                              : AUDIO_SOURCE_AIRPLAY);
  audio_output_register_external_source(usb_pull, NULL);
  playback_running = true;
  playback_task(NULL);
  assert(writes == END && pulls == END);
  assert(!s_stats.source_starved);
  assert(s_stats.external_empty == (test == IDLE_USB));
  int in = fast ? 25 : 150;
  int out = fast ? 6 : 100;
  if (test == PRIME || test == IDLE_USB) {
    int start = test == PRIME ? 50 : 1;
    assert(level[start] == 0 && s_stats.fades_in == 1);
    check_start(start, in);
    return;
  }
  check_start(0, in);
  if (test == HANDOVER) {
    assert(s_stats.source_switches == 2);
    assert(step[STOP] == -(ONE / 4800) && step[460] == step[STOP]);
    check_start(STOP + 101, 150);
    check_start(561, 150);
    return;
  }
  assert(s_stats.fades_out == 1 && s_stats.fades_in == 2);
  if (test == TOGGLE) {
    // Each change lands during a ramp. Only the next edge may take it.
    out = fast ? 100 : 6;
    assert(paused == 1 && pause_at == STOP + out + 1);
    for (int b = STOP; b < pause_at; ++b)
      assert(step[b] == -(ONE / (out * MS)));
    assert(level[pause_at] == 0 && level[PLAY] == 0);
    check_start(PLAY, in);
    return;
  }
  int32_t down = ONE / (out * MS);
  assert(step[STOP] == -down);
  if (test == REVERSE) {
    int32_t low = ONE - down * 3 * MS;
    assert(!paused && !s_stats.flushes);
    assert(level[STOP + 3] == low);
    assert(level[STOP + 4] == low + MS * (ONE / (in * MS)));
    assert(output[STOP + 3][0] >= output[STOP + 2][2 * MS - 2]);
    assert(level[PLAY + in] == ONE);
    return;
  }
  int at = STOP + (test == FLUSH ? 3 : 48);
  assert(s_stats.flushes == 1 && paused == (test == SEEK && fast));
  assert(output[at - 1][2 * MS - 2] == 0);
  for (int i = 0; i < 2 * MS; ++i)
    assert(!output[at][i]);
  assert(level[at + 1] == 0);
  check_start(at + 1, in);
}

// Measure to the frame, including the inherited Q23 step truncation.
static void check_lengths(bool short_ramp) {
  audio_envelope_t env;
  audio_envelope_init(&env, 48000, 150, 100);
  audio_envelope_set_fade_times(&env, 48000, short_ramp ? 25 : 150,
                                short_ramp ? 6 : 100);
  assert(env.wait_limit_frames == 2400);
  int16_t pcm[2] = {0};
  audio_envelope_fade_in(&env);
  int up = 0, down = 0;
  while (env.state != ENVELOPE_OPEN && up < 8000) {
    audio_envelope_apply(&env, pcm, 1, 32768);
    ++up;
  }
  assert(up == (short_ramp ? 1201 : 7201));
  audio_envelope_fade_out(&env);
  while (!audio_envelope_is_silent(&env) && down < 5000) {
    audio_envelope_apply(&env, pcm, 1, 32768);
    ++down;
  }
  assert(down == (short_ramp ? 289 : 4802));
  printf("ramp=%d full travel at 48 kHz: in=%d out=%d frames\n", short_ramp, up,
         down);
}

int main(void) {
  assert(audio_output_get_cut() && audio_output_get_ramp());
  check_lengths(false);
  check_lengths(true);
  assert(audio_resample_init(48000, 48000, 2));
  for (test = TOGGLE; test <= IDLE_USB; test++) {
    // Both initial fades have ended by 160 ms. Compare the volume slew,
    // both active handovers and their entire PCM tails sample for sample.
    static int16_t handover[END - 160][2 * MS];
    fast = false;
    run();
    if (test == HANDOVER)
      memcpy(handover, output + 160, sizeof(handover));
    fast = true;
    run();
    if (test == HANDOVER)
      assert(!memcmp(handover, output + 160, sizeof(handover)));
  }
  audio_resample_destroy();
  puts("AirPlay ramps passed (toggle, reverse, flush, seek, priming, USB)");
  return 0;
}
