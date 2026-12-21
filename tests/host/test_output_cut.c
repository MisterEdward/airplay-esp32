// SPDX-License-Identifier: GPL-3.0-or-later
// Force the two observed flush interleavings without a DAC or wall clock.
#include <assert.h>
#include <math.h>
#include "fakes_output.h"
#include "audio_scheduler.h"
#include "audio_resample.h"
#include "audio_envelope.h"
#include "audio_peq.h"

static unsigned resets, eq_resets, cuts;
#define audio_resample_reset() (resets++, audio_resample_reset())
#define peq_runtime_reset(p)   (eq_resets++, peq_runtime_reset(p))
#define audio_envelope_cut(p)  (cuts++, audio_envelope_cut(p))
#include "audio_output.c"

enum { Q = 353, RATE = 44100, AT = 110, TOTAL = AT + 103, BASE = 100000 };
typedef enum {
  NORMAL,
  EMPTY_AFTER_POLL,
  RETAGGED,
  REVOKED,
  PAUSE,
  INTERRUPTED,
  ONE_WAIT,
  ONE_MEDIA,
  HOLE,
  SWITCH,
  HANDOVER,
  TOGGLE,
  HISTORY
} scenario_t;
static scenario_t scenario;
static int pulls, writes, pauses, first_replay;
static uint32_t paused_at;
static audio_scheduler_t sched;
static audio_clock_map_t clock_map;
static audio_timeline_t ring;
static int16_t storage[2 * AUDIO_HISTORY_FRAMES];
int64_t fake_now_us;

typedef struct {
  int16_t pcm[TOTAL][2 * 400];
  size_t frames[TOTAL];
} recording_t;
static recording_t before, after;
static recording_t *recording;

static esp_err_t i2s_channel_write(i2s_chan_handle_t handle, const void *data,
                                   size_t bytes, size_t *written,
                                   TickType_t wait) {
  (void)handle;
  (void)wait;
  assert(writes < TOTAL && bytes <= sizeof(recording->pcm[0]));
  if (scenario == NORMAL && writes == AT - 2)
    audio_output_flush(); // seen at the next control poll
  memcpy(recording->pcm[writes], data, bytes);
  recording->frames[writes++] = bytes / 4;
  if (writes == TOTAL - 1)
    playback_running = false; // the loop drains its last held block on exit
  *written = bytes;
  return ESP_OK;
}

uint32_t audio_receiver_play_request(void) {
  return 0;
}
void audio_receiver_finish_pause(uint32_t seen) {
  (void)seen;
  pauses++;
  if (scenario == HISTORY) {
    assert(sched.state == AUDIO_SCHED_PLAYING);
    paused_at = sched.cursor_rtp;
    assert(paused_at == ring.history.end_rtp);
    audio_scheduler_set_paused(&sched, true);
  }
}

static int16_t tone(int frame) {
  return (int16_t)lround(26000 * cos(2 * acos(-1) * 80 * frame / RATE));
}

static void prepare_history(void) {
  assert(audio_timeline_init(&ring, 192, 1024) == ESP_OK);
  audio_timeline_set_history(&ring, storage);
  for (unsigned j = 0; j < 100; j++) {
    audio_timeline_reservation_t slot;
    int16_t *p;
    assert(audio_timeline_reserve(&ring, 1, BASE + j * 1024, &slot, &p));
    for (unsigned i = 0; i < 1024; i++)
      p[2 * i] = p[2 * i + 1] = tone(j * 1024 + i);
    assert(audio_timeline_commit(&ring, &slot));
  }
  audio_scheduler_init(&sched, RATE * 180 / 1000, 1000000);
  audio_scheduler_begin_epoch(&sched, 1, fake_now_us);
  assert(audio_clock_map_set(&clock_map, RATE, BASE, 1000000000LL, 0));
}

