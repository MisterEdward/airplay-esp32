// SPDX-License-Identifier: GPL-3.0-or-later
// A solo seek whose data came 5.4 s after the local anchor, recorded on the
// board on 2026-12-21 (sid 33), through the real engine and ring.
#include <assert.h>
#include <stdio.h>

#include "fakes_timeline.h"
#include "audio_timeline.c"
#include "audio_engine_v2.h"
#include "audio_trace.h"

enum { READ = 352, RATE = 44100 };

int64_t fake_now_us;

void audio_trace_start_stall(const audio_engine_v2_t *engine, int64_t now_us,
                             size_t blocks) {
  (void)engine;
  (void)now_us;
  (void)blocks;
}

typedef struct {
  double from_ms, to_ms; // Arrival of the first and the last block.
  uint32_t rtp;
  unsigned blocks;
} burst_t;

typedef struct {
  double start_ms;    // First sample heard, after the anchor command.
  uint32_t first;     // Its RTP.
  double silent_ms;   // Silence between the first sample and the end.
  double skipped_ms;  // Audio that arrived and was never heard.
  double lag_ms;      // Final distance behind the original anchor.
  unsigned backwards; // Samples out of order.
} heard_t;

static audio_engine_v2_t e;

static int16_t left(uint32_t rtp) {
  return (int16_t)(rtp % 30011 + 1);
}

// The anchor is due 149 ms after the command, at `anchor`.
static heard_t run(bool local, uint32_t anchor, const burst_t *b, size_t bursts,
                   double end_ms) {
  const audio_format_t format = {.sample_rate = RATE, .channels = 2};
  const int64_t base_ns = 225493998506898LL; // From the log.
  const uint64_t due_ns = (uint64_t)base_ns + 149000000U;
  heard_t h = {.start_ms = -1};
  fake_now_us = 1000000;
  assert(audio_engine_v2_init(&e, &format, 1024, 192) == ESP_OK);
  const uint32_t id = audio_engine_v2_begin_epoch(&e, fake_now_us);
  assert(audio_engine_v2_set_anchor(&e, anchor, due_ns, 0));
  if (local)
    audio_engine_v2_allow_late_start(&e);
  audio_engine_v2_set_playing(&e, true);

  size_t burst = 0;
  unsigned sent = 0;
  uint64_t arrived = 0, heard = 0;
  uint32_t last = 0;
  for (uint64_t frame = 0;; frame += READ) {
    const double now_ms = frame * 1000.0 / RATE;
    if (now_ms >= end_ms)
      break;
    fake_now_us = 1000000 + (int64_t)(now_ms * 1000);
    while (burst < bursts) {
      const burst_t *k = &b[burst];
      const double at = k->from_ms + (k->to_ms - k->from_ms) * sent / k->blocks;
      if (at > now_ms)
        break;
      int16_t pcm[2048];
      const uint32_t rtp = k->rtp + sent * 1024;
      for (unsigned i = 0; i < 1024; i++)
        pcm[2 * i] = pcm[2 * i + 1] = left(rtp + i);
      if (!audio_engine_v2_push_pcm_wait(&e, id, rtp, pcm, 1024, 2, 0))
        break; // Backpressure.
      arrived += 1024;
      if (++sent == k->blocks) {
        sent = 0;
        burst++;
      }
    }
    int16_t out[2 * READ];
    const int64_t at_ns = base_ns + (int64_t)(frame * 1000000000ULL / RATE);
    assert(audio_engine_v2_render(&e, at_ns, "ptp", out, READ) == READ);
    if (e.scheduler.state != AUDIO_SCHED_PLAYING) {
      if (h.start_ms >= 0)
        h.silent_ms += READ * 1000.0 / RATE;
      continue;
    }
    // The servo may trim one sample a second, so match around the cursor.
    unsigned silent = 0;
    for (unsigned i = 0; i < READ; i++)
      silent += out[2 * i] == 0;
    if (h.start_ms < 0 && silent < READ) {
      h.start_ms = now_ms;
      h.first = e.scheduler.cursor_rtp - READ;
      last = h.first;
      assert(out[0] == left(h.first));
    }
    h.silent_ms += silent * 1000.0 / RATE;
    heard += READ - silent;
    h.backwards += (int32_t)(e.scheduler.cursor_rtp - last) < 0;
    last = e.scheduler.cursor_rtp;
  }
  const uint64_t held = audio_timeline_count(&e.timeline) * 1024;
  h.skipped_ms = ((double)arrived - (double)heard - (double)held) * 1000 / RATE;
  int64_t shift = 0;
  if (audio_engine_v2_anchor_shift(&e, &shift))
    h.lag_ms = shift / 1e6;
  audio_engine_v2_deinit(&e);
  return h;
}

