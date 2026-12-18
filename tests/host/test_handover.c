// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "fakes_timeline.h"
#include "audio_timeline.c"
#include "audio_scheduler.c"
#include "audio_handover.h"

enum { RATE = 44100, FRAME = 1024, N = 353, LEAD = 192 };
int64_t fake_now_us;
static ptp_playout_t state;
static int64_t correction;

// The real PTP filter and its eligibility checks are in test_ptp.c.
// Replay the timing at its output against the real scheduler and ring.
ptp_playout_t ptp_clock_playout(uint64_t timeline, bool continuing,
                                int64_t *offset) {
  assert(timeline == 1);
  *offset = state == PTP_LOCKED ? correction : 0;
  return state == PTP_HOLDOVER && !continuing ? PTP_UNAVAILABLE : state;
}

static void replay(bool enabled, int lock_ms, int64_t shift_ns,
                   int expected_empty) {
  int16_t pcm[N * 2];
  audio_handover_t h = {0};
  audio_timeline_t ring;
  audio_clock_map_t map;
  audio_scheduler_t s;
  const uint32_t first = UINT32_MAX - 10000;
  const int64_t start = 10000000000LL;
  assert(audio_timeline_init(&ring, LEAD, FRAME) == ESP_OK);
  for (int i = 0; i < LEAD; ++i) {
    audio_timeline_reservation_t slot;
    int16_t *p;
    assert(audio_timeline_reserve(&ring, 1, first + i * FRAME, &slot, &p));
    for (int j = 0; j < FRAME; ++j) {
      p[2 * j] = p[2 * j + 1] = (int16_t)(1 + ((i * FRAME + j) % 31000));
    }
    assert(audio_timeline_commit(&ring, &slot));
  }
  audio_scheduler_init(&s, RATE * 180 / 1000, 1000000);
  audio_scheduler_begin_epoch(&s, 1, start / 1000);
  assert(audio_clock_map_set(&map, RATE, first, start, 0));
  int empty = 0;
  int64_t first_err = INT64_MAX;
  for (int i = 0; i < 240; ++i) {
    int64_t local = start + (int64_t)i * N * 1000000000 / RATE;
    fake_now_us = local / 1000;
    int elapsed = (int)((local - start) / 1000000) - 200;
    correction = elapsed < 0 ? 0 : shift_ns;
    state = elapsed < 0 || elapsed >= lock_ms ? PTP_LOCKED
            : enabled && elapsed < 1250       ? PTP_HOLDOVER
                                              : PTP_UNAVAILABLE;
    int64_t offset;
    if (audio_handover_read(&h, 1, true, N, &offset) == PTP_UNAVAILABLE) {
      ++empty;
      continue;
    }
    const int64_t now = local + offset;
    if (state == PTP_LOCKED && (h.played || h.muted)) {
      int64_t err;
      if (audio_handover_reacquire(&h, &map, s.cursor_rtp, now, &err))
        audio_scheduler_request_reacquire(&s);
      h = (audio_handover_t){0};
    }
    size_t lost;
    assert(audio_scheduler_render(&s, &ring, &map, now, pcm, N, 2, &lost) == N);
    assert(!lost && !s.drift_steps && !s.fallback_attempts);
    if (s.state != AUDIO_SCHED_PLAYING) {
      for (int j = 0; j < 2 * N; ++j)
        assert(pcm[j] == 0);
      ++empty;
      continue;
    }
    if (elapsed >= lock_ms && first_err == INT64_MAX) {
      int64_t due;
      assert(audio_clock_map_rtp_to_network(&map, s.cursor_rtp - N, &due));
      first_err = (now - due) / 1000;
    }
    for (int j = 0; j < N; ++j) {
      uint32_t pos = s.cursor_rtp - N + j - first;
      assert(pcm[2 * j] == 1 + (int)(pos % 31000));
      assert(pcm[2 * j + 1] == pcm[2 * j]);
      if (enabled && !empty)
        assert(pos == (uint32_t)(i * N + j));
    }
  }
  printf(
      "handover=%d lock=%d ms correction=%lld ns silent=%.2f ms err=%lld us\n",
      enabled, lock_ms, (long long)shift_ns, empty * N * 1000.0 / RATE,
      (long long)first_err);
  assert(llabs(first_err) <= 100 && empty == expected_empty);
  audio_timeline_deinit(&ring);
}

typedef struct {
  int silent, d2, err;
} result_t;

static int16_t tone(int frame, int ch, int rate, int hz) {
  // Quadrature lets us distinguish a zero crossing from a silent pair.
  return (int16_t)lround(
      26000 * sin((frame * 2.0 * hz / rate + ch * 0.5) * 3.141592653589793));
}

