// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "audio_history_stats.h"
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/portmacro.h"
#include "freertos/semphr.h"

#define AUDIO_V2_MAX_CHANNELS 2
/* I2S render quantum. This is not a storage-block size. */
#define AUDIO_V2_BLOCK_SAMPLES 352
/* Largest storage block the slot pool is sized for. */
#define AUDIO_PCM_BLOCK_MAX_SAMPLES 1024
/* AirPlay 2 buffered AAC: one decoded AAC frame is exactly 1024 samples. */
#define AUDIO_TIMELINE_FRAME_SAMPLES 1024U
/* AirPlay 1 realtime ALAC: one decoded packet is 352 samples. */
#define AUDIO_TIMELINE_RT_FRAME_SAMPLES 352U
/* PCM budget, expressed as AAC frames: ~4.46 s at 44.1 kHz.  The slot count is
 * derived from this and the codec's frame length rather than fixed, so ALAC
 * gets the same seconds of depth out of the same pool (558 x 352).  It needs
 * them: latencyMin places playout 250 ms after the anchor, but the sender runs
 * ~2 s ahead of that, so a 192-slot ALAC ring overflows continuously. */
#define AUDIO_V2_TIMELINE_BLOCKS 192

// Separate from the 192 live slots. Only the renderer touches these samples.
#define AUDIO_HISTORY_FRAMES (44U * AUDIO_TIMELINE_FRAME_SAMPLES)

/* A missing block is silence; the audio fades out before it and back in after
 * it over this many frames (~3 ms), so its edges do not click. */
#define AUDIO_GAP_FADE_FRAMES 128U

typedef struct {
  int16_t *pcm; // Optional stereo PSRAM storage owned by the receiver.
  uint32_t generation;
  uint32_t end_rtp; // Exclusive end of a contiguous run of played samples.
  uint32_t frames;
  uint32_t next;
  uint32_t replay_frames; // Authorized suffix, starting at the resume anchor.
  bool discontinuity;
  bool count_replay;
  audio_history_stats_t stats;
} audio_history_t;

/* Slot metadata, kept separate from the PCM payload.
 *
 * Every lookup, contiguity scan and diagnostic pass walks descriptors only.
 * Interleaving them with the 4 KB PCM payloads turns a 192-entry scan into 192
 * PSRAM cache misses while a spinlock holds interrupts off on both cores.
 * Descriptors live in internal RAM and are 12 bytes each, so a full scan stays
 * within a few microseconds. */
typedef struct {
  /* READY/public slot visible to timeline readers. */
  bool used;
  /* Slot reserved by a producer while PCM is copied outside timeline.lock. */
  bool writing;
  /* Slot borrowed by the consumer while PCM is copied outside timeline.lock. */
  bool reading;
  uint32_t epoch;
  uint32_t rtp_start;
} audio_timeline_desc_t;

typedef struct {
  size_t count;
  bool has_oldest;
  bool has_newest;
  bool target_covered;
  bool has_next;
  uint32_t oldest_rtp;
  uint32_t newest_start_rtp;
  uint32_t newest_end_rtp;
  uint32_t covering_start_rtp;
  uint32_t covering_end_rtp;
  uint32_t next_rtp;
  uint32_t contiguous_samples;
} audio_timeline_diag_t;

