// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_trace.h"
#include <assert.h>
#include <stdio.h>

enum {
  rate = 44100,
  frame = AUDIO_TIMELINE_FRAME_SAMPLES,
  quantum = AUDIO_V2_BLOCK_SAMPLES + 1,
  full = AUDIO_V2_TIMELINE_BLOCKS,
};

int64_t fake_now_us;
static const int64_t base_ns = 10000000000LL;
static const int64_t quantum_ns = quantum * 1000000000LL / rate;
static audio_engine_v2_t engine;
static unsigned stalls;

void audio_trace_start_stall(const audio_engine_v2_t *e, int64_t now_us,
                             size_t blocks) {
  assert(e == &engine &&
         now_us - e->start_watchdog_anchor_us >= AUDIO_START_STALL_US);
  assert(blocks == 3);
  stalls++;
}

static void flush(uint32_t first, unsigned blocks) {
  audio_engine_v2_set_playing(&engine, false);
  uint32_t epoch = audio_engine_v2_begin_epoch(&engine, fake_now_us);
  int16_t pcm[frame * 2];
  for (unsigned i = 0; i < frame; i++)
    pcm[i * 2] = pcm[i * 2 + 1] = (int16_t)(i + 1);
  for (unsigned i = 0; i < blocks; i++)
    assert(audio_engine_v2_push_pcm(&engine, epoch, first + i * frame, pcm,
                                    frame, 2));
  assert(audio_timeline_count(&engine.timeline) == blocks);
}

static void anchor(uint32_t rtp) {
  assert(audio_engine_v2_set_anchor(&engine, rtp, base_ns, 0));
  audio_engine_v2_set_playing(&engine, true);
}

static bool render(int64_t ns, uint32_t first) {
  int16_t pcm[quantum * 2];
  size_t n = audio_engine_v2_render(&engine, ns, "ptp", pcm, quantum);
  assert(n == quantum && engine.concealed_samples == 0);
  if (engine.scheduler.state != AUDIO_SCHED_PLAYING) {
    for (unsigned i = 0; i < quantum * 2; i++)
      assert(pcm[i] == 0);
    return false;
  }
  uint32_t actual = engine.scheduler.cursor_rtp - (uint32_t)n;
  assert(pcm[0] == (int)((actual - first) % frame) + 1);
  return true;
}

// The anchor comes 14 s after FLUSH. Test the first render both inside
// the new timeout and after it, with the exact sample one render away.
static void resume(uint32_t target, unsigned ahead, unsigned blocks,
                   int phase_ns, bool expired) {
  uint32_t first = target + ahead;
  flush(first, blocks);
  fake_now_us += 14000000;
  anchor(target - (expired ? rate : 0));
  int64_t ns = base_ns + phase_ns;
  if (expired) {
    fake_now_us += 1000000;
    ns += 1000000000LL;
  }
  bool started = render(ns, first);
  assert(engine.scheduler.wanted_rtp == target);
  if (!started) {
    fake_now_us += quantum_ns / 1000;
    ns += quantum_ns;
    assert(render(ns, first));
  }
  uint32_t actual = engine.scheduler.cursor_rtp - quantum;
  int64_t due;
  assert(audio_clock_map_rtp_to_network(&engine.clock_map, actual, &due));
  int err_us = (int)((ns - due) / 1000);
  if (!engine.scheduler.prefer_exact_start) {
    // c0bdfdb would spend the timeout in the pause and play the future PCM.
    assert(started && actual == first &&
           engine.scheduler.fallback_attempts == 1);
    assert(err_us < -100);
    return;
  }
  assert(engine.scheduler.fallback_attempts == (unsigned)(expired && ahead));
  assert(started == (ahead == 0));
  assert(actual == engine.scheduler.wanted_rtp);
  assert(err_us > -100 && err_us < 100);
}

static void sparse(void) {
  const uint32_t first = 100000;
  flush(first, 3);
  audio_engine_v2_set_playing(&engine, true);
  audio_engine_v2_wait_for_anchor(&engine, fake_now_us);
  fake_now_us += 14000000;
  assert(!audio_engine_v2_set_anchor(&engine, first, UINT64_MAX, 0));
  assert(!render(base_ns, first));
  anchor(first - rate);
  // Neither a repeated anchor nor a duplicate Play should postpone fallback.
  fake_now_us += 900000;
  anchor(first - rate);
  fake_now_us += 99999;
  assert(!render(base_ns + 999999000, first));
  assert(engine.scheduler.fallback_attempts == 0);
  fake_now_us++;
  assert(render(base_ns + 1000000000, first));
  assert(engine.scheduler.fallback_attempts == 1);
  assert(engine.scheduler.cursor_rtp - quantum == first);

  // Two frames just clear the 1984-sample minimum. With 40 samples of
  // lead, only 1735 would remain on the next render. Keep this last chance.
  flush(first, 2);
  anchor(first - rate - 40);
  fake_now_us += 1000000;
  assert(render(base_ns + 1000000000, first));
  assert(engine.scheduler.cursor_rtp - quantum == first);

  // One frame never qualifies, even after expiry.
  flush(first, 1);
  anchor(first - rate);
  fake_now_us += 1000000;
  assert(!render(base_ns + 1000000000, first));
}

static void anchor_while_paused(void) {
  flush(100000, 3);
  assert(audio_engine_v2_set_anchor(&engine, 100000, base_ns, 0));
  fake_now_us += 14000000;
  assert(!render(base_ns, 100000));
  audio_engine_v2_set_playing(&engine, true);
  assert(!render(base_ns, 100000));
  assert(engine.scheduler.fallback_attempts == 0 && stalls == 0);
  // Repeated anchors must not suppress a genuine stall after Play.
  fake_now_us += AUDIO_START_STALL_US - 1;
  anchor(100000);
  assert(stalls == 0);
  fake_now_us++;
  anchor(100000);
  assert(stalls == 1);
}

int main(void) {
  fake_now_us = 1000000;
  audio_format_t format = {.sample_rate = rate, .channels = 2};
  assert(audio_engine_v2_init(&engine, &format, frame, full) == ESP_OK);
  // Sweep all leads allowed by the old fallback, including RTP wrap.
  for (unsigned ahead = 0; ahead <= AUDIO_V2_BLOCK_SAMPLES; ahead++) {
    resume(UINT32_MAX - 100, ahead, full, 2000, false);
    resume(UINT32_MAX - 100, ahead, full, 2000, true);
  }
  engine.scheduler.prefer_exact_start = false;
  resume(617131252, 315, full, 1500, false);
  resume(3662590547U, 40, full, 4000, false);
  engine.scheduler.prefer_exact_start = true;
  resume(617131252, 315, full, 1500, false);
  resume(3662590547U, 40, full, 4000, false);
  sparse();
  anchor_while_paused();
  audio_engine_v2_deinit(&engine);
  puts("test_resume: OK");
  return 0;
}