static result_t transition(bool enabled, int us, int rate, int hz) {
  // Block 107 crosses a live AAC edge during the prefix. Block 128
  // has just retired an AAC slot and wrapped the history write pointer.
  const int LOCK = hz == 80 && rate == RATE ? 107 : 128;
  enum { BLOCKS = 112 };
  const uint32_t first = UINT32_MAX - LOCK * N + 16;
  const int64_t start = 10000000000LL;
  static int16_t history[AUDIO_HISTORY_FRAMES * 2];
  int16_t pcm[N * 2], old[AUDIO_HANDOVER_OVERLAP * 2];
  audio_timeline_t ring;
  audio_clock_map_t map;
  audio_scheduler_t s;
  audio_handover_t h = {0};
  assert(audio_timeline_init(&ring, LEAD, FRAME) == ESP_OK);
  audio_timeline_set_history(&ring, history);
  for (int i = 0; i < BLOCKS; i++) {
    audio_timeline_reservation_t slot;
    int16_t *p;
    assert(audio_timeline_reserve(&ring, 1, first + i * FRAME, &slot, &p));
    for (int j = 0; j < FRAME * 2; j++)
      p[j] = tone(i * FRAME + j / 2, j % 2, rate, hz);
    assert(audio_timeline_commit(&ring, &slot));
  }
  audio_scheduler_init(&s, rate * 180 / 1000, 1000000);
  audio_scheduler_begin_epoch(&s, 1, start / 1000);
  assert(audio_clock_map_set(&map, rate, first, start, 0));

  const bool correct = abs(us) > 100;
  const bool expect = enabled && correct && abs(us) <= 25000;
  int prev[2] = {0}, prev2[2] = {0};
  result_t result = {0};
  int target_err = 0;
  for (int i = 0; i < LOCK + 125; ++i) {
    int64_t local = start + (int64_t)i * N * 1000000000 / rate;
    fake_now_us = local / 1000;
    state = i >= LOCK - 97 && i < LOCK ? PTP_HOLDOVER : PTP_LOCKED;
    correction = i >= LOCK ? us * 1000LL : 0;
    int64_t offset;
    assert(audio_handover_read(&h, 1, true, N, &offset) == state);
    int64_t now = local + offset;
    bool blend = false;
    if (i == LOCK) {
      int64_t err;
      assert(audio_handover_reacquire(&h, &map, s.cursor_rtp, now, &err) ==
             correct);
      assert(err == us);
      if (enabled && correct) {
        // Pre-lock servo debt must not trigger a trim during the overlap.
        if (expect) {
          s.drift_servo_accum = DRIFT_SERVO_ACCUM_LIMIT;
          s.drift_servo_phase = DRIFT_SERVO_MIN_TRIM_INTERVAL;
          s.drift_servo_warmup = DRIFT_SERVO_WARMUP_RENDERS;
        }
        // Unsafe inputs must not consume the old prefix.
        uint32_t end = ring.history.end_rtp;
        h.muted = 1;
        assert(!audio_handover_prepare(&h, 0, &s, &ring, &map, now, old, pcm,
                                       &target_err));
        h.muted = 0;
        h.interrupted = true;
        assert(!audio_handover_prepare(&h, 0, &s, &ring, &map, now, old, pcm,
                                       &target_err));
        h.interrupted = false;
        assert(!audio_handover_prepare(&h, 1, &s, &ring, &map, now, old, pcm,
                                       &target_err));
        s.epoch++;
        assert(!audio_handover_prepare(&h, 0, &s, &ring, &map, now, old, pcm,
                                       &target_err));
        s.epoch--;
        s.drift_step_hold = 2;
        assert(!audio_handover_prepare(&h, 0, &s, &ring, &map, now, old, pcm,
                                       &target_err));
        s.drift_step_hold = 0;
        ring.history.replay_frames = 10;
        assert(!audio_handover_prepare(&h, 0, &s, &ring, &map, now, old, pcm,
                                       &target_err));
        ring.history.replay_frames = 0;
        uint32_t available = ring.history.frames;
        ring.history.frames = 0;
        assert(!audio_handover_prepare(&h, 0, &s, &ring, &map, now, old, pcm,
                                       &target_err));
        ring.history.frames = available;
        ring.history.pcm = NULL;
        assert(!audio_handover_prepare(&h, 0, &s, &ring, &map, now, old, pcm,
                                       &target_err));
        ring.history.pcm = history;
        ring.desc[LOCK * N / FRAME + 1].used = false;
        assert(!audio_handover_prepare(&h, 0, &s, &ring, &map, now, old, pcm,
                                       &target_err));
        ring.desc[LOCK * N / FRAME + 1].used = true;
        assert(ring.history.end_rtp == end && s.cursor_rtp == end);
        blend = audio_handover_prepare(&h, 0, &s, &ring, &map, now, old, pcm,
                                       &target_err);
      }
      assert(blend == expect);
      if (correct && !blend)
        audio_scheduler_request_reacquire(&s);
      h = (audio_handover_t){0};
    }
    size_t lost;
    assert(audio_scheduler_render(&s, &ring, &map, now, pcm, N, 2, &lost) == N);
    assert(!lost && !s.drift_steps && !s.drift_servo_trims);
    if (blend)
      audio_scheduler_overlap(pcm, old, AUDIO_HANDOVER_OVERLAP);
    bool playing = s.state == AUDIO_SCHED_PLAYING;
    if (i >= LOCK && playing) {
      int64_t due;
      assert(audio_clock_map_rtp_to_network(&map, s.cursor_rtp - N, &due));
      if (i == LOCK && blend)
        assert((now - due) / 1000 == target_err);
      result.err = (int)((now - due) / 1000);
      assert(correct ? llabs(now - due) * rate <= 1000000000LL + rate
                     : abs(result.err) <= 100);
    }
    for (int j = 0; j < N; ++j) {
      if (!pcm[2 * j] && !pcm[2 * j + 1])
        result.silent++;
      for (int c = 0; c < 2; ++c) {
        int v = pcm[2 * j + c];
        if (!playing)
          assert(v == 0);
        else if (!blend || j >= (int)AUDIO_HANDOVER_OVERLAP)
          assert(v == tone((int)(s.cursor_rtp - N - first) + j, c, rate, hz));
        else if (j < 8)
          assert(v == tone(i * N + j, c, rate, hz));
        int d2 = abs(v - 2 * prev[c] + prev2[c]);
        if (i >= LOCK && d2 > result.d2)
          result.d2 = d2;
        prev2[c] = prev[c];
        prev[c] = v;
      }
    }
  }
  assert(s.state == AUDIO_SCHED_PLAYING && !ring.history.replay_frames &&
         !ring.history.stats.served_frames);
  if (expect || !correct) {
    assert(!result.silent && !s.silent_render_calls);
    assert(result.d2 <= (hz == 80 ? 24 : 700));
  } else
    assert(result.silent >= N &&
           result.silent == (int)s.silent_render_calls * N);
  audio_timeline_deinit(&ring);
  return result;
}