typedef struct {
  /* Descriptors in internal RAM, PCM payloads in PSRAM. */
  audio_timeline_desc_t *desc;
  int16_t *pcm_pool;
  uint16_t count;
  uint16_t writing_count;
  uint16_t capacity;

  /* Samples per storage block: 1024 for AAC, 352 for ALAC.  Held at runtime
   * rather than as a constant because the two codecs use different frame
   * lengths and neither may be assumed to be a power of two. */
  uint32_t frame_samples;
  uint32_t slot_pcm_samples;

  /* Fixed at init.  `capacity` is pool_pcm_samples / slot_pcm_samples, and
   * `desc` is sized for the smallest frame the pool can be re-cut into. */
  size_t pool_pcm_samples;
  uint16_t max_capacity;

  /* RTP origin for direct circular addressing.  Frame starts are
   * `frame_samples` apart but may sit at any phase.  Addressing is relative to
   * this origin so the ring also remains sequential across 32-bit RTP wrap. */
  bool base_valid;
  uint32_t base_rtp;
  uint32_t base_epoch;

  /* O(1) reclamation watermark set when scheduler chooses a new read head.
   * READY blocks ending at/before this RTP may be recycled on ring collision.
   */
  bool playback_floor_valid;
  uint32_t playback_floor_rtp;
  uint32_t playback_floor_epoch;

  /* One-shot gate after a buffered immediate flush. Metadata, including
   * the gate, is protected by lock. Zero span disables it. */
  uint32_t seek_epoch;
  uint32_t seek_anchor;
  uint32_t seek_span;

  audio_history_t history;

  /* Gain around a hole, kept across reads.  Only the renderer touches it. */
  uint32_t gap_epoch;
  uint16_t gap_cut;

  /* Signalled by the consumer whenever a slot is released, so producers can
   * block instead of polling for space. */
  SemaphoreHandle_t space_available;

  portMUX_TYPE lock;
} audio_timeline_t;

/* Opaque producer reservation used to keep a slot private while PCM is copied
 * outside both the timeline metadata lock and the engine publish lock. */
typedef struct {
  uint16_t slot_index;
  bool valid;
  /* Existing READY block with the same epoch/RTP; no copy required. */
  bool duplicate;
} audio_timeline_reservation_t;

esp_err_t audio_timeline_init(audio_timeline_t *timeline, uint16_t capacity,
                              uint32_t frame_samples);
void audio_timeline_deinit(audio_timeline_t *timeline);
void audio_timeline_clear(audio_timeline_t *timeline);
/* clear() split in two so a caller that already holds a spinlock can drop the
 * blocks there and wake the producer after it leaves the critical section:
 * xSemaphoreGive() must not be called with interrupts disabled. */
void audio_timeline_clear_slots(audio_timeline_t *timeline);
void audio_timeline_signal_space(audio_timeline_t *timeline);
/* Re-cut the pool for another codec's frame length.  The PCM budget is fixed,
 * so the slot count moves inversely with the frame size and the depth in
 * seconds stays put.  Block addressing is derived from frame_samples, so
 * everything held is dropped. */
bool audio_timeline_set_frame_samples(audio_timeline_t *timeline,
                                      uint32_t frame_samples);
// Single stereo consumer. Save the outgoing prefix and position the
// existing history reader at target. Both buffers hold frames stereo pairs.
bool audio_timeline_prepare_overlap(audio_timeline_t *t, uint32_t epoch,
                                    uint32_t cursor, uint32_t target,
                                    uint32_t preroll, int16_t *old,
                                    int16_t *scratch, uint32_t frames);

size_t audio_timeline_count(audio_timeline_t *timeline);

// Storage must remain alive through all in-flight reads, even after disable.
void audio_timeline_set_history(audio_timeline_t *timeline, int16_t *pcm);
// Resume uses a matching same-epoch pause snapshot, separate from overlap.
bool audio_timeline_resume_history(audio_timeline_t *timeline, uint32_t epoch,
                                   uint32_t paused_rtp, uint32_t anchor_rtp,
                                   bool have_snapshot);
void audio_timeline_history_stats(audio_timeline_t *timeline,
                                  audio_history_stats_t *out);

/* Drop every READY block of `epoch` that extends past `rtp`, keeping earlier
 * blocks and the RTP origin intact.  This is the AirPlay 2 deferred
 * FLUSHBUFFERED primitive: the outgoing track plays out to the cut point while
 * the replacement content reuses the freed slots.  Returns blocks dropped. */
size_t audio_timeline_discard_from(audio_timeline_t *timeline, uint32_t epoch,
                                   uint32_t rtp);

