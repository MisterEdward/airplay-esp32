// SPDX-License-Identifier: GPL-3.0-or-later
// Recorded iPhone RTP boundaries, synthetic signed stereo PCM. Use the actual
// buffered decode path, AAC mute, trace, blocking push and timeline reader.
#include "audio_receiver_internal.h"
#include "audio_trace.h"
#include "ptp_clock.h"
#include <assert.h>
#include <string.h>

enum { F = 1024, N = 192, Q = 353, SID = 19 };
static audio_receiver_state_t rx;
static audio_stream_t stream;
static audio_timeline_t *ring = &rx.engine_v2.timeline;
static uint32_t epoch, pos, boundary;
static bool enabled, fail_decode;
static unsigned waits, lost, low, overlap;
static int16_t input[2 * F], output[2 * F];
int64_t fake_now_us = 1000000;

const audio_stream_ops_t audio_stream_buffered_ops = {0};
const audio_stream_ops_t audio_stream_realtime_ops = {0};

void ptp_clock_get_stats(ptp_stats_t *s) {
  *s = (ptp_stats_t){0};
}

bool audio_receiver_get_splice(void) {
  return enabled;
}

bool audio_timing_take_deferred_flush(audio_timing_t *t, uint32_t rtp,
                                      uint32_t *until) {
  (void)rtp;
  (void)until;
  assert(!t->deferred_flush_pending);
  return false;
}

bool audio_decoder_is_aac(const audio_decoder_t *decoder) {
  return decoder == rx.decoder;
}

int audio_decoder_decode(audio_decoder_t *decoder, const uint8_t *src, size_t n,
                         int16_t *dst, size_t capacity,
                         audio_decode_info_t *info) {
  assert(decoder == rx.decoder && capacity >= F && n == sizeof(input));
  if (fail_decode) {
    fail_decode = false;
    info->aac_reset = true;
    return -1;
  }
  info->channels = 2;
  memcpy(dst, src, n);
  return F;
}

static int16_t tone(uint32_t rtp, int track) {
  return (int16_t)(1U + rtp * 73U % 9000U + track * 9500U);
}

static void check(unsigned i, uint32_t rtp, int track) {
  int16_t v = track < 0 ? 0 : tone(rtp, track);
  assert(output[2 * i] == v && output[2 * i + 1] == -v);
}

// A blocked producer gives the consumer one render quantum per retry.
// The decoder mutex itself never blocks. No hardware clocks or audio I/O.
int take_or_render(SemaphoreHandle_t sem, TickType_t ticks) {
  (void)ticks;
  if (sem == rx.decoder_mutex)
    return pdTRUE;
  assert(sem == ring->space_available && ++waits < 2000);
  size_t concealed = 0;
  assert(audio_timeline_read(ring, epoch, pos, output, Q, 2, true,
                             &concealed) == Q);
  for (unsigned i = 0; i < Q; ++i) {
    bool fresh = (int32_t)(pos + i - boundary) >= 0;
    if (i >= Q - concealed) {
      check(i, pos + i, -1);
    } else {
      overlap += fresh && !enabled;
      check(i, pos + i, enabled && fresh ? 1 : 0);
    }
  }
  pos += Q;
  lost += concealed;
  if (ring->count < low)
    low = ring->count;
  fake_now_us += 8005;
  return pdTRUE;
}

static void begin(bool mode, unsigned capacity) {
  enabled = mode;
  rx = (audio_receiver_state_t){0};
  stream.format = (audio_format_t){.sample_rate = 44100, .channels = 2};
  rx.stream = &stream;
  rx.decoder_mutex = &stream;
  rx.decoder = (audio_decoder_t *)&stream;
  assert(audio_buffer_init(&rx.buffer) == ESP_OK);
  assert(audio_engine_v2_init(&rx.engine_v2, &stream.format, F, capacity) ==
         ESP_OK);
  rx.engine_v2_ready = true;
  epoch = audio_engine_v2_begin_epoch(&rx.engine_v2, fake_now_us);
  rx.engine_v2.scheduler.state = AUDIO_SCHED_PLAYING;
  audio_trace_setup(SID, fake_now_us, true);
  audio_trace_epoch(epoch);
  waits = lost = overlap = 0;
  low = capacity;
}