static heard_t show(const char *name, bool local, uint32_t anchor,
                    const burst_t *b, size_t n, double end_ms) {
  const heard_t h = run(local, anchor, b, n, end_ms);
  fprintf(stderr,
          "%-22s %s start=%6.0f ms first=%+8d silent=%5.0f skipped=%6.0f "
          "lag=%5.0f\n",
          name, local ? "new" : "old", h.start_ms, (int32_t)(h.first - anchor),
          h.silent_ms, h.skipped_ms, h.lag_ms);
  assert(h.backwards == 0);
  assert(h.start_ms >= 0); // nothing below may pass on a start that never came
  return h;
}

#define RUN(name, local, anchor, b, end) \
  show(name, local, anchor, b, sizeof(b) / sizeof((b)[0]), end)

// Mac realtime starts on record. The sender's first packet is due ~2 s after
// it is sent, so the fallback is long due when the schedule comes near it.
// `early` is how far ahead of the schedule the start took that packet.
static void realtime(uint32_t anchor, uint32_t first, uint32_t early) {
  const audio_format_t format = {.sample_rate = RATE, .channels = 2};
  const int64_t base_ns = 70343539476879LL;
  fake_now_us = 1000000;
  assert(audio_engine_v2_init(&e, &format, 352, 512) == ESP_OK);
  const uint32_t id = audio_engine_v2_begin_epoch(&e, fake_now_us);
  // Phase of the render blocks as recorded: one falls `early` before `first`.
  const uint32_t phase = (first - anchor + 11025 - early) % READ;
  assert(audio_engine_v2_set_anchor(&e, anchor, (uint64_t)base_ns, 250000000));
  audio_engine_v2_set_playing(&e, true);
  int16_t pcm[2 * READ];
  for (unsigned b = 0; b < 250; b++) {
    for (unsigned i = 0; i < READ; i++)
      pcm[2 * i] = pcm[2 * i + 1] = left(first + b * READ + i);
    assert(audio_engine_v2_push_pcm(&e, id, first + b * READ, pcm, READ, 2));
  }
  for (uint64_t frame = phase; e.scheduler.state != AUDIO_SCHED_PLAYING;
       frame += READ) {
    assert(frame < 3 * RATE);
    fake_now_us = 1000000 + (int64_t)(frame * 1000000 / RATE);
    const int64_t at_ns =
        base_ns + (int64_t)((frame * 1000000000ULL + RATE - 1) / RATE);
    assert(audio_engine_v2_render(&e, at_ns, "ptp", pcm, READ) == READ);
  }
  const int32_t ahead =
      (int32_t)(e.scheduler.cursor_rtp - READ - e.scheduler.wanted_rtp);
  fprintf(stderr, "realtime: recorded %u samples early, now %d\n", early,
          (int)ahead);
  assert(ahead == 0 && pcm[0] == left(e.scheduler.wanted_rtp));
  assert(e.scheduler.wanted_rtp - first < READ);
  audio_engine_v2_deinit(&e);
}

