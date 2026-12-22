// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>

#include "fakes_timeline.h"
#include "audio_timeline.c"
#include "audio_trace.h"

static audio_timeline_t ring;
enum {
  limit = 60 * 44100,
  epoch = 12,
  stale_rtp = 28870993,
  anchor_rtp = 444073413,
  fresh_rtp = 444086637
};
static bool push(uint32_t rtp) {
  audio_timeline_reservation_t slot;
  int16_t *pcm;
  return audio_timeline_reserve(&ring, epoch, rtp, &slot, &pcm) &&
         !slot.duplicate && audio_timeline_commit(&ring, &slot);
}

static void fill(uint32_t first) {
  audio_timeline_clear(&ring);
  for (unsigned i = 0; i < 192; i++)
    assert(push(first + i * 1024));
  assert(audio_timeline_free_slots(&ring) == 0);
}

static void resume(uint32_t old, uint32_t anchor, uint32_t next) {
  // The decoder was asleep with a frame in hand when SETRATEANCHORTIME
  // released the full timeline. Replay the order from the 13 Dec journal.
  fill(old);
  assert(audio_timeline_trim_for_anchor(&ring, epoch, anchor, limit) == 192);
  assert(!push(old + 192 * 1024));
  assert(!push(old + 193 * 1024));
  assert(audio_timeline_count(&ring) == 0);
  assert(!audio_timeline_phase_blocked(&ring, epoch, next));
  for (int i = 0; i < 9; i++)
    assert(push(next + i * 1024));
  uint32_t start = 0;
  assert(
      audio_timeline_find_contiguous_from(&ring, epoch, next, 7938, 0, &start));
  assert(start == next);
}

int64_t fake_now_us = 1000000;

void audio_trace_start_stall(const audio_engine_v2_t *engine, int64_t now_us,
                             size_t blocks) {
  (void)engine;
  (void)now_us;
  (void)blocks;
  assert(false);
}

// Model a decoder that can run ahead. A zero timeout yields to the reader
// on backpressure. A refused reservation, by contrast, loses that block.
static void missing_block(unsigned rate, uint32_t first) {
  audio_engine_v2_t e;
  audio_format_t format = {.sample_rate = 44100, .channels = 2};
  assert(audio_engine_v2_init(&e, &format, 1024, 192) == ESP_OK);
  uint32_t id = audio_epoch_get(&e.epoch);
  assert(!audio_engine_v2_debug_drop_aac(&e, true));
  e.playing = true;
  e.scheduler.state = AUDIO_SCHED_PLAYING;
  int16_t pcm[2048] = {0};
  uint32_t next = first;
  for (unsigned i = 0; i < 192; ++i, next += 1024) {
    if (i == 5)
      assert(audio_engine_v2_debug_drop_aac(&e, true));
    assert(audio_engine_v2_push_pcm_wait(&e, id, next, pcm, 1024, 2, 0) ==
           (i != 5));
  }
  size_t total = 0;
  for (unsigned i = 0; i < 2000; ++i) {
    for (unsigned k = 0; k < rate; ++k) {
      uint64_t rejected = e.blocks_rejected;
      if (!audio_engine_v2_push_pcm_wait(&e, id, next, pcm, 1024, 2, 0) &&
          e.blocks_rejected == rejected)
        break;
      next += 1024;
    }
    size_t lost = 0;
    assert(audio_timeline_read(&e.timeline, id, first + i * 1024, pcm, 1024, 2,
                               true, &lost) == 1024);
    total += lost;
  }
  fprintf(stderr, "ring %ux: rejected=%llu concealed=%zu samples\n", rate,
          (unsigned long long)e.blocks_rejected, total);
  assert(!e.blocks_rejected && total == 1024);
  assert(audio_engine_v2_debug_drop_aac(&e, true));
  audio_engine_v2_set_playing(&e, false);
  assert(!e.debug_drop_epoch);
  audio_engine_v2_deinit(&e);
}