// Keep the sender's anchor fixed across modes. The original 100 ms pause
// puts the cursor 33,516 frames ahead of it. The shorter pause retires
// fewer frames, but both must resume at the same sample.
#define RESUME_RTP (BASE + AT * Q - 33516)
static size_t history_pull(int b, int16_t *p, bool *media) {
  int64_t ns = 1000000000LL + (int64_t)b * Q * 1000000000LL / RATE;
  fake_now_us = ns / 1000;
  if (first_replay && b == first_replay + 1) {
    int frames = audio_output_get_ramp() ? 1200 : 7200;
    assert(s_env.step_q23 == (1 << 23) / frames);
  }
  if (b == AT + 4) {
    assert(pauses == 1 && sched.state == AUDIO_SCHED_PAUSED);
    assert(sched.cursor_rtp == paused_at);
    assert(
        audio_timeline_resume_history(&ring, 1, paused_at, RESUME_RTP, true));
    assert(audio_clock_map_set(&clock_map, RATE, RESUME_RTP, ns - 94000000, 0));
    audio_scheduler_set_paused(&sched, false);
    audio_output_resume();
  }
  size_t concealed = 0;
  assert(audio_scheduler_render(&sched, &ring, &clock_map, ns, p, Q, 2,
                                &concealed) == Q);
  assert(!concealed);
  *media = sched.state == AUDIO_SCHED_PLAYING;
  if (*media && b >= AT + 4 && !first_replay) {
    first_replay = b;
    assert(ring.history.stats.served_frames == Q);
    assert(sched.cursor_rtp == RESUME_RTP + 4145 + Q);
  }
  return Q;
}

static size_t usb_pull(int16_t *p, size_t n, void *ctx) {
  (void)ctx;
  for (size_t i = 0; i < n; ++i)
    p[2 * i] = p[2 * i + 1] = tone(writes * (int)n + (int)i);
  return n;
}

size_t audio_receiver_read_ex(int16_t *p, size_t n, bool *media) {
  int b = pulls++;
  assert(n >= Q);
  if ((scenario == PAUSE || scenario == HISTORY) && b == AT - 14)
    audio_output_pause();
  if (scenario == HISTORY)
    return history_pull(b, p, media);
  if (scenario == INTERRUPTED && b == AT - 7)
    audio_output_pause();
  if ((scenario == SWITCH && b == AT - 1) ||
      (scenario == HANDOVER && b == AT - 14))
    audio_output_select_source(AUDIO_SOURCE_EXTERNAL);
  if (scenario == TOGGLE && b == AT && recording == &after)
    audio_output_set_cut(true);
  if (b == AT && (scenario == EMPTY_AFTER_POLL || scenario == RETAGGED ||
                  scenario == REVOKED || scenario == INTERRUPTED))
    audio_output_flush();
  if (scenario == SWITCH && b >= AT)
    return 0;
  *media = scenario == HANDOVER || b < AT || (scenario == REVOKED && b == AT);
  if (scenario == ONE_WAIT)
    *media = b != AT;
  if (scenario == ONE_MEDIA)
    *media = b == AT - 1 || b > AT;
  if (scenario == HOLE)
    *media = true; // silence inside a scheduled media block, not a cut
  for (int i = 0; i < Q; i++) {
    bool signal = *media || (scenario == RETAGGED && b == AT);
    if (scenario == HOLE && b == AT && i >= 80 && i < 96)
      signal = false;
    p[2 * i] = p[2 * i + 1] = signal ? tone((b - AT) * Q + i) : 0;
  }
  return Q;
}

static int peak(const recording_t *r, int block) {
  int v = 0;
  for (size_t i = 0; i < 2 * r->frames[block]; i++)
    if (abs(r->pcm[block][i]) > v)
      v = abs(r->pcm[block][i]);
  return v;
}

