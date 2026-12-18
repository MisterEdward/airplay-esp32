// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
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
  puts("Handover tests passed");
}
