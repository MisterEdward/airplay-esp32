// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "fakes_timeline.h"
static void *copy_pcm(void *dst, const void *src, size_t len);
#define memcpy copy_pcm
#include "audio_timeline.c"
#undef memcpy
#include "audio_scheduler.c"

enum { RATE = 44100, FRAME = 1024, QUANTUM = 353, EPOCH = 45, LEAD = 192 };
int64_t fake_now_us;
static audio_timeline_t ring;
static int16_t storage[2 * AUDIO_HISTORY_FRAMES];
static bool flush_during_copy;

static void *copy_pcm(void *dst, const void *src, size_t len) {
  memcpy(dst, src, len);
  if (flush_during_copy) {
    flush_during_copy = false;
    audio_timeline_clear(&ring);
  }
  return dst;
}

// A recognizable nonzero waveform. Check every stereo pair across the join.
static int16_t tone(uint32_t rtp) {
  return (int16_t)(1 + (rtp * 73U) % 31013);
}

static void push(uint32_t first) {
  audio_timeline_reservation_t slot;
  int16_t *p;
  assert(audio_timeline_reserve(&ring, EPOCH, first, &slot, &p));
  assert(!slot.duplicate);
  for (int i = 0; i < FRAME; ++i) {
    p[2 * i] = tone(first + i);
    p[2 * i + 1] = -p[2 * i];
  }
  assert(audio_timeline_commit(&ring, &slot));
}

static void check(const int16_t *p, uint32_t first, size_t n) {
  for (size_t i = 0; i < n; ++i) {
    assert(p[2 * i] == tone(first + i));
    assert(p[2 * i + 1] == -p[2 * i]);
  }
}

static void consume(uint32_t start, size_t frames) {
  while (frames) {
    int16_t pcm[2 * QUANTUM];
    size_t n = frames > QUANTUM ? QUANTUM : frames;
    assert(audio_timeline_read(&ring, EPOCH, start, pcm, n, 2, false, NULL) ==
           n);
    check(pcm, start, n);
    frames -= n;
    start += n;
  }
}

// Consume more than a full revolution of history, pause partway through the
// oldest live frame and let the decoder refill all 192 live slots.
static uint32_t prepare(uint32_t oldest, bool enabled) {
  audio_timeline_clear(&ring);
  audio_timeline_set_history(&ring, enabled ? storage : NULL);
  uint32_t first = oldest - 56 * FRAME;
  for (int i = 0; i < LEAD; ++i)
    push(first + i * FRAME);
  consume(first, 56 * FRAME + QUANTUM);
  for (int i = 0; i < 56; ++i)
    push(first + (LEAD + i) * FRAME);
  assert(audio_timeline_count(&ring) == LEAD);
  assert(audio_timeline_free_slots(&ring) == 0);
  return oldest + QUANTUM;
}

typedef struct {
  uint32_t at_pause, anchor, acquired;
  int age_ms; // Negative lead in the journal.
} resume_t;

// Epoch 45, 2026-12-14. at_pause is the previous anchor extrapolated to
// rate=0. Derive the oldest live frame from the AAC grid at acquisition.
// The exact offset after the pause ramp and queued output wasn't logged.
static double replay(resume_t r, bool enabled, int pipeline_ms) {
  uint32_t oldest = r.acquired - (r.acquired - 1101352953U) % FRAME;
  uint32_t paused = prepare(oldest, enabled);
  double rewind_ms = (r.at_pause - r.anchor) * 1000.0 / RATE;
  assert(rewind_ms >= 600 && rewind_ms <= 620);
  assert(paused - r.at_pause > RATE / 10 && paused - r.at_pause < RATE / 6);
  audio_scheduler_t s;
  audio_clock_map_t clock;
  fake_now_us = 10000000;
  audio_scheduler_init(&s, RATE * 180 / 1000, 1000000);
  audio_scheduler_begin_epoch(&s, EPOCH, fake_now_us);
  audio_scheduler_set_paused(&s, true);
  assert(audio_timeline_resume_history(&ring, EPOCH, paused, r.anchor, true) ==
         enabled);
  int64_t now = fake_now_us * 1000;
  assert(
      audio_clock_map_set(&clock, RATE, r.anchor, now - r.age_ms * 1000000, 0));
  audio_scheduler_set_paused(&s, false);

  int first = -1;
  uint32_t next = 0;
  for (int i = 0; i < 400; ++i) {
    int64_t ns = i * (int64_t)QUANTUM * 1000000000 / RATE;
    fake_now_us = (now + ns) / 1000;
    int16_t pcm[QUANTUM * 2];
    size_t concealed;
    assert(audio_scheduler_render(&s, &ring, &clock,
                                  now + ns + pipeline_ms * 1000000, pcm,
                                  QUANTUM, 2, &concealed) == QUANTUM);
    assert(!concealed);
    if (s.state == AUDIO_SCHED_PLAYING) {
      if (first < 0) {
        first = i;
        next = s.wanted_rtp;
      }
      assert(s.cursor_rtp == next + QUANTUM);
      next = s.cursor_rtp;
      assert(s.cursor_rtp == s.wanted_rtp + QUANTUM ||
             s.cursor_rtp == s.wanted_rtp + QUANTUM + 1);
      check(pcm, s.cursor_rtp - QUANTUM, QUANTUM);
    } else {
      assert(first < 0);
      for (int j = 0; j < 2 * QUANTUM; ++j)
        assert(!pcm[j]);
    }
  }
  assert(first >= 0 && !s.drift_steps && !s.fallback_attempts);
  return first * QUANTUM * 1000.0 / RATE;
}

