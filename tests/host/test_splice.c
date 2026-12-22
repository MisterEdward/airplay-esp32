// SPDX-License-Identifier: GPL-3.0-or-later
// RTP steps recorded on the board on 2026-12-20 to 22, played through the real
// ring. Each sample carries its own RTP and which stream it came from, so a
// sample at the wrong place, a repeat and a hole all show.
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "fakes_timeline.h"
#include "audio_timeline.c"
#include "audio_splice.h"
#include "audio_trace.h"

enum { READ = 352, AHEAD = 192 };

int64_t fake_now_us = 1000000;

void audio_trace_start_stall(const audio_engine_v2_t *engine, int64_t now_us,
                             size_t blocks) {
  (void)engine;
  (void)now_us;
  (void)blocks;
  assert(false);
}

static audio_engine_v2_t e;
static audio_splice_t s;
static uint32_t id, read_rtp;

// Never zero, so silence is told apart from audio.
static int16_t left(uint32_t rtp) {
  return (int16_t)(rtp % 30011 + 1);
}

static bool push(uint32_t rtp, int16_t stream) {
  int16_t pcm[2048];
  for (unsigned i = 0; i < 1024; i++) {
    pcm[2 * i] = left(rtp + i);
    pcm[2 * i + 1] = stream;
  }
  return audio_splice_push(&s, &e, id, rtp, pcm, 1024, 2, 0);
}

typedef struct {
  unsigned silent, longest, wrong;
  uint32_t change; // First sample heard from the second stream.
} heard_t;

static void play(heard_t *h, unsigned *run) {
  int16_t pcm[2 * READ];
  size_t lost = 0;
  const size_t n =
      audio_timeline_read(&e.timeline, id, read_rtp, pcm, READ, 2, true, &lost);
  for (unsigned i = 0; i < READ; i++) {
    const uint32_t rtp = read_rtp + i;
    if (i >= n || pcm[2 * i] == 0) {
      h->silent++;
      if (++*run > h->longest)
        h->longest = *run;
      continue;
    }
    *run = 0;
    h->wrong += pcm[2 * i] != left(rtp);
    if (pcm[2 * i + 1] == 2 && !h->change)
      h->change = rtp;
    // Once the new stream is heard the old one must not come back.
    h->wrong += pcm[2 * i + 1] == 1 && h->change;
  }
  read_rtp += READ;
}

static void start(uint32_t first) {
  audio_format_t format = {.sample_rate = 44100, .channels = 2};
  assert(audio_engine_v2_init(&e, &format, 1024, AHEAD) == ESP_OK);
  id = audio_epoch_get(&e.epoch);
  e.playing = true;
  e.scheduler.state = AUDIO_SCHED_PLAYING;
  s = (audio_splice_t){0};
  assert(audio_splice_init(&s));
  read_rtp = first;
}

static void stop(void) {
  free(s.pcm);
  free(s.old);
  audio_engine_v2_deinit(&e);
}

// The new track's first frame, faded in as a fresh decoder does, comes out
// whole where the old track still has audio.
static void track_cut(uint32_t rtp, int32_t step) {
  int16_t pcm[2048];
  for (unsigned i = 0; i < 1024; i++) {
    const double w = sin((i + 0.5) * M_PI_2 / 1024);
    pcm[2 * i] = (int16_t)lrint(left(rtp + i) * w * w);
    pcm[2 * i + 1] = (int16_t)lrint(1000 * w * w);
  }
  audio_splice_track_cut(&s, &e, id, rtp, pcm, 1024, 2, false);
  for (int i = 0; audio_splice_get_enabled() && i < 1024 - step && i < 1024;
       i++)
    assert(abs(pcm[2 * i] - left(rtp + (uint32_t)i)) <= 1);
}