static void late_commit(void) {
  audio_timeline_clear(&ring);
  const uint32_t first = UINT32_MAX - 1023U;
  const uint32_t next = first + 192U * 1024;
  audio_timeline_reservation_t slot;
  int16_t *pcm;
  assert(audio_timeline_reserve(&ring, epoch, first, &slot, &pcm));
  assert(!audio_timeline_slot_reusable(&ring, epoch, next));
  assert(!audio_timeline_slot_reusable(&ring, epoch, next + 1));
  assert(push(0));
  int16_t out[706];
  size_t lost;
  for (unsigned i = 0; i < 3; i++) {
    assert(audio_timeline_read(&ring, epoch, first + i * 353, out, 353, 2, true,
                               &lost) == 353);
    assert(lost == (i == 2 ? 318 : 353));
  }
  assert(ring.playback_floor_rtp == 0);
  assert(!audio_timeline_slot_reusable(&ring, epoch, next));
  assert(audio_timeline_commit(&ring, &slot));
  ring.desc[0].reading = true;
  assert(!audio_timeline_slot_reusable(&ring, epoch, next));
  ring.desc[0].reading = false;
  assert(audio_timeline_slot_reusable(&ring, epoch, next));
  assert(push(next));
  assert(audio_timeline_slot_reusable(&ring, epoch, next));
  assert(!audio_timeline_slot_reusable(&ring, epoch, next + 192U * 1024));
  assert(audio_timeline_slot_reusable(&ring, epoch + 1, next + 1));
  audio_timeline_clear(&ring);
  assert(audio_timeline_slot_reusable(&ring, epoch, next + 1));
}

// A tone with blocks missing, read in uneven pieces across an RTP wrap.
static void gap_fade(uint32_t frame, bool enabled) {
  enum { blocks = 24, amp = 20000 };
  static int16_t in[blocks * 1024], out[2 * blocks * 1024];
  static const uint8_t lost_at[] = {3, 9, 10, 15, 17};
  audio_timeline_t t;
  assert(audio_timeline_init(&t, 192, frame) == ESP_OK);
  audio_timeline_set_gap_fade(enabled);
  const uint32_t first = 0U - 9U * frame;
  const size_t total = (size_t)blocks * frame;
  bool gone[blocks + 1] = {[blocks] = true};
  for (size_t i = 0; i < sizeof(lost_at); i++)
    gone[lost_at[i]] = true;
  for (size_t i = 0; i < total; i++)
    in[i] = (int16_t)lrint(amp * cos(2 * 3.14159265358979 * 440 * i / 44100));
  for (size_t b = 0; b < blocks; b++) {
    if (gone[b])
      continue;
    audio_timeline_reservation_t slot;
    int16_t *pcm;
    assert(audio_timeline_reserve(&t, epoch, first + b * frame, &slot, &pcm));
    for (size_t i = 0; i < frame; i++)
      pcm[2 * i] = pcm[2 * i + 1] = in[b * frame + i];
    assert(audio_timeline_commit(&t, &slot));
  }
  static const uint16_t sizes[] = {353, 1, 352, 7, 512};
  size_t missing = 0;
  for (size_t at = 0, i = 0; at < total; i++) {
    size_t n = sizes[i % 5], lost;
    if (n > total - at)
      n = total - at;
    assert(audio_timeline_read(&t, epoch, first + at, out + 2 * at, n, 2, true,
                               &lost) == n);
    missing += lost;
    at += n;
  }
  assert(missing == sizeof(lost_at) * frame);
  int worst = 0;
  for (size_t i = 0; i < total; i++) {
    const size_t b = i / frame, off = i % frame;
    assert(out[2 * i] == out[2 * i + 1]);
    if (gone[b]) {
      assert(out[2 * i] == 0);
    } else if (!enabled ||
               ((off >= AUDIO_GAP_FADE_FRAMES || b == 0 || !gone[b - 1]) &&
                (frame - off > AUDIO_GAP_FADE_FRAMES || !gone[b + 1]))) {
      assert(out[2 * i] == in[i]); // Away from a hole nothing changes.
    }
    if (i) {
      const int step = abs(out[2 * i] - out[2 * i - 2]);
      worst = step > worst ? step : worst;
    }
  }
  fprintf(stderr, "gap fade %d, %u-frame blocks: largest step %d\n", enabled,
          (unsigned)frame, worst);
  // The tone itself moves up to 1,254 a sample.
  assert(enabled ? worst < 1254 + amp / 128 + 2 : worst > 5000);

  // A new epoch starts at full level even right after a hole.
  audio_timeline_clear(&t);
  audio_timeline_reservation_t slot;
  int16_t *pcm;
  for (uint32_t b = 0; b < 2; b++) {
    assert(audio_timeline_reserve(&t, epoch + 1, b * frame, &slot, &pcm));
    pcm[0] = pcm[1] = amp;
    assert(audio_timeline_commit(&t, &slot));
  }
  assert(audio_timeline_read(&t, epoch + 1, 0, out, 1, 2, true, NULL) == 1);
  assert(out[0] == amp);
  audio_timeline_set_gap_fade(true);
  audio_timeline_deinit(&t);
}