static void boundaries(void) {
  // Both RTP and the storage cursor wrap. No history is visible until a
  // pause snapshot and a matching new anchor authorize it.
  uint32_t paused = prepare(256, true);
  uint32_t oldest = paused - AUDIO_HISTORY_FRAMES;
  uint32_t start;
  assert(
      !audio_timeline_find_contiguous_from(&ring, EPOCH, oldest, 1, 0, &start));
  assert(
      !audio_timeline_resume_history(&ring, EPOCH + 1, paused, oldest, true));
  assert(
      !audio_timeline_resume_history(&ring, EPOCH, paused, oldest - 1, true));
  assert(
      !audio_timeline_resume_history(&ring, EPOCH, paused, paused + 1, true));
  assert(
      !audio_timeline_resume_history(&ring, EPOCH, paused - 1, oldest, true));
  assert(audio_timeline_resume_history(&ring, EPOCH, paused, paused - 20000,
                                       true));
  // A positive lead can put the first requested RTP before the new anchor.
  assert(!audio_timeline_find_contiguous_from(&ring, EPOCH, paused - 20001, 1,
                                              0, &start));
  assert(audio_timeline_resume_history(&ring, EPOCH, paused, oldest, true));
  assert(audio_timeline_find_contiguous_from(
      &ring, EPOCH, oldest, AUDIO_HISTORY_FRAMES + 5000, 0, &start));
  assert(start == oldest);
  consume(oldest, 5000);
  assert(
      audio_timeline_resume_history(&ring, EPOCH, oldest + 5000, oldest, true));
  consume(oldest, AUDIO_HISTORY_FRAMES);
  assert(audio_timeline_count(&ring) == LEAD);
  consume(paused, 3000);
  assert(audio_timeline_count(&ring) == LEAD - 3);

  paused = prepare(100000, true);
  assert(audio_timeline_resume_history(&ring, EPOCH, paused, paused - 30000,
                                       true));
  audio_timeline_set_history(&ring, NULL);
  audio_timeline_set_history(&ring, storage);
  assert(!audio_timeline_resume_history(&ring, EPOCH, paused, paused - 30000,
                                        true));
  paused = prepare(100000, true);
  assert(audio_timeline_resume_history(&ring, EPOCH, paused, paused - 30000,
                                       true));
  audio_timeline_clear(&ring);
  push(100000);
  assert(!audio_timeline_resume_history(&ring, EPOCH, paused, paused - 30000,
                                        true));

  // A hole severs the retained run. History cannot pin an outgoing phase.
  audio_timeline_clear(&ring);
  push(0);
  push(2 * FRAME);
  consume(0, FRAME);
  size_t concealed;
  int16_t pcm[2 * FRAME];
  assert(audio_timeline_read(&ring, EPOCH, FRAME, pcm, FRAME, 2, true,
                             &concealed) == FRAME);
  assert(concealed == FRAME);
  consume(2 * FRAME, FRAME);
  assert(!audio_timeline_resume_history(&ring, EPOCH, 3 * FRAME, 0, true));
  assert(!audio_timeline_phase_blocked(&ring, EPOCH, 3 * FRAME + 222));
  push(3 * FRAME + 222);
  assert(
      !audio_timeline_resume_history(&ring, EPOCH, 3 * FRAME, 2 * FRAME, true));
}

static void revoked_copy(void) {
  for (int replaying = 0; replaying <= 1; ++replaying) {
    uint32_t paused = prepare(100000, true);
    uint32_t start = paused;
    if (replaying) {
      start -= 30000;
      assert(audio_timeline_resume_history(&ring, EPOCH, paused, start, true));
    }
    flush_during_copy = true;
    int16_t pcm[2 * QUANTUM];
    size_t concealed;
    assert(audio_timeline_read(&ring, EPOCH, start, pcm, QUANTUM, 2, true,
                               &concealed) == QUANTUM);
    assert(!flush_during_copy && concealed == QUANTUM);
    for (int i = 0; i < 2 * QUANTUM; ++i)
      assert(!pcm[i]);
    push(100000);
    assert(!audio_timeline_resume_history(&ring, EPOCH, paused, paused - 30000,
                                          true));
  }
}