// Fill the ring, step, then let the decoder run `rate` frames per read.
static heard_t run(uint32_t first, int32_t step, bool flush, unsigned rate) {
  start(first);
  for (unsigned i = 0; i < AHEAD; i++)
    assert(push(first + i * 1024, 1));
  uint32_t next = first + (AHEAD - 1) * 1024 + (uint32_t)step;
  bool due = flush;
  heard_t h = {0};
  unsigned silent_run = 0;
  for (unsigned i = 0; i < 1800; i++) {
    for (unsigned k = 0; k < rate; k++) {
      if (due) {
        const uint32_t last = next - (uint32_t)step;
        assert(!audio_splice_track_start(&s, &e, next, next));
        assert(!audio_splice_track_start(&s, &e, next - 1024, next));
        assert(!audio_splice_track_start(&s, &e, next + 1024, next));
        assert(!audio_splice_track_start(&s, &e, next + 200 * 1024 + 1, next));
        audio_splice_set_track_cut(false);
        assert(!audio_splice_track_start(&s, &e, last, next));
        audio_splice_set_track_cut(true);
        e.scheduler.cursor_rtp = next - 4095;
        // Too close to go back, but a forward step is always in time.
        if (audio_splice_get_enabled())
          assert(audio_splice_track_cut_at(&s, &e, id, next, true, step > 0) ==
                 (step > 0 ? AUDIO_SPLICE_CUT_START : AUDIO_SPLICE_CUT_SKIP));
        s.late = false;
        e.scheduler.cursor_rtp = read_rtp;
        assert(audio_splice_track_start(&s, &e, last, next) ==
               audio_splice_get_enabled());
        track_cut(next, step);
        due = false;
      }
      // With no timeout a full ring sends the frame back, and the block in
      // hand with it. Offer a frame only when the ring can take one.
      if (audio_timeline_free_slots(&e.timeline) < 2 &&
          audio_timeline_slot_reusable(&e.timeline, id, next) == false &&
          (s.active || !audio_timeline_phase_blocked(&e.timeline, id, next)))
        break;
      if (!push(next, 2))
        break;
      next += 1024;
    }
    play(&h, &silent_run);
  }
  stop();
  return h;
}

static void recorded_steps(void) {
  static const struct {
    uint32_t rtp;
    int32_t step;
    bool flush;
  } steps[] = {
      {4000204559U, -19090, true},
      {4083422569U, -6827, true},
      {4110446367U, -11408, true},
      {1039213309U, -4664, true},
      {2569192304U, -3204, true},
      {403092784U, -7851, true},
      {396455899U, 261, true},
      {408443765U, 581, true},
      {480210290U, 509, true},
      {3228508643U, 923, true},
      {3000U, 261, true},
      {3000U, -4664, false},
      {3451416983U, 121, true},
      {2183922324U, 222, true},
      {4191360637U, 778, true},
      {2541288960U, 298, true},
      {476392707U, 603, true},
      {195939014U, -26681, true},
      {UINT32_MAX - 900U, -32158, true},
      {2259838911U, -32158, false},
  };
  for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]); i++) {
    const uint32_t first =
        steps[i].rtp - (uint32_t)steps[i].step - (AHEAD - 1) * 1024;
    const uint32_t end = first + AHEAD * 1024;
    audio_splice_set_enabled(false);
    const heard_t old = run(first, steps[i].step, steps[i].flush, 1);
    audio_splice_set_enabled(true);
    const heard_t now = run(first, steps[i].step, steps[i].flush, 1);
    fprintf(stderr, "step %+6d%s: silent %5u -> %u samples\n",
            (int)steps[i].step, steps[i].flush ? " flush" : "      ",
            old.silent, now.silent);
    assert(old.silent && !now.silent && !now.wrong);
    // A flush says where the old audio ends. Without one it plays out.
    assert(now.change == (steps[i].flush ? steps[i].rtp : end));
  }
}

static void fill_ring(uint32_t first) {
  start(first);
  for (unsigned i = 0; i < 20; i++)
    assert(push(first + i * 1024, 1));
}

static heard_t drain(unsigned reads) {
  heard_t h = {0};
  unsigned silent_run = 0;
  for (unsigned i = 0; i < reads; i++)
    play(&h, &silent_run);
  return h;
}

