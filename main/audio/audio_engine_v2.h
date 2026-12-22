// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#include "audio_clock_map.h"
#include "audio_epoch.h"
#include "audio_playout_log.h"
#include "audio_receiver.h"
#include "audio_scheduler.h"
#include "audio_timeline.h"

#define AUDIO_START_STALL_US 3000000LL

typedef struct {
  audio_epoch_t epoch;
  audio_timeline_t timeline;
  audio_clock_map_t clock_map;
  audio_scheduler_t scheduler;
  audio_format_t format;
  bool initialized;
  bool playing;
  uint32_t debug_drop_epoch; // Zero unless a single AAC drop is armed.
  uint64_t blocks_inserted;
  uint64_t blocks_rejected;
  uint64_t concealed_samples;
  int64_t last_status_sample_us;
  audio_playout_log_t playout_log;
  uint64_t conceal_events;
  /* Conceal activity since the last status log, so the render path never has
   * to format a message itself. */
  uint64_t conceal_events_logged;
  uint32_t drift_servo_trims_logged;
  uint32_t last_conceal_gap_rtp;

  /* Per-epoch ingress/decode diagnostics. Atomic increments are used because
   * buffered RX, decoder worker and audio output run on different tasks. */
  uint64_t diag_rx_packets;
  uint64_t diag_gate_drops;
  uint64_t diag_enqueue_ok;
  uint64_t diag_enqueue_retries;
  uint64_t diag_queue_drops;
  uint64_t diag_dequeued;
  uint64_t diag_epoch_drops;
  uint64_t diag_decode_ok;
  uint64_t diag_decode_fail;
  uint64_t diag_pcm_inserted;
  /* Every render call, paused or not: shows whether output asks at all. */
  uint64_t render_calls;

  /* Startup watchdog. Armed by an epoch's first valid anchor and cleared as
   * soon as the scheduler reaches PLAYING; until then it reports every
   * START_STALL_REPEAT_US. It is diagnostic only and never changes
   * scheduler, timeline, RTP gate, decoder, or I2S behavior. */
  bool start_watchdog_armed;
  int64_t start_watchdog_anchor_us;
  int64_t start_watchdog_report_us;
  uint32_t start_watchdog_epoch;
  uint32_t start_watchdog_anchor_rtp;

  /* A receiver-chosen anchor may wait for its audio.  Guarded, like the
   * clock map it moves, by publish_lock. */
  bool late_start;           // This anchor may still be moved.
  bool late_waiting;         // Nothing has played from it yet.
  uint64_t late_original_ns; // Where the anchor was set.
  uint32_t late_hold_rtp;    // The first sample still to be heard.

  /* Short publication gate shared by epoch changes and PCM insertion. */
  portMUX_TYPE publish_lock;
} audio_engine_v2_t;

/* A consistent copy. Other tasks change the map while audio plays. */
audio_clock_map_t audio_engine_v2_clock_map(audio_engine_v2_t *engine);

esp_err_t audio_engine_v2_init(audio_engine_v2_t *engine,
                               const audio_format_t *format,
                               uint32_t frame_samples, uint16_t capacity);
void audio_engine_v2_deinit(audio_engine_v2_t *engine);
/* Probe knob: preroll for the next stream (20..1000 ms, default 180). */
void audio_engine_v2_set_preroll_ms(uint32_t ms);
uint32_t audio_engine_v2_get_preroll_ms(void);
uint32_t audio_engine_v2_begin_epoch(audio_engine_v2_t *engine, int64_t now_us);
void audio_engine_v2_set_format(audio_engine_v2_t *engine,
                                const audio_format_t *format);
/* Switch codecs on the shared slot pool.  Discards anything held, so call it
 * at stream start, before PCM for the new stream arrives. */
bool audio_engine_v2_set_frame_samples(audio_engine_v2_t *engine,
                                       uint32_t frame_samples);
bool audio_engine_v2_set_anchor(audio_engine_v2_t *engine, uint32_t anchor_rtp,
                                uint64_t anchor_network_ns,
                                int64_t playout_offset_ns);
// The anchor just set is our own choice, not the sender's: no other speaker
// plays by it. If its audio is overdue, hold the start until it arrives
// instead of letting the schedule run away from it. Never for a group.
void audio_engine_v2_allow_late_start(audio_engine_v2_t *engine);
// How far the current anchor has been moved. False without an anchor.
bool audio_engine_v2_anchor_shift(audio_engine_v2_t *engine, int64_t *shift_ns);
// seek_mode?late. Applies from the next render.
void audio_engine_v2_set_late_start(bool enabled);
bool audio_engine_v2_get_late_start(void);
// Invalidate the current clock map without discarding buffered PCM. Used when
// an anchor is known but the matching network clock has not locked yet.
void audio_engine_v2_wait_for_anchor(audio_engine_v2_t *engine, int64_t now_us);
void audio_engine_v2_set_playing(audio_engine_v2_t *engine, bool playing);
bool audio_engine_v2_debug_drop_aac(audio_engine_v2_t *engine, bool arm);
bool audio_engine_v2_is_nearly_full(audio_engine_v2_t *engine);
/* The RTP of the next frame to play, while the scheduler is playing.  Read
 * without a lock, so it can be a block out of date: the realtime receive task
 * only uses it to stop asking for packets that are already due. */
bool audio_engine_v2_play_cursor(const audio_engine_v2_t *engine,
                                 uint32_t *rtp);

/* AirPlay 2 deferred FLUSHBUFFERED.  Drops buffered PCM from `flush_rtp`
 * onwards while leaving earlier audio, the epoch and the clock map intact, so
 * the outgoing track plays out to the boundary and the replacement content
 * continues on the same timeline without waiting for a new anchor. */
size_t audio_engine_v2_deferred_flush(audio_engine_v2_t *engine, uint32_t epoch,
                                      uint32_t flush_rtp);

bool audio_engine_v2_push_pcm(audio_engine_v2_t *engine, uint32_t epoch,
                              uint32_t first_rtp, const int16_t *pcm,
                              size_t samples, uint8_t channels);

/* Buffered streams must never discard a decoded packet merely because the PCM
 * timeline is temporarily full.  This variant blocks until the consumer frees
 * a slot, aborting immediately if the stream epoch changes.  timeout_ms is a
 * hard bound: an unbounded wait would leave the decode task unresponsive to
 * teardown while a paused scheduler holds the timeline full. */
bool audio_engine_v2_push_pcm_wait(audio_engine_v2_t *engine, uint32_t epoch,
                                   uint32_t first_rtp, const int16_t *pcm,
                                   size_t samples, uint8_t channels,
                                   uint32_t timeout_ms);

size_t audio_engine_v2_render(audio_engine_v2_t *engine,
                              int64_t output_network_ns, const char *domain,
                              int16_t *out, size_t samples);