// The next block is being written while this one is read, up to the read that
// needs it: no hole, no dip, wherever the reads fall.
static void writer_busy(uint32_t phase, uint32_t frames) {
  audio_timeline_t t = {0};
  assert(audio_timeline_init(&t, 8, 1024) == ESP_OK);
  audio_timeline_reservation_t r[2];
  int16_t *pcm = NULL, out[2 * 353];
  for (unsigned b = 0; b < 2; b++) {
    assert(audio_timeline_reserve(&t, 1, b * 1024, &r[b], &pcm));
    for (unsigned i = 0; i < 2048; i++)
      pcm[i] = 20000;
    if (b == 0)
      assert(audio_timeline_commit(&t, &r[b]));
  }
  bool written = false;
  for (uint32_t at = phase; at < 1100; at += frames) {
    if (!written && at + frames > 1024)
      written = audio_timeline_commit(&t, &r[1]);
    size_t lost = 0;
    assert(audio_timeline_read(&t, 1, at, out, frames, 2, true, &lost) ==
           frames);
    assert(lost == 0);
    for (unsigned i = 0; i < 2 * frames; i++)
      assert(out[i] == 20000);
  }
  audio_timeline_deinit(&t);
}

int main(void) {
  for (uint32_t frames = 351; frames <= 353; frames++)
    for (uint32_t phase = 0; phase < frames; phase++)
      writer_busy(phase, frames);
  gap_fade(1024, false);
  gap_fade(1024, true);
  gap_fade(352, false);
  gap_fade(352, true);
  missing_block(10, 0);
  missing_block(2, UINT32_MAX - 8123);
  assert(audio_timeline_init(&ring, 192, 1024) == ESP_OK);
  late_commit();
  resume(stale_rtp, anchor_rtp, fresh_rtp);
  resume(fresh_rtp, stale_rtp - 13224, stale_rtp);

  // The copy into PSRAM spans the trim. Recheck on publication.
  audio_timeline_clear(&ring);
  audio_timeline_reservation_t slot;
  int16_t *pcm;
  assert(audio_timeline_reserve(&ring, epoch, stale_rtp, &slot, &pcm));
  assert(audio_timeline_trim_for_anchor(&ring, epoch, anchor_rtp, limit) == 0);
  assert(!audio_timeline_commit(&ring, &slot));
  assert(audio_timeline_free_slots(&ring) == 192);
  assert(push(fresh_rtp));

  // Preserve the frame straddling a wrapped anchor and a valid iPhone fill
  // far beyond 10 seconds. An old guard must not constrain a later track.
  audio_timeline_clear(&ring);
  assert(push(UINT32_MAX - 1023U));
  assert(push(0));
  assert(audio_timeline_trim_for_anchor(&ring, epoch, 1, limit) == 1);
  assert(audio_timeline_count(&ring) == 1);
  assert(push(1024));
  assert(push(1024U * 4097 + 1024U));
  audio_timeline_clear(&ring);
  assert(audio_timeline_trim_for_anchor(&ring, epoch, UINT32_MAX - 200U,
                                        limit) == 0);
  assert(!push(UINT32_MAX - 1224U));
  assert(push(UINT32_MAX - 1223U));
  fill(500000);
  assert(audio_timeline_trim_for_anchor(&ring, epoch, 120, limit) == 0);
  assert(audio_timeline_count(&ring) == 192);
  audio_timeline_clear(&ring);
  assert(push(stale_rtp));

  // The second blocked run had an entire stale track queued behind
  // the first. Both must be rejected before the new position can enter.
  fill(619321230);
  assert(audio_timeline_trim_for_anchor(&ring, epoch, 908167334, limit) == 192);
  for (unsigned i = 192; i < 355; i++)
    assert(!push(619321230 + i * 1024));
  for (unsigned i = 0; i < 350; i++)
    assert(!push(3412495463U + i * 1024));
  assert(push(908180558));

  // Positive wrapped delta in the 14 Dec run. The old 79 blocks
  // appeared far ahead of the anchor and survived a one-sided trim.
  audio_timeline_clear(&ring);
  for (unsigned i = 0; i < 79; i++)
    assert(push(281020604 + i * 1024));
  assert(audio_timeline_trim_for_anchor(&ring, epoch, 2552516675U, limit) ==
         79);
  assert(push(2552516675U + 13224));

  // A long wait must not lock out late data beyond the original window.
  audio_timeline_clear(&ring);
  assert(audio_timeline_trim_for_anchor(&ring, epoch, 100, limit) == 0);
  audio_timeline_set_playback_floor(&ring, epoch, limit * 2);
  assert(push(limit * 2 + 10));

  // Legacy behavior for a live A/B comparison (trim without a gate).
  fill(stale_rtp);
  assert(audio_timeline_trim_before(&ring, epoch, anchor_rtp) == 192);
  assert(push(stale_rtp + 192 * 1024));
  assert(audio_timeline_phase_blocked(&ring, epoch, fresh_rtp));
  audio_timeline_deinit(&ring);
  puts("Timeline anchor tests passed");
  return 0;
}