static void edges(void) {
  const uint32_t first = UINT32_MAX - 7000; // Wraps inside the ring.
  const uint32_t end = first + 20 * 1024;

  // An ordinary stream is never touched, and holes stay the ring's business.
  fill_ring(first);
  assert(push(end + 2048, 1) && !s.count && !s.active);
  stop();

  // Two steps, then a third that lands back on the ring's own grid.
  fill_ring(first);
  uint32_t next = end - 5000;
  for (unsigned i = 0; i < 12; i++, next += 1024)
    assert(push(next, 2));
  next -= 3000;
  for (unsigned i = 0; i < 12; i++, next += 1024)
    assert(push(next, 2));
  assert(s.active && s.count == 1);
  next = s.start - 2048;
  for (unsigned i = 0; i < 5; i++, next += 1024)
    assert(push(next, 2));
  assert(!s.active);
  heard_t h = drain((unsigned)((next - first) / READ));
  assert(!h.silent && !h.wrong && h.change == end);
  stop();

  // A cut deep in the queued audio, then one inside the block in hand, then
  // one behind it.
  fill_ring(first);
  uint32_t cut = first + 9 * 1024 + 300;
  assert(audio_splice_flush(&s, &e, id, cut) == 11 && s.fill == 300);
  for (unsigned i = 0; i < 3; i++)
    assert(push(cut + i * 1024, 2));
  cut += 3 * 1024 - 100;
  audio_splice_flush(&s, &e, id, cut);
  assert(s.active && s.fill == 200);
  assert(push(cut, 2));
  cut -= 1500;
  assert(audio_splice_flush(&s, &e, id, cut) == 3 && s.active);
  for (unsigned i = 0; i < 4; i++)
    assert(push(cut + i * 1024, 2));
  h = drain((9 * 1024 + 300 + 3 * 1024) / READ);
  assert(!h.silent && !h.wrong && h.change == first + 9 * 1024 + 300);
  stop();

  // A cut on a border needs nothing saved.
  fill_ring(first);
  assert(audio_splice_flush(&s, &e, id, first + 5 * 1024) == 15 && !s.active);
  stop();

  // Lost audio stays silent for exactly its own length.
  fill_ring(first);
  assert(push(end + 3000, 2) && push(end + 4024, 2) && push(end + 5048, 2));
  // The fades around it would round these tiny markers to zero.
  audio_timeline_set_gap_fade(false);
  h = drain((20 * 1024 + 5000) / READ);
  audio_timeline_set_gap_fade(true);
  assert(h.silent == 3000 && !h.wrong && h.change == end + 3000);
  stop();

  // A new epoch drops the block in hand. So does a jump past the ring.
  fill_ring(first);
  assert(push(end - 100, 2) && s.active);
  id = audio_engine_v2_begin_epoch(&e, 0);
  assert(push(777, 2) && !s.active);
  assert(audio_timeline_phase_blocked(&e.timeline, id, 778));
  stop();
  fill_ring(first);
  assert(push(end - 100, 2) && s.active);
  assert(!push(end - 300 * 1024 - 1, 2) && !s.active);
  stop();

  // Leftovers around a seek are not a join.
  fill_ring(first);
  e.scheduler.state = AUDIO_SCHED_PREROLL;
  assert(!push(end - 100, 2) && !s.count);
  assert(audio_splice_flush(&s, &e, id, end - 100) == 1 && !s.active);
  e.scheduler.state = AUDIO_SCHED_PAUSED;
  assert(push(end - 1124, 2) && s.active);
  stop();
}