static void sweep(int rate, int hz) {
  static const int errors[] = {35,   100,   150,   800,   821,  2000,
                               5000, 20000, 24900, 25000, 25100};
  for (size_t j = 0; j < sizeof(errors) / sizeof(errors[0]); j++)
    for (int sign = -1; sign <= 1; sign += 2) {
      int us = errors[j] * sign;
      result_t off = transition(false, us, rate, hz),
               on = transition(true, us, rate, hz);
      printf("blend rate=%d hz=%d us=%+d silent_ms=%.3f->%.3f final_us=%+d "
             "d2=%d->%d\n",
             rate, hz, us, off.silent * 1000.0 / rate,
             on.silent * 1000.0 / rate, on.err, off.d2, on.d2);
    }
}

int main(void) {
  // 18 Dec, journal-fix3. Mac anchor, leave is continuous by construction.
  // On return the two logged offset relations differ by +844410 ns.
  replay(false, 880, 0, 111);
  replay(true, 880, 0, 0);
  replay(false, 770, 844410, 98);
  replay(true, 770, 844410, 1);
  // Phone anchor on Drive: on exit it becomes native, on join it is related.
  replay(true, 750, -87728, 0);
  replay(true, 840, 0, 0);
  replay(true, 750, -2500000, 1);
  replay(true, 1500, 0, 32); // bounded fallback, then normal recovery
  // Correlated, opposite and extreme values must never clip or wrap.
  int16_t pcm[2 * AUDIO_HANDOVER_OVERLAP], old[2 * AUDIO_HANDOVER_OVERLAP];
  for (int v = -32768; v <= 32767; v += 65535) {
    for (size_t i = 0; i < AUDIO_HANDOVER_OVERLAP; ++i) {
      pcm[2 * i] = pcm[2 * i + 1] = old[2 * i] = (int16_t)v;
      old[2 * i + 1] = (int16_t)(-1 - v);
    }
    audio_scheduler_overlap(pcm, old, AUDIO_HANDOVER_OVERLAP);
    for (size_t i = 0; i < AUDIO_HANDOVER_OVERLAP; ++i) {
      assert(pcm[2 * i] == v);
      if (i)
        assert(v > 0 ? pcm[2 * i + 1] >= pcm[2 * i - 1]
                     : pcm[2 * i + 1] <= pcm[2 * i - 1]);
    }
  }
  sweep(RATE, 80);
  sweep(RATE, 1000);
  sweep(48000, 80);
  puts("Handover tests passed");
}