static void run(bool cut) {
  recording = cut ? &after : &before;
  memset(recording, 0, sizeof(*recording));
  s_stats = (audio_output_stats_t){0};
  pulls = writes = pauses = first_replay = 0;
  resets = eq_resets = cuts = 0;
  fake_now_us = 1000000;
  audio_output_select_source(AUDIO_SOURCE_AIRPLAY);
  audio_output_register_external_source(scenario == HANDOVER ? usb_pull : NULL,
                                        NULL);
  audio_output_resume();
  audio_output_set_cut(cut && scenario != TOGGLE);
  audio_output_set_source_volume(AUDIO_SOURCE_AIRPLAY, 5445, true);
  assert(audio_resample_init(RATE, 48000, 2));
  if (scenario == HISTORY)
    prepare_history();
  playback_running = true;
  playback_task(NULL);
  audio_resample_destroy();
  assert(writes == TOTAL);
  if (scenario <= REVOKED || scenario == INTERRUPTED) {
    assert(s_stats.flushes == 1);
    if (cut)
      assert(resets == 1 && eq_resets == 1 && cuts == 1);
  }
  if (scenario == SWITCH || scenario == HANDOVER)
    assert(s_stats.source_switches == 1 &&
           s_stats.active_source == AUDIO_SOURCE_EXTERNAL);
  if (scenario == PAUSE || scenario == HISTORY)
    assert(pauses == 1 && s_stats.fades_out == 1);
  if (scenario == HISTORY) {
    assert(first_replay == AT + 4 && peak(recording, first_replay) > 0);
    assert(s_stats.fades_in == 2 && !s_stats.flushes && !sched.drift_steps);
    bool fast = audio_output_get_ramp();
    assert(paused_at == BASE + (AT - (fast ? 12 : 0)) * Q);
    assert(ring.history.stats.served_frames == paused_at - RESUME_RTP - 4145);
    printf("history cut=%d ramp=%d: snapshot=%u served=%u first=%d peak=%d "
           "fade-ins=%u\n",
           cut, fast, (unsigned)paused_at,
           (unsigned)ring.history.stats.served_frames, first_replay,
           peak(recording, first_replay), (unsigned)s_stats.fades_in);
    audio_timeline_deinit(&ring);
  }
}

int main(void) {
  assert(audio_output_get_cut());
  assert(audio_output_get_ramp());
  // The cut comparisons below use the long ramps; HISTORY repeats with short.
  audio_output_set_ramp(false);
  // Warm + air at 48 kHz, identical to the speaker preset.
  peq_config_t config;
  peq_config_default(&config);
  config.enabled = true;
  config.ch[0] = (peq_channel_t){.count = 5,
                                 .band = {{PEQ_PK, 102.4, -1.63, 6},
                                          {PEQ_PK, 188.7, -7.22, 5.75},
                                          {PEQ_PK, 233.4, -5.47, 6},
                                          {PEQ_PK, 266.3, -5.19, 6},
                                          {PEQ_HS, 6000, 3, 0.71}}};
  config.ch[1] = (peq_channel_t){.count = 5,
                                 .band = {{PEQ_PK, 96.3, -5.83, 6},
                                          {PEQ_PK, 111, -6.6, 4.74},
                                          {PEQ_PK, 182.1, -6.54, 6},
                                          {PEQ_PK, 240.1, -5.52, 6},
                                          {PEQ_HS, 6000, 3, 0.71}}};
  peq_design_t design;
  peq_design(&config, 48000, &design);
  assert(design.active);
  audio_output_set_peq(&design);
  for (scenario = NORMAL; scenario <= HISTORY; scenario++) {
    run(false);
    run(true);
    assert(!memcmp(before.frames, after.frames, sizeof(before.frames)));
    if (scenario == NORMAL || scenario == PAUSE || scenario == HOLE ||
        scenario == HANDOVER || scenario == HISTORY) {
      assert(!memcmp(&before, &after, sizeof(before)));
      continue;
    }
    assert(!peak(&after, AT));
    if (scenario == TOGGLE) {
      assert(peak(&before, AT) > 0);
      continue;
    }
    for (int ch = 0; ch < 2; ch++)
      assert(after.pcm[AT - 1][2 * (after.frames[AT - 1] - 1) + ch] == 0);
    if (scenario == ONE_WAIT || scenario == ONE_MEDIA) {
      assert(peak(&after, AT - 1) > 0 && s_stats.fades_in == 1);
      printf("scheduled silence (%s): preceding peak %d -> %d, silent frames "
             "%zu, next peak %d -> %d\n",
             scenario == ONE_MEDIA ? "one media block" : "open",
             peak(&before, AT - 1), peak(&after, AT - 1), after.frames[AT],
             peak(&before, AT + 1), peak(&after, AT + 1));
      assert(!memcmp(before.pcm[AT + 1], after.pcm[AT + 1],
                     sizeof(after.pcm[0]) * (TOTAL - AT - 1)));
    } else {
      assert(peak(&before, AT) > 0);
      for (int b = AT; b < TOTAL; b++)
        assert(!peak(&after, b));
    }
  }
  // Repeat with the same sender timing and short media edges.
  audio_output_set_ramp(true);
  scenario = HISTORY;
  run(true);
  puts("I2S cut tests passed (races, pause, gap, handover, history replay)");
  return 0;
}