int main(void) {
  realtime(2954224741U, 2954314392U, 317);
  realtime(3614372078U, 3614469007U, 110);
  realtime(62441867U, 62538537U, 213);
  realtime(2935635433U, 2935732306U, 300);
  realtime(4058488010U, 4058584685U, 325);
  // Times count from the anchor command at 3745526.
  enum { seek = 1275629100U };
  static const burst_t recorded[] = {{5560, 7930, 1275629059U, 82},
                                     {7930, 8000, 1275776515U, 11},
                                     {8000, 13010, 1275824643U, 267},
                                     {13010, 16945, 1276098051U, 430}};
  heard_t old = RUN("recorded", false, seek, recorded, 20000);
  heard_t now = RUN("recorded", true, seek, recorded, 20000);
  assert(old.start_ms > 10000);
  assert(now.start_ms < 5900 && now.first == seek);
  assert(now.silent_ms < 700 && now.skipped_ms < 500);

  // An ordinary start is the same to the sample, as is one a little late.
  static const burst_t ordinary[] = {{20, 120, 1275629059U, 192},
                                     {120, 8000, 1275825667U, 300}};
  static const burst_t little[] = {{200, 260, 1275629059U, 192},
                                   {260, 8000, 1275825667U, 300}};
  old = RUN("ordinary", false, seek, ordinary, 6000);
  now = RUN("ordinary", true, seek, ordinary, 6000);
  assert(!memcmp(&old, &now, sizeof(old)) && now.lag_ms == 0);
  old = RUN("80 ms late", false, seek, little, 6000);
  now = RUN("80 ms late", true, seek, little, 6000);
  assert(!memcmp(&old, &now, sizeof(old)) && now.lag_ms == 0);

  // One packet in time, then the link stalls.
  static const burst_t split[] = {{20, 40, 1275629059U, 3},
                                  {5000, 5300, 1275632131U, 192},
                                  {5300, 12000, 1275828739U, 300}};
  now = RUN("stall after 3 packets", true, seek, split, 9000);
  assert(now.start_ms < 5200 && now.first == seek && now.silent_ms == 0);

  // The sender itself skipped what is overdue, or nearly: no lag past a render
  // block.
  static const burst_t ahead[] = {{3000, 3300, 1275629059U + 147U * 1024, 192},
                                  {3300, 9000, 1275629059U + 339U * 1024, 300}};
  now = RUN("sender skipped ahead", true, seek, ahead, 8000);
  assert(now.lag_ms < 10 && now.start_ms < 3700 && now.silent_ms == 0);

  // A single packet and then a hole must not hold the start for good.
  static const burst_t lone[] = {{3000, 3001, 1275629059U, 1},
                                 {3001, 3300, 1275629059U + 40U * 1024, 192},
                                 {3300, 9000, 1275629059U + 232U * 1024, 300}};
  now = RUN("lone packet", true, seek, lone, 8000);
  assert(now.start_ms >= 3000 && now.start_ms < 3300 && now.silent_ms == 0);
  static const burst_t lone_far[] = {
      {3000, 3001, 1275629059U, 1},
      {3001, 3300, 1275629059U + 195U * 1024, 192},
      {3300, 14000, 1275629059U + 387U * 1024, 300}};
  now = RUN("lone packet, far", true, seek, lone_far, 12000);
  assert(now.start_ms >= 3000 && now.start_ms < 4800 && now.silent_ms == 0);

  // Late across the 32-bit wrap.
  static const burst_t wrap[] = {{4000, 4300, UINT32_MAX - 2047U, 192},
                                 {4300, 12000, 192U * 1024 - 2048U, 300}};
  now = RUN("wrap", true, UINT32_MAX - 1999U, wrap, 9000);
  assert(now.first == UINT32_MAX - 1999U && now.start_ms < 4200 &&
         now.silent_ms == 0);

  // The sender skipped more than the ring holds (192 blocks), also when the
  // first piece is a lone packet, and across the wrap.
  static const uint32_t anchors[] = {seek, UINT32_MAX - 300000U};
  for (unsigned a = 0; a < 2; a++) {
    for (unsigned skip = 191; skip <= 400; skip += skip < 194 ? 1 : 103) {
      const burst_t far[] = {
          {6000, 6300, anchors[a] + skip * 1024, 192},
          {6300, 14000, anchors[a] + (skip + 192) * 1024, 500}};
      now = RUN("skipped past the ring", true, anchors[a], far, 12000);
      assert(now.first == anchors[a] + skip * 1024);
      // At once if it is overdue, on its own time if it is not yet.
      const double due = 149 + skip * 1024 * 1000.0 / RATE;
      const double from = due > 6000 ? due : 6000;
      assert(now.start_ms > from - 1 && now.start_ms < from + 100);
      assert(now.silent_ms == 0);
    }
  }
  static const burst_t far_lone[] = {{6000, 6001, seek + 200U * 1024, 1},
                                     {6001, 6300, seek + 450U * 1024, 192},
                                     {6300, 14000, seek + 642U * 1024, 500}};
  now = RUN("lone, then far", true, seek, far_lone, 12000);
  assert(now.first == seek + 450U * 1024 && now.start_ms < 10650 &&
         now.silent_ms == 0);

  puts("Late and realtime start tests passed");
  return 0;
}