static void end(void) {
  audio_engine_v2_deinit(&rx.engine_v2);
  audio_buffer_deinit(&rx.buffer);
}

static void send_pcm(uint32_t rtp, int track) {
  for (unsigned i = 0; i < F; ++i) {
    input[2 * i] = tone(rtp + i, track);
    input[2 * i + 1] = -input[2 * i];
  }
  audio_encoded_packet_t p = {.epoch = epoch,
                              .rtp_timestamp = rtp,
                              .payload = (const uint8_t *)input,
                              .payload_len = sizeof(input)};
  bool success = !fail_decode;
  assert(audio_stream_decode_encoded_packet(&rx, &p) == success);
}

static void read_slot(uint32_t first) {
  size_t concealed = 0;
  assert(audio_timeline_read(ring, epoch, first, output, F, 2, false,
                             &concealed) == F);
  assert(!concealed);
}

static void replay(bool mode, uint32_t cut, unsigned step, unsigned hole) {
  begin(mode, N);
  boundary = cut;
  uint32_t base = cut - (N - 1) * F - step;
  pos = base + (N * F + hole) % Q;
  audio_trace_track_boundary(SID, cut + 112035);
  audio_trace_track_boundary(SID, cut);
  audio_trace_track_boundary(SID + 1, cut - 7);
  for (unsigned i = 0; i < N; ++i)
    send_pcm(base + i * F, 0);
  assert(ring->count == N - mode);
  send_pcm(cut, 1);
  unsigned blocked = waits;
  if (mode) {
    assert(!blocked && ring->count == N);
    for (unsigned i = 1; i < N + 5; ++i)
      send_pcm(cut + i * F, 1);
    assert((int32_t)(pos - cut) > 2 * F);
    assert(low == N - 1 && !lost && !overlap);
  } else {
    assert(blocked == 557 && low == 0 && lost == hole && overlap == F - step);
    send_pcm(cut + F, 1);
    send_pcm(cut + 2 * F, 1);
    for (unsigned i = 0; i < 3; ++i) {
      read_slot(cut + i * F);
      for (unsigned j = 0; j < F; ++j)
        check(j, cut + i * F + j, i < 2 ? -1 : 1);
    }
  }
  printf("splice=%d step=%u cut=%" PRIu32
         " blocked=%u min=%u overlap=%u concealed=%u\n",
         mode, step, cut, blocked, low, overlap, lost);
  end();
}

// Confirm a second cut in a partially assembled block, including cuts on
// either side of the old grid boundary and exactly back on that grid.
static void pair(uint32_t base, unsigned step, unsigned next_step) {
  begin(true, 10);
  uint32_t first = base + step, second = first + F + next_step;
  audio_trace_track_boundary(SID, first);
  audio_trace_pause();
  send_pcm(base, 0);
  send_pcm(first, 1);
  audio_trace_track_boundary(SID, second);
  send_pcm(first + F, 1);
  for (unsigned i = 0; i < 4; ++i)
    send_pcm(second + i * F, 2);
  unsigned count = second - base + 4 * F;
  assert(ring->count == count / F && rx.splice.held == count % F);
  for (unsigned i = 0; i < count; ++i) {
    if (i % F == 0) {
      if (i + F <= count)
        read_slot(base + i);
      else
        memcpy(output, rx.buffer.decode_buffer + 2 * AUDIO_SPLICE_SCRATCH,
               2 * (count - i) * sizeof(*output));
    }
    check(i % F, base + i, i < step ? 0 : (i < second - base ? 1 : 2));
  }
  assert(!waits);
  end();
}

static void check_slot(uint32_t rtp, int track) {
  read_slot(rtp);
  for (unsigned j = 0; j < F; ++j)
    check(j, rtp + j, track);
}