/* Inverse of the above: drop every READY block of `epoch` that ends at or
 * before `rtp`, i.e. audio the playout position has already passed.  Returns
 * blocks dropped. */
size_t audio_timeline_trim_before(audio_timeline_t *timeline, uint32_t epoch,
                                  uint32_t rtp);

/* Trim stale PCM on both sides of a buffered seek and recheck in-flight
 * copies until the first matching block is published. */
size_t audio_timeline_trim_for_anchor(audio_timeline_t *timeline,
                                      uint32_t epoch, uint32_t rtp,
                                      uint32_t max_ahead);

/* Copy the READY block holding `rtp` and report where it starts. For the
 * producer only: nobody else writes a slot, so its PCM cannot change. */
bool audio_timeline_copy_block(audio_timeline_t *timeline, uint32_t epoch,
                               uint32_t rtp, int16_t *out, uint8_t channels,
                               uint32_t *start_rtp);

size_t audio_timeline_free_slots(audio_timeline_t *timeline);
/* Can this particular RTP be reserved (or accepted as a duplicate)?
 * A free slot elsewhere is not sufficient in a direct-mapped ring. */
bool audio_timeline_slot_reusable(audio_timeline_t *timeline, uint32_t epoch,
                                  uint32_t rtp_start);
bool audio_timeline_is_nearly_full(audio_timeline_t *timeline);

/* True when `rtp_start` cannot be addressed yet because it carries a different
 * RTP phase to the blocks already buffered for `epoch`.  The timeline holds one
 * phase per epoch, so a mid-stream phase change (a gapless track transition
 * whose RTP step is not a whole number of frames) can only be adopted once the
 * outgoing audio has drained.  Producers should wait rather than discard. */
bool audio_timeline_phase_blocked(audio_timeline_t *timeline, uint32_t epoch,
                                  uint32_t rtp_start);

void audio_timeline_set_playback_floor(audio_timeline_t *timeline,
                                       uint32_t epoch, uint32_t floor_rtp);

/* Block until the consumer releases a slot or the timeout expires.  Returns
 * true if space may now be available. */
bool audio_timeline_wait_for_space(audio_timeline_t *timeline,
                                   uint32_t timeout_ms);

bool audio_timeline_reserve(audio_timeline_t *timeline, uint32_t epoch,
                            uint32_t rtp_start,
                            audio_timeline_reservation_t *reservation,
                            int16_t **pcm_out);
bool audio_timeline_commit(audio_timeline_t *timeline,
                           audio_timeline_reservation_t *reservation);
void audio_timeline_cancel(audio_timeline_t *timeline,
                           audio_timeline_reservation_t *reservation);

bool audio_timeline_find_contiguous_from(audio_timeline_t *timeline,
                                         uint32_t epoch, uint32_t target_rtp,
                                         uint32_t required_samples,
                                         uint32_t max_future_samples,
                                         uint32_t *start_rtp);
// The nearest audio from target_rtp on, however far ahead. The search above
// covers one ring of positions, but a sender can skip more than that.
bool audio_timeline_find_next(audio_timeline_t *timeline, uint32_t epoch,
                              uint32_t target_rtp, uint32_t *start_rtp);
bool audio_timeline_has_playable_from(audio_timeline_t *timeline,
                                      uint32_t epoch, uint32_t target_rtp);
/* With `conceal_missing`, silence stands in for missing blocks and the audio
 * around them fades (see AUDIO_GAP_FADE_FRAMES). */
void audio_timeline_set_gap_fade(bool enabled);
bool audio_timeline_get_gap_fade(void);
size_t audio_timeline_read(audio_timeline_t *timeline, uint32_t epoch,
                           uint32_t start_rtp, int16_t *out,
                           size_t requested_samples, uint8_t channels,
                           bool conceal_missing, size_t *concealed_samples);

bool audio_timeline_get_diag(audio_timeline_t *timeline, uint32_t epoch,
                             uint32_t target_rtp,
                             audio_timeline_diag_t *diag_out);