static void short_history(void) {
  // The first pull skipped the start of this frame. Only the consumed
  // suffix may be replayed and the live hole must still fail preroll.
  audio_timeline_clear(&ring);
  push(0);
  consume(100, FRAME - 100);
  push(2 * FRAME);
  assert(!audio_timeline_resume_history(&ring, EPOCH, FRAME, 99, true));
  assert(audio_timeline_resume_history(&ring, EPOCH, FRAME, 100, true));
  uint32_t start;
  assert(!audio_timeline_find_contiguous_from(&ring, EPOCH, 100, FRAME, 0,
                                              &start));
  push(FRAME);
  assert(
      audio_timeline_find_contiguous_from(&ring, EPOCH, 100, FRAME, 0, &start));
  assert(start == 100);
  assert(audio_timeline_discard_from(&ring, EPOCH, FRAME) == 2);
  assert(!audio_timeline_has_playable_from(&ring, EPOCH, 100));
}

static audio_history_stats_t stats(void) {
  audio_history_stats_t s;
  audio_timeline_history_stats(&ring, &s);
  return s;
}

static void diagnostics(void) {
  assert(stats().last == NULL);
  uint32_t p = prepare(100000, false);
  assert(!audio_timeline_resume_history(&ring, EPOCH, p, p - 100, true));
  assert(stats().miss_disabled == 1 && stats().available_frames == 0);
  p = prepare(100000, true);
  assert(!audio_timeline_resume_history(&ring, EPOCH + 1, p, p - 100, true));
  assert(stats().miss_epoch == 1);
  assert(!audio_timeline_resume_history(&ring, EPOCH, p, p - 100, false));
  assert(!audio_timeline_resume_history(&ring, EPOCH, p - 1, p - 100, true));
  assert(stats().miss_snapshot == 2);
  assert(!audio_timeline_resume_history(&ring, EPOCH, p,
                                        p - AUDIO_HISTORY_FRAMES - 1, true));
  assert(stats().miss_window == 1 &&
         stats().past_frames == AUDIO_HISTORY_FRAMES + 1);
  assert(audio_timeline_resume_history(&ring, EPOCH, p, p - 30000, true));
  assert(stats().armed == 1 && stats().past_frames == 30000);
  assert(stats().available_frames == AUDIO_HISTORY_FRAMES &&
         !stats().served_frames);
  // The output deadline can already be past the anchor at the first read.
  consume(p - 28000, 700);
  assert(stats().served_frames == 700);
  consume(p - 27300, 28000);
  assert(stats().served_frames == 28000);
  for (int skip = 1; skip <= FRAME; skip *= FRAME) {
    p = prepare(100000, true);
    consume(p + skip, 100);
    assert(!audio_timeline_resume_history(&ring, EPOCH, p + skip + 100, p - 500,
                                          true));
    assert(!strcmp(stats().last, "discontinuity") &&
           stats().available_frames == 100);
    assert(!stats().served_frames);
  }
  audio_timeline_clear(&ring);
  push(0);
  consume(0, FRAME);
  int16_t pcm[2 * QUANTUM];
  size_t lost;
  assert(audio_timeline_read(&ring, EPOCH, FRAME, pcm, QUANTUM, 2, true,
                             &lost) == QUANTUM);
  assert(lost == QUANTUM);
  assert(
      !audio_timeline_resume_history(&ring, EPOCH, FRAME + QUANTUM, 1, true));
  assert(stats().miss_discontinuity == 3 && !stats().available_frames);
  assert(
      !audio_timeline_resume_history(&ring, EPOCH, FRAME + QUANTUM, 1, true));
  assert(stats().miss_window == 2 && stats().miss_discontinuity == 3);
}

int main(void) {
  assert(audio_timeline_init(&ring, LEAD, FRAME) == ESP_OK);
  diagnostics();
  const resume_t cases[] = {{1102781412, 1102754737, 1102787751, 21},
                            {1103790249, 1103763453, 1103796258, 25},
                            {1104411503, 1104384343, 1104418005, 16},
                            {1104673463, 1104646391, 1104680089, 22}};
  for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
    double off = replay(cases[i], false, 0);
    double on = replay(cases[i], true, 0);
    double dac_off = 44 + replay(cases[i], false, 44);
    double dac_on = 44 + replay(cases[i], true, 44);
    printf("resume %zu: silent ms %.2f -> %.2f, with 44 ms output lead "
           "%.2f -> %.2f\n",
           i + 1, off, on, dac_off, dac_on);
    assert(off >= 710 && off < 751 && on == 0 && dac_on == 44);
  }
  boundaries();
  revoked_copy();
  short_history();
  audio_timeline_deinit(&ring);
  puts("Resume history tests passed");
}