// A lost frame while the stream is off the ring's grid: the hole straddles two
// blocks, so the ring is given its zeros as audio.
static void lost_frame(void) {
  const uint32_t first = 500000;
  start(first);
  fill_ring(first);
  const uint32_t end = first + 20 * 1024;
  audio_splice_flush(&s, &e, id, end);
  int16_t pcm[2 * READ];
  for (unsigned i = 0; i < 7; i++) {
    if (i == 2)
      continue;
    int16_t loud[2048];
    for (unsigned k = 0; k < 2048; k++)
      loud[k] = 20000;
    if (i == 3)
      audio_splice_fade(loud, 1024, 2, true); // as audio_stream.c does
    assert(
        audio_splice_push(&s, &e, id, end - 100 + i * 1024, loud, 1024, 2, 0));
  }
  int last = 20000, step = 0;
  unsigned zeros = 0;
  for (uint32_t at = end; at + READ <= end + 5 * 1024; at += READ) {
    size_t lost = 0;
    assert(audio_timeline_read(&e.timeline, id, at, pcm, READ, 2, true,
                               &lost) == READ);
    assert(lost == 0);
    for (unsigned i = 0; i < READ; i++) {
      const int v = pcm[2 * i];
      step = abs(v - last) > step ? abs(v - last) : step;
      zeros += v == 0;
      last = v;
    }
  }
  fprintf(stderr, "lost frame off the grid: %u zeros, largest step %d\n", zeros,
          step);
  assert(zeros == 1024 && step < 200);
  stop();
}

// The Mac on 2026-12-22, after a seek to 9 s before the end: the next track
// arrives when its start has played already, 176185 samples back.
static void late_track(unsigned frames_per_read, bool wrap) {
  const uint32_t first = wrap ? UINT32_MAX - 30000U : 210242754U;
  start(first);
  for (unsigned i = 0; i < 188; i++)
    assert(push(first + i * 1024, 1));
  const uint32_t end = first + 188 * 1024;
  const uint32_t track = end - 177209;
  heard_t h = {0};
  unsigned silent_run = 0;
  while ((int32_t)(read_rtp - track) < 4720)
    play(&h, &silent_run);
  assert(!h.change);
  uint32_t last = end - 1024, next = track;
  const uint32_t due = read_rtp;
  while ((int32_t)(read_rtp - end) < 20 * 1024) {
    for (unsigned k = 0; k < frames_per_read; k++) {
      if (audio_timeline_free_slots(&e.timeline) < 2)
        break;
      e.scheduler.cursor_rtp = read_rtp;
      const bool begins = audio_splice_track_start(&s, &e, last, next);
      assert(begins == (next == track));
      const audio_splice_cut_t cut = audio_splice_track_cut_at(
          &s, &e, id, next, begins, (int32_t)(next - last) > 0);
      last = next;
      next += 1024;
      if (cut == AUDIO_SPLICE_CUT_SKIP)
        continue;
      int16_t pcm[2048];
      for (unsigned i = 0; i < 1024; i++) {
        pcm[2 * i] = left(last + i);
        pcm[2 * i + 1] = 2;
      }
      if (cut != AUDIO_SPLICE_CUT_NONE) {
        assert(cut == AUDIO_SPLICE_CUT_INSIDE);
        audio_splice_track_cut(&s, &e, id, last, pcm, 1024, 2, true);
        for (unsigned i = 0; i < 1024; i++) {
          // Both tracks carry the same samples here: the mix keeps them whole.
          assert(abs(pcm[2 * i] - left(last + i)) <= 1);
          pcm[2 * i] = left(last + i), pcm[2 * i + 1] = 2;
        }
      }
      assert(audio_splice_push(&s, &e, id, last, pcm, 1024, 2, 0));
    }
    play(&h, &silent_run);
  }
  const int32_t kept = (int32_t)(h.change - due);
  fprintf(stderr, "late track, %u frames a read: old one kept %.0f ms\n",
          frames_per_read, kept / 44.1);
  assert(!h.silent && !h.wrong && h.change);
  assert(kept < (frames_per_read > 1 ? 11025 : 22050));
  assert(!s.late);
  stop();
}

int main(void) {
  late_track(3, false);
  late_track(3, true);
  late_track(1, false);
  lost_frame();
  recorded_steps();
  edges();
  fprintf(stderr, "audio splice ok\n");
  return 0;
}