static void safeguards(void) {
  begin(true, 12);
  audio_trace_track_boundary(SID, 305);
  send_pcm(0, 0);
  assert(!ring->count);
  // Continued on the old track despite the announcement.
  send_pcm(F, 0);
  check_slot(0, 0);
  check_slot(F, 0);
  // A real whole packet loss is a hole, not an AAC restart.
  send_pcm(3 * F, 0);
  check_slot(3 * F, 0);
  // A codec reset after an error still primes two packets.
  fail_decode = true;
  send_pcm(4 * F, 0);
  for (unsigned i = 5; i <= 7; ++i) {
    send_pcm(i * F, 0);
    check_slot(i * F, i < 7 ? -1 : 0);
  }
  // An immediate flush invalidates private PCM and latches the new mode.
  audio_trace_track_boundary(SID, 8 * F + 101);
  send_pcm(8 * F, 0);
  enabled = false;
  send_pcm(8 * F + 101, 1);
  assert(rx.splice.enabled && rx.splice.held == 101);
  audio_trace_track_boundary(SID, 430);
  epoch = audio_engine_v2_begin_epoch(&rx.engine_v2, fake_now_us);
  audio_trace_epoch(epoch);
  assert(!audio_trace_take_track_cut(epoch, 0));
  for (unsigned i = 0; i < 3; ++i) {
    send_pcm(i * F, 2);
    check_slot(i * F, i < 2 ? -1 : 2);
  }
  assert(!rx.splice.enabled && !rx.splice.held);
  // Change mode halfway through a legacy mute. The new epoch must not
  // inherit the remaining block, even when the codec stays open.
  send_pcm(4 * F, 2);
  check_slot(4 * F, -1);
  assert(rx.aac_prime_left == 1);
  enabled = true;
  epoch = audio_engine_v2_begin_epoch(&rx.engine_v2, fake_now_us);
  audio_trace_epoch(epoch);
  send_pcm(5 * F, 0);
  check_slot(5 * F, 0);
  end();

  begin(true, 12);
  audio_trace_track_boundary(SID, 222);
  send_pcm(0, 0);
  send_pcm(222, 1);
  // Lose exactly one packet on the new phase. Keep every received sample
  // on its correct RTP and place silence only in the missing interval.
  send_pcm(222 + 2 * F, 1);
  send_pcm(222 + 3 * F, 1);
  for (unsigned i = 0; i < 4 * F; ++i) {
    if (i % F == 0)
      read_slot(i);
    bool hole = i >= 222 + F && i < 222 + 2 * F;
    check(i % F, i, hole ? -1 : (i < 222 ? 0 : 1));
  }
  // A contiguous epoch does not imply a restarted AAC decoder.
  epoch = audio_engine_v2_begin_epoch(&rx.engine_v2, fake_now_us);
  audio_trace_epoch(epoch);
  send_pcm(222 + 4 * F, 2);
  check_slot(222 + 4 * F, 2);
  // Even a seek leaves the codec open. Only an actual reopen primes it.
  epoch = audio_engine_v2_begin_epoch(&rx.engine_v2, fake_now_us);
  audio_trace_epoch(epoch);
  for (unsigned i = 0; i < 3; ++i) {
    send_pcm(i * F, 2);
    check_slot(i * F, 2);
  }
  rx.aac_reopened = true;
  for (unsigned i = 3; i < 6; ++i) {
    send_pcm(i * F, 2);
    check_slot(i * F, i < 5 ? -1 : 2);
  }
  end();
}

int main(void) {
  for (int i = 0; i < 2; ++i) {
    replay(i, 2183922324U, 222, 81);
    replay(i, 4191360637U, 778, 205);
    replay(i, 2212080174U, 922, 271);
  }
  for (unsigned k = 1; k <= F; ++k) {
    pair(41000, k, k);
    pair(UINT32_MAX - F - 7, k, F + 1 - k);
    pair(UINT32_MAX - k + 1, k, k == F ? F : F - k);
  }
  safeguards();
  puts("Track splice tests passed (3072 consecutive pairs and safeguards)");
  return 0;
}
