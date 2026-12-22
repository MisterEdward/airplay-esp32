// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include "audio_timeline.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/task.h"

static const char *TAG = "audio_timeline";

static inline int32_t rtp_diff(uint32_t a, uint32_t b) {
  return (int32_t)(a - b);
}

static void reset_history(audio_history_t *h) {
  h->generation++;
  h->frames = 0;
  h->next = 0;
  h->replay_frames = 0;
  h->discontinuity = false;
  h->count_replay = false;
}

void audio_timeline_set_history(audio_timeline_t *t, int16_t *pcm) {
  portENTER_CRITICAL(&t->lock);
  if (t->history.pcm != pcm) {
    reset_history(&t->history);
    t->history.pcm = pcm;
  }
  portEXIT_CRITICAL(&t->lock);
}

void audio_timeline_history_stats(audio_timeline_t *t,
                                  audio_history_stats_t *out) {
  portENTER_CRITICAL(&t->lock);
  *out = t->history.stats;
  portEXIT_CRITICAL(&t->lock);
}

bool audio_timeline_resume_history(audio_timeline_t *t, uint32_t epoch,
                                   uint32_t paused_rtp, uint32_t anchor_rtp,
                                   bool have_snapshot) {
  portENTER_CRITICAL(&t->lock);
  audio_history_t *h = &t->history;
  // Normally the pause cursor is exactly end_rtp. A second pause during
  // replay can still be inside the retained interval. Unsigned subtraction
  // handles RTP wrap and puts future or expired anchors outside the window.
  uint32_t past = h->end_rtp - anchor_rtp;
  bool same_epoch = t->base_valid && t->base_epoch == epoch;
  bool matches = have_snapshot && h->end_rtp - paused_rtp <= h->replay_frames;
  bool armed = same_epoch && matches && past && past <= h->frames;
  if (same_epoch && have_snapshot && h->pcm)
    h->replay_frames = armed ? past : 0;

  audio_history_stats_t *s = &h->stats;
  // When the window is empty the pause cursor is the only known reference.
  int32_t requested = rtp_diff(h->frames ? h->end_rtp : paused_rtp, anchor_rtp);
  s->past_frames =
      (h->frames || have_snapshot) && requested > 0 ? (uint32_t)requested : 0;
  s->available_frames = h->frames;
  s->served_frames = 0;
  if (!h->pcm) {
    s->last = "disabled";
    s->miss_disabled++;
  } else if (!same_epoch) {
    s->last = "epoch";
    s->miss_epoch++;
  } else if (armed) {
    s->last = "armed";
    s->armed++;
  } else if (!have_snapshot || (h->frames && !matches)) {
    s->last = "snapshot";
    s->miss_snapshot++;
  } else if (h->discontinuity && s->past_frames > h->frames) {
    s->last = "discontinuity";
    s->miss_discontinuity++;
  } else {
    s->last = "window";
    s->miss_window++;
  }
  h->discontinuity = false;
  h->count_replay = armed;
  audio_history_stats_t decision = *s;
  portEXIT_CRITICAL(&t->lock);
  ESP_LOGI(TAG,
           "history: epoch=%" PRIu32 " result=%s past=%" PRIu32
           " available=%" PRIu32,
           epoch, decision.last, decision.past_frames,
           decision.available_frames);
  return armed;
}

// Called with the timeline locked. History never counts as lead or keeps
// the old phase alive. Only the exact requested RTP can enter this window.
static uint32_t history_available(const audio_timeline_t *t, uint32_t epoch,
                                  uint32_t cursor) {
  const audio_history_t *h = &t->history;
  if (!h->replay_frames || !t->base_valid || t->base_epoch != epoch)
    return 0;
  uint32_t behind = h->end_rtp - cursor;
  return behind <= h->replay_frames ? behind : 0;
}

static inline int16_t *slot_pcm(const audio_timeline_t *t, uint16_t index) {
  return &t->pcm_pool[(size_t)index * t->slot_pcm_samples];
}

/* Each valid frame start advances by exactly `frame_samples` RTP samples, so
 * every start in an epoch shares one phase relative to base_rtp.  Physical
 * ring addressing is relative to base_rtp so it stays sequential across RTP
 * wrap.  ALAC's 352-sample frame is not a power of two, so this is real
 * division rather than a mask. */
static inline uint16_t slot_index_for_start(const audio_timeline_t *t,
                                            uint32_t block_start) {
  /* rtp_diff() gives the short signed distance across 32-bit RTP wrap.  Every
   * valid frame start has the same phase, so the distance is an exact multiple
   * of frame_samples.  Normalize negative (out-of-order older) frames into the
   * ring. */
  const int32_t delta_samples = rtp_diff(block_start, t->base_rtp);
  const int32_t delta_blocks = delta_samples / (int32_t)t->frame_samples;
  int32_t index = delta_blocks % (int32_t)t->capacity;
  if (index < 0) {
    index += t->capacity;
  }
  return (uint16_t)index;
}

/* Round `cursor` down to the start of the frame containing it.  C division
 * truncates toward zero, so negative distances need an explicit floor step;
 * the multiply back is done unsigned so it wraps modulo 2^32 like RTP does. */
static inline uint32_t block_start_for_cursor(const audio_timeline_t *t,
                                              uint32_t cursor) {
  const int32_t frame = (int32_t)t->frame_samples;
  const int32_t delta = rtp_diff(cursor, t->base_rtp);
  int32_t blocks = delta / frame;
  if (delta % frame != 0 && delta < 0) {
    blocks--;
  }
  return t->base_rtp + (uint32_t)blocks * t->frame_samples;
}

static inline bool desc_ready_exact(const audio_timeline_desc_t *desc,
                                    uint32_t epoch, uint32_t start) {
  return desc->used && !desc->writing && desc->epoch == epoch &&
         desc->rtp_start == start;
}

/* Returns the descriptor index of the READY block whose exact start is
 * `start`, or UINT16_MAX when there is none. */
static uint16_t ready_index_for_start(const audio_timeline_t *t, uint32_t epoch,
                                      uint32_t start) {
  const uint16_t index = slot_index_for_start(t, start);
  return desc_ready_exact(&t->desc[index], epoch, start) ? index : UINT16_MAX;
}

static bool ensure_base_locked(audio_timeline_t *t, uint32_t epoch,
                               uint32_t frame_start) {
  if (!t->base_valid || t->base_epoch != epoch) {
    reset_history(&t->history);
    t->base_valid = true;
    t->base_epoch = epoch;
    t->base_rtp = frame_start;
    return true;
  }
  /* All frame starts in one epoch must share the same phase. */
  if (rtp_diff(frame_start, t->base_rtp) % (int32_t)t->frame_samples == 0) {
    return true;
  }
  /* A gapless track change can shift RTP phase without ending the epoch: the
   * sender simply steps by a value that is not a whole number of frames.  Once
   * the ring is empty no descriptor is addressed relative to the old base, so
   * adopt the new phase instead of rejecting every write for the rest of the
   * epoch.  While blocks are still outstanding the old phase must stand, so
   * the new track only lands after the outgoing one has played out. */
  if (t->count == 0U && t->writing_count == 0U) {
    reset_history(&t->history);
    t->base_rtp = frame_start;
    return true;
  }
  return false;
}

/* Find the READY block covering target, or the first READY block after it.
 * Returns the sample position to start at: target when covered, otherwise the
 * next block's first RTP.  At most one physical ring revolution is searched. */
static bool find_covering_or_next_locked(audio_timeline_t *t, uint32_t epoch,
                                         uint32_t target, uint32_t *start_out) {
  if (history_available(t, epoch, target)) {
    *start_out = target;
    return true;
  }
  if (!t->base_valid || t->base_epoch != epoch || t->count == 0U) {
    return false;
  }

  uint32_t block_start = block_start_for_cursor(t, target);
  if (ready_index_for_start(t, epoch, block_start) != UINT16_MAX &&
      rtp_diff(target, block_start) >= 0 &&
      rtp_diff(block_start + t->frame_samples, target) > 0) {
    *start_out = target;
    return true;
  }

  uint32_t next = block_start + t->frame_samples;
  for (uint16_t i = 0; i < t->capacity; ++i, next += t->frame_samples) {
    if (ready_index_for_start(t, epoch, next) != UINT16_MAX) {
      *start_out = next;
      return true;
    }
  }
  return false;
}

esp_err_t audio_timeline_init(audio_timeline_t *t, uint16_t capacity,
                              uint32_t frame_samples) {
  if (!t || capacity == 0U || frame_samples == 0U ||
      frame_samples > AUDIO_PCM_BLOCK_MAX_SAMPLES) {
    return ESP_ERR_INVALID_ARG;
  }
  memset(t, 0, sizeof(*t));

  t->frame_samples = frame_samples;
  t->slot_pcm_samples = frame_samples * AUDIO_V2_MAX_CHANNELS;
  t->pool_pcm_samples = (size_t)capacity * t->slot_pcm_samples;
  /* Enough descriptors for the pool re-cut into the smallest supported frame,
   * so switching codecs never has to reallocate under a live stream. */
  t->max_capacity =
      (uint16_t)(t->pool_pcm_samples /
                 (AUDIO_TIMELINE_RT_FRAME_SAMPLES * AUDIO_V2_MAX_CHANNELS));

  /* Descriptors must stay in internal RAM: they are walked under a spinlock. */
  t->desc = calloc(t->max_capacity, sizeof(*t->desc));
  if (!t->desc) {
    audio_timeline_deinit(t);
    return ESP_ERR_NO_MEM;
  }

  const size_t pcm_bytes = t->pool_pcm_samples * sizeof(int16_t);
#ifdef CONFIG_SPIRAM
  t->pcm_pool =
      heap_caps_malloc(pcm_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
  if (!t->pcm_pool) {
    t->pcm_pool = malloc(pcm_bytes);
  }
  if (!t->pcm_pool) {
    audio_timeline_deinit(t);
    return ESP_ERR_NO_MEM;
  }

  t->space_available = xSemaphoreCreateBinary();
  if (!t->space_available) {
    audio_timeline_deinit(t);
    return ESP_ERR_NO_MEM;
  }

  t->capacity = capacity;
  t->lock = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
  return ESP_OK;
}

void audio_timeline_deinit(audio_timeline_t *t) {
  if (!t) {
    return;
  }
  if (t->space_available) {
    vSemaphoreDelete(t->space_available);
  }
  free(t->desc);
  free(t->pcm_pool);
  memset(t, 0, sizeof(*t));
}

void audio_timeline_clear_slots(audio_timeline_t *t) {
  if (!t || !t->desc) {
    return;
  }
  portENTER_CRITICAL(&t->lock);

  /* READY blocks disappear immediately.  WRITING reservations and slots being
   * copied out deliberately remain private until their owner revalidates the
   * epoch and releases them. */
  for (uint16_t i = 0; i < t->capacity; ++i) {
    t->desc[i].used = false;
  }
  t->count = 0U;
  t->base_valid = false;
  reset_history(&t->history);
  t->playback_floor_valid = false;
  t->seek_span = 0;

  portEXIT_CRITICAL(&t->lock);
}

void audio_timeline_signal_space(audio_timeline_t *t) {
  /* A producer blocked on a full timeline must observe the flush promptly. */
  if (t && t->space_available) {
    xSemaphoreGive(t->space_available);
  }
}

void audio_timeline_clear(audio_timeline_t *t) {
  audio_timeline_clear_slots(t);
  audio_timeline_signal_space(t);
}

/* True once no task can still be holding a raw slot pointer: no reservation is
 * open and nothing is being copied out. */
static bool timeline_slots_idle(audio_timeline_t *t) {
  portENTER_CRITICAL(&t->lock);
  bool idle = (t->writing_count == 0U);
  for (uint16_t i = 0; idle && i < t->capacity; ++i) {
    if (t->desc[i].reading) {
      idle = false;
    }
  }
  portEXIT_CRITICAL(&t->lock);
  return idle;
}

bool audio_timeline_set_frame_samples(audio_timeline_t *t,
                                      uint32_t frame_samples) {
  if (!t || !t->desc || frame_samples == 0U ||
      frame_samples > AUDIO_PCM_BLOCK_MAX_SAMPLES) {
    return false;
  }
  const uint32_t slot_pcm_samples = frame_samples * AUDIO_V2_MAX_CHANNELS;
  const size_t slots = t->pool_pcm_samples / slot_pcm_samples;
  if (slots == 0U || slots > t->max_capacity) {
    return false;
  }
  if (t->frame_samples == frame_samples) {
    return true;
  }

  audio_timeline_clear(t);

  /* Slot addresses are derived from the stride, so re-cutting under a task
   * that is still copying through a pointer it took under the old one lets
   * that straggler land on a slot the new layout has already handed out.  The
   * caller bumps the epoch first, which stops new reservations, so this only
   * has to outlast the copies already running -- a few microseconds each. */
  bool idle = false;
  for (int i = 0; i < 50; ++i) {
    idle = timeline_slots_idle(t);
    if (idle) {
      break;
    }
    vTaskDelay(1);
  }
  if (!idle) {
    ESP_LOGW(TAG, "re-cut to frame=%" PRIu32 " with copies still in flight",
             frame_samples);
  }

  portENTER_CRITICAL(&t->lock);
  /* Wipe every descriptor, not just the ones the old capacity covered: growing
   * the slot count exposes stale flags above it, and shrinking it strands any
   * writer above the new one.  Both are safe to drop here because commit() and
   * cancel() no-op once `writing` is clear. */
  memset(t->desc, 0, (size_t)t->max_capacity * sizeof(*t->desc));
  t->writing_count = 0U;
  t->frame_samples = frame_samples;
  t->slot_pcm_samples = slot_pcm_samples;
  t->capacity = (uint16_t)slots;
  portEXIT_CRITICAL(&t->lock);
  return true;
}

size_t audio_timeline_count(audio_timeline_t *t) {
  if (!t || !t->desc) {
    return 0U;
  }
  portENTER_CRITICAL(&t->lock);
  const size_t n = t->count;
  portEXIT_CRITICAL(&t->lock);
  return n;
}

size_t audio_timeline_discard_from(audio_timeline_t *t, uint32_t epoch,
                                   uint32_t rtp) {
  if (!t || !t->desc) {
    return 0U;
  }

  size_t dropped = 0U;
  portENTER_CRITICAL(&t->lock);
  if (t->base_epoch == epoch)
    reset_history(&t->history);

  for (uint16_t i = 0; i < t->capacity; ++i) {
    audio_timeline_desc_t *d = &t->desc[i];
    if (!d->used || d->epoch != epoch) {
      continue;
    }
    /* Drop any block that extends past the cut point.  Blocks that end at or
     * before it belong to the outgoing track and must still play out. */
    if (rtp_diff(d->rtp_start + t->frame_samples, rtp) > 0) {
      d->used = false;
      if (t->count > 0U) {
        t->count--;
      }
      dropped++;
    }
  }

  /* The origin stays valid: the surviving blocks and the replacement content
   * share it, which is what keeps the outgoing track playing seamlessly into
   * the new one. */
  portEXIT_CRITICAL(&t->lock);

  if (dropped > 0U && t->space_available) {
    xSemaphoreGive(t->space_available);
  }
  return dropped;
}

bool audio_timeline_copy_block(audio_timeline_t *t, uint32_t epoch,
                               uint32_t rtp, int16_t *out, uint8_t channels,
                               uint32_t *start_rtp) {
  if (!t || !t->desc) {
    return false;
  }
  const int16_t *pcm = NULL;
  portENTER_CRITICAL(&t->lock);
  if (t->base_valid && t->base_epoch == epoch) {
    const uint32_t start = block_start_for_cursor(t, rtp);
    const uint16_t index = ready_index_for_start(t, epoch, start);
    if (index != UINT16_MAX) {
      pcm = slot_pcm(t, index);
      *start_rtp = start;
    }
  }
  portEXIT_CRITICAL(&t->lock);
  if (!pcm) {
    return false;
  }
  memcpy(out, pcm, (size_t)t->frame_samples * channels * sizeof(*out));
  return true;
}

static bool outside_anchor(const audio_timeline_t *t, uint32_t start,
                           uint32_t anchor, uint32_t span) {
  // A block straddling the anchor owns its first playable sample.
  return rtp_diff(start + t->frame_samples, anchor) <= 0 ||
         (span && rtp_diff(start, anchor) > (int32_t)span);
}

size_t audio_timeline_trim_for_anchor(audio_timeline_t *t, uint32_t epoch,
                                      uint32_t rtp, uint32_t max_ahead) {
  if (!t || !t->desc) {
    return 0U;
  }

  size_t dropped = 0U;
  portENTER_CRITICAL(&t->lock);
  if (max_ahead) {
    t->seek_epoch = epoch;
    t->seek_anchor = rtp;
    t->seek_span = max_ahead;
  }

  for (uint16_t i = 0; i < t->capacity; ++i) {
    audio_timeline_desc_t *d = &t->desc[i];
    if (!d->used || d->reading || d->epoch != epoch) {
      continue;
    }
    if (outside_anchor(t, d->rtp_start, rtp, max_ahead)) {
      d->used = false;
      if (t->count > 0U) {
        t->count--;
      }
      dropped++;
    }
  }

  portEXIT_CRITICAL(&t->lock);

  if (dropped > 0U && t->space_available) {
    xSemaphoreGive(t->space_available);
  }
  return dropped;
}

size_t audio_timeline_trim_before(audio_timeline_t *t, uint32_t epoch,
                                  uint32_t rtp) {
  // The scheduler's ordinary trim must never arm or cancel a seek gate.
  return audio_timeline_trim_for_anchor(t, epoch, rtp, 0);
}

size_t audio_timeline_free_slots(audio_timeline_t *t) {
  if (!t || !t->desc) {
    return 0U;
  }
  portENTER_CRITICAL(&t->lock);
  const size_t occupied = (size_t)t->count + (size_t)t->writing_count;
  const size_t n = occupied < t->capacity ? t->capacity - occupied : 0U;
  portEXIT_CRITICAL(&t->lock);
  return n;
}

bool audio_timeline_is_nearly_full(audio_timeline_t *t) {
  return t && audio_timeline_free_slots(t) < 8U;
}

bool audio_timeline_phase_blocked(audio_timeline_t *t, uint32_t epoch,
                                  uint32_t rtp_start) {
  if (!t || !t->desc) {
    return false;
  }
  portENTER_CRITICAL(&t->lock);
  const bool blocked =
      t->base_valid && t->base_epoch == epoch &&
      (rtp_diff(rtp_start, t->base_rtp) % (int32_t)t->frame_samples) != 0 &&
      (t->count != 0U || t->writing_count != 0U);
  portEXIT_CRITICAL(&t->lock);
  return blocked;
}

bool audio_timeline_wait_for_space(audio_timeline_t *t, uint32_t timeout_ms) {
  if (!t || !t->space_available) {
    return false;
  }
  TickType_t ticks = pdMS_TO_TICKS(timeout_ms);
  if (timeout_ms > 0U && ticks == 0) {
    ticks = 1;
  }
  return xSemaphoreTake(t->space_available, ticks) == pdTRUE;
}

void audio_timeline_set_playback_floor(audio_timeline_t *t, uint32_t epoch,
                                       uint32_t floor_rtp) {
  if (!t || !t->desc) {
    return;
  }
  portENTER_CRITICAL(&t->lock);
  t->playback_floor_valid = true;
  t->playback_floor_epoch = epoch;
  t->playback_floor_rtp = floor_rtp;
  // A very long TCP silence may outlast the original send-ahead. Advance
  // the window with playout so a later valid packet can still get in.
  if (t->seek_span && t->seek_epoch == epoch &&
      rtp_diff(floor_rtp, t->seek_anchor) > (int32_t)(t->seek_span / 2)) {
    t->seek_anchor = floor_rtp - t->seek_span / 2;
  }
  portEXIT_CRITICAL(&t->lock);
}

static bool slot_reusable_locked(const audio_timeline_t *t,
                                 const audio_timeline_desc_t *d,
                                 uint32_t epoch) {
  if (d->writing || d->reading)
    return false;
  if (!d->used || d->epoch != epoch)
    return true;
  const uint32_t end = d->rtp_start + t->frame_samples;
  return t->playback_floor_valid && t->playback_floor_epoch == epoch &&
         rtp_diff(end, t->playback_floor_rtp) <= 0;
}

bool audio_timeline_slot_reusable(audio_timeline_t *t, uint32_t epoch,
                                  uint32_t rtp_start) {
  if (!t || !t->desc)
    return false;

  portENTER_CRITICAL(&t->lock);
  // Predict ensure_base_locked without changing phase while waiting.
  const bool same_epoch = t->base_valid && t->base_epoch == epoch;
  const bool aligned =
      same_epoch &&
      rtp_diff(rtp_start, t->base_rtp) % (int32_t)t->frame_samples == 0;
  bool ready = false;
  if (aligned || !same_epoch || (!t->count && !t->writing_count)) {
    const uint16_t idx = aligned ? slot_index_for_start(t, rtp_start) : 0;
    const audio_timeline_desc_t *d = &t->desc[idx];
    // An exact duplicate succeeds without writing, just as in reserve().
    ready = slot_reusable_locked(t, d, epoch) ||
            (d->used && d->epoch == epoch && d->rtp_start == rtp_start);
  }
  portEXIT_CRITICAL(&t->lock);
  return ready;
}

bool audio_timeline_reserve(audio_timeline_t *t, uint32_t epoch,
                            uint32_t rtp_start,
                            audio_timeline_reservation_t *reservation,
                            int16_t **pcm_out) {
  if (!t || !t->desc || !reservation || !pcm_out) {
    return false;
  }

  reservation->valid = false;
  reservation->duplicate = false;
  *pcm_out = NULL;

  portENTER_CRITICAL(&t->lock);

  if (!ensure_base_locked(t, epoch, rtp_start)) {
    portEXIT_CRITICAL(&t->lock);
    return false;
  }

  const uint16_t idx = slot_index_for_start(t, rtp_start);
  audio_timeline_desc_t *desc = &t->desc[idx];

  /* Same immutable READY block already exists: successful no-op. */
  if (desc->used && desc->epoch == epoch && desc->rtp_start == rtp_start) {
    reservation->duplicate = true;
    portEXIT_CRITICAL(&t->lock);
    return true;
  }

  if (!slot_reusable_locked(t, desc, epoch)) {
    portEXIT_CRITICAL(&t->lock);
    return false;
  }

  /* Obsolete-epoch or playback-floor-stale READY data is logically free. */
  if (desc->used) {
    desc->used = false;
    if (t->count > 0U) {
      t->count--;
    }
  }

  desc->epoch = epoch;
  desc->rtp_start = rtp_start;
  desc->used = false;
  desc->writing = true;
  t->writing_count++;

  reservation->slot_index = idx;
  reservation->valid = true;
  *pcm_out = slot_pcm(t, idx);

  portEXIT_CRITICAL(&t->lock);
  return true;
}

bool audio_timeline_commit(audio_timeline_t *t,
                           audio_timeline_reservation_t *reservation) {
  if (!t || !t->desc || !reservation || !reservation->valid ||
      reservation->slot_index >= t->capacity) {
    return false;
  }

  portENTER_CRITICAL(&t->lock);
  audio_timeline_desc_t *desc = &t->desc[reservation->slot_index];
  if (!desc->writing || desc->used) {
    reservation->valid = false;
    reservation->duplicate = false;
    portEXIT_CRITICAL(&t->lock);
    return false;
  }

  desc->writing = false;
  if (t->writing_count > 0U) {
    t->writing_count--;
  }
  // The reader can have passed the new position while the single AAC
  // producer was waiting on a full ring or copying old PCM to PSRAM.
  // Never publish that old phase into the space just freed by the anchor.
  if (t->seek_span && desc->epoch == t->seek_epoch) {
    if (outside_anchor(t, desc->rtp_start, t->seek_anchor, t->seek_span)) {
      reservation->valid = false;
      portEXIT_CRITICAL(&t->lock);
      return false;
    }
    t->seek_span = 0;
  }
  desc->used = true;
  if (t->count < t->capacity) {
    t->count++;
  }

  reservation->valid = false;
  reservation->duplicate = false;
  portEXIT_CRITICAL(&t->lock);
  return true;
}

void audio_timeline_cancel(audio_timeline_t *t,
                           audio_timeline_reservation_t *reservation) {
  if (!t || !t->desc || !reservation || !reservation->valid ||
      reservation->slot_index >= t->capacity) {
    return;
  }

  portENTER_CRITICAL(&t->lock);
  audio_timeline_desc_t *desc = &t->desc[reservation->slot_index];
  if (desc->writing && !desc->used) {
    desc->writing = false;
    if (t->writing_count > 0U) {
      t->writing_count--;
    }
  }
  reservation->valid = false;
  reservation->duplicate = false;
  portEXIT_CRITICAL(&t->lock);
}

bool audio_timeline_find_contiguous_from(audio_timeline_t *timeline,
                                         uint32_t epoch, uint32_t target_rtp,
                                         uint32_t required_samples,
                                         uint32_t max_future_samples,
                                         uint32_t *start_rtp) {
  if (!timeline || !timeline->desc || !start_rtp || required_samples == 0U) {
    return false;
  }
  bool ok = false;

  portENTER_CRITICAL(&timeline->lock);
  uint32_t start = 0U;
  if (!find_covering_or_next_locked(timeline, epoch, target_rtp, &start)) {
    goto done;
  }

  if (rtp_diff(start, target_rtp) >= 0 &&
      (uint32_t)(start - target_rtp) > max_future_samples) {
    goto done;
  }

  uint32_t cursor = start;
  uint32_t remaining = required_samples;
  // A preroll can straddle the join. Continue checking live slots from
  // exactly the end of history, with no second future-block search.
  uint32_t past = history_available(timeline, epoch, cursor);
  if (past > remaining)
    past = remaining;
  cursor += past;
  remaining -= past;
  while (remaining > 0U) {
    const uint32_t block_start = block_start_for_cursor(timeline, cursor);
    if (ready_index_for_start(timeline, epoch, block_start) == UINT16_MAX) {
      break;
    }

    const uint32_t block_end = block_start + timeline->frame_samples;
    if (rtp_diff(cursor, block_start) < 0 || rtp_diff(block_end, cursor) <= 0) {
      break;
    }

    const uint32_t available = block_end - cursor;
    if (available >= remaining) {
      remaining = 0U;
      break;
    }

    remaining -= available;
    cursor = block_end;
    /* The next loop requires a READY block whose exact start is cursor. */
  }

  if (remaining == 0U) {
    *start_rtp = start;
    ok = true;
  }

done:
  portEXIT_CRITICAL(&timeline->lock);
  return ok;
}

bool audio_timeline_find_next(audio_timeline_t *t, uint32_t epoch,
                              uint32_t target, uint32_t *start_rtp) {
  if (!t || !t->desc || !start_rtp) {
    return false;
  }
  portENTER_CRITICAL(&t->lock);
  bool ok = find_covering_or_next_locked(t, epoch, target, start_rtp);
  if (!ok && t->base_valid && t->base_epoch == epoch) {
    for (uint16_t i = 0; i < t->capacity; ++i) {
      const audio_timeline_desc_t *d = &t->desc[i];
      if (!d->used || d->writing || d->epoch != epoch ||
          rtp_diff(d->rtp_start, target) <= 0) {
        continue;
      }
      if (!ok || rtp_diff(d->rtp_start, *start_rtp) < 0) {
        *start_rtp = d->rtp_start;
        ok = true;
      }
    }
  }
  portEXIT_CRITICAL(&t->lock);
  return ok;
}

bool audio_timeline_has_playable_from(audio_timeline_t *t, uint32_t epoch,
                                      uint32_t target) {
  if (!t || !t->desc) {
    return false;
  }
  uint32_t start = 0U;
  portENTER_CRITICAL(&t->lock);
  const bool ok = find_covering_or_next_locked(t, epoch, target, &start);
  portEXIT_CRITICAL(&t->lock);
  return ok;
}

/* Length of the hole starting at `cursor`, bounded by `limit`.  Caller holds
 * the timeline lock. */
static size_t conceal_span_locked(audio_timeline_t *t, uint32_t epoch,
                                  uint32_t cursor, uint32_t block_start,
                                  size_t limit) {
  uint32_t next = block_start + t->frame_samples;
  for (uint16_t i = 0; i < t->capacity; ++i, next += t->frame_samples) {
    if (ready_index_for_start(t, epoch, next) != UINT16_MAX) {
      const int32_t gap = rtp_diff(next, cursor);
      if (gap > 0 && (uint32_t)gap < limit) {
        return (size_t)(uint32_t)gap;
      }
      break;
    }
  }
  return limit;
}

static bool s_gap_fade = true;

void audio_timeline_set_gap_fade(bool enabled) {
  __atomic_store_n(&s_gap_fade, enabled, __ATOMIC_RELAXED);
}

bool audio_timeline_get_gap_fade(void) {
  return __atomic_load_n(&s_gap_fade, __ATOMIC_RELAXED);
}

/* Ramp `n` frames just read.  `left` is how many frames of audio remain before
 * the hole ahead, counted from the first of them, or 0 with none in sight.
 * `gap_cut` carries the gain across reads: 0 is unity, AUDIO_GAP_FADE_FRAMES
 * is silence.  Only the renderer calls this. */
static void gap_ramp(audio_timeline_t *t, int16_t *pcm, size_t n,
                     uint8_t channels, size_t left) {
  const int32_t len = AUDIO_GAP_FADE_FRAMES;
  if (t->gap_cut == 0U && (left == 0U || left - n >= (size_t)len)) {
    return;
  }
  int32_t gain = len - (int32_t)t->gap_cut;
  for (size_t k = 0; k < n; k++) {
    if (gain < len) {
      gain++;
    }
    if (left != 0U && left - k < (size_t)gain) {
      gain = (int32_t)(left - k);
    }
    if (gain == len) {
      continue;
    }
    for (uint8_t ch = 0; ch < channels; ch++) {
      int16_t *v = &pcm[k * channels + ch];
      *v = (int16_t)((int32_t)*v * gain / (len + 1));
    }
  }
  t->gap_cut = (uint16_t)(len - gain);
}

size_t audio_timeline_read(audio_timeline_t *t, uint32_t epoch, uint32_t start,
                           int16_t *out, size_t requested, uint8_t channels,
                           bool conceal, size_t *concealed) {
  if (concealed) {
    *concealed = 0U;
  }
  if (!t || !t->desc || !out || requested == 0U || channels == 0U ||
      channels > AUDIO_V2_MAX_CHANNELS) {
    return 0U;
  }

  size_t produced = 0U;
  uint32_t cursor = start;
  bool released_slot = false;
  const bool fade = conceal && audio_timeline_get_gap_fade();
  if (!fade || t->gap_epoch != epoch) {
    t->gap_epoch = epoch;
    t->gap_cut = 0U;
  }

  while (produced < requested) {
    uint16_t index = UINT16_MAX;
    uint32_t block_start = 0U;
    size_t off = 0U;
    size_t n = 0U;

    /* Phase 1: resolve the next block and take ownership of it.  Only
     * descriptor metadata is touched here, so the spinlock is held for a
     * bounded, cache-resident scan. */
    portENTER_CRITICAL(&t->lock);
    if (!t->base_valid || t->base_epoch != epoch) {
      portEXIT_CRITICAL(&t->lock);
      break;
    }

    audio_history_t *h = &t->history;
    const uint32_t generation = h->generation;
    const uint32_t past = history_available(t, epoch, cursor);
    if (past && channels == AUDIO_V2_MAX_CHANNELS) {
      uint32_t pos = h->next + AUDIO_HISTORY_FRAMES - past;
      if (pos >= AUDIO_HISTORY_FRAMES)
        pos -= AUDIO_HISTORY_FRAMES;
      n = requested - produced;
      if (n > past)
        n = past;
      if (n > AUDIO_HISTORY_FRAMES - pos)
        n = AUDIO_HISTORY_FRAMES - pos;
      const int16_t *src = h->pcm + pos * channels;
      portEXIT_CRITICAL(&t->lock);

      // The single consumer owns all history copies. A flush can revoke
      // this range while unlocked but cannot free or overwrite the PCM.
      memcpy(out + produced * channels, src, n * channels * sizeof(int16_t));
      portENTER_CRITICAL(&t->lock);
      bool valid = generation == h->generation && past <= h->replay_frames;
      if (valid) {
        h->replay_frames = past - (uint32_t)n;
        if (h->count_replay)
          h->stats.served_frames += (uint32_t)n;
      }
      portEXIT_CRITICAL(&t->lock);
      if (!valid) {
        memset(out + produced * channels, 0, n * channels * sizeof(int16_t));
        if (concealed)
          *concealed += n;
        produced += n;
        break;
      }
      if (fade) {
        gap_ramp(t, out + produced * channels, n, channels, 0U);
      }
      cursor += (uint32_t)n;
      produced += n;
      continue;
    }

    block_start = block_start_for_cursor(t, cursor);
    index = ready_index_for_start(t, epoch, block_start);

    if (index == UINT16_MAX) {
      if (!conceal) {
        portEXIT_CRITICAL(&t->lock);
        break;
      }
      /* Conceal only the real hole up to the next READY AAC frame. */
      reset_history(h);
      h->discontinuity = h->pcm != NULL;
      n = conceal_span_locked(t, epoch, cursor, block_start,
                              requested - produced);
      // A late AAC commit can land behind a concealed cursor. It must not
      // block the same slot one revolution later. Keep partial frames live.
      const uint32_t end = cursor + (uint32_t)n;
      if (t->frame_samples == AUDIO_TIMELINE_FRAME_SAMPLES &&
          (!t->playback_floor_valid || t->playback_floor_epoch != epoch ||
           rtp_diff(end, t->playback_floor_rtp) > 0)) {
        t->playback_floor_valid = true;
        t->playback_floor_epoch = epoch;
        t->playback_floor_rtp = end;
      }
      portEXIT_CRITICAL(&t->lock);

      if (fade) {
        t->gap_cut = AUDIO_GAP_FADE_FRAMES;
      }
      memset(&out[produced * channels], 0, n * channels * sizeof(int16_t));
      produced += n;
      cursor += (uint32_t)n;
      if (concealed) {
        *concealed += n;
      }
      continue;
    }

    off = (size_t)(cursor - block_start);
    if (off >= t->frame_samples) {
      portEXIT_CRITICAL(&t->lock);
      break;
    }
    n = requested - produced;
    const size_t avail = t->frame_samples - off;
    if (n > avail) {
      n = avail;
    }
    t->desc[index].reading = true;
    // A block being written right now is not a hole: the copy takes far less
    // than the render period left before it is needed.
    const uint32_t after = block_start + t->frame_samples;
    const audio_timeline_desc_t *ahead =
        &t->desc[slot_index_for_start(t, after)];
    const bool hole_ahead =
        !desc_ready_exact(ahead, epoch, after) &&
        !(ahead->writing && ahead->epoch == epoch && ahead->rtp_start == after);
    int16_t *history = channels == AUDIO_V2_MAX_CHANNELS &&
                               t->frame_samples == AUDIO_TIMELINE_FRAME_SAMPLES
                           ? h->pcm
                           : NULL;
    const uint32_t next = h->next;
    portEXIT_CRITICAL(&t->lock);

    /* Phase 2: the PSRAM copy runs with interrupts enabled.  The slot is
     * pinned by `reading`, so no producer can recycle it underneath us. */
    memcpy(&out[produced * channels], &slot_pcm(t, index)[off * channels],
           n * channels * sizeof(int16_t));

    // Save exactly what was consumed, including partial AAC frames, before
    // any drift trim or output processing. Never copy PCM under the lock.
    if (history) {
      size_t first = AUDIO_HISTORY_FRAMES - next;
      if (first > n)
        first = n;
      memcpy(history + next * channels, out + produced * channels,
             first * channels * sizeof(int16_t));
      if (first < n)
        memcpy(history, out + (produced + first) * channels,
               (n - first) * channels * sizeof(int16_t));
    }

    /* Phase 3: release ownership and retire the block once fully consumed. */
    portENTER_CRITICAL(&t->lock);
    audio_timeline_desc_t *desc = &t->desc[index];
    desc->reading = false;
    const bool still_valid = desc->used && desc->epoch == epoch &&
                             desc->rtp_start == block_start && t->base_valid &&
                             t->base_epoch == epoch;
    if (still_valid && history && generation == h->generation) {
      if (h->frames && h->end_rtp != cursor) {
        h->discontinuity = true;
        h->frames = 0;
      }
      h->frames += (uint32_t)n;
      if (h->frames > AUDIO_HISTORY_FRAMES)
        h->frames = AUDIO_HISTORY_FRAMES;
      if (h->frames == AUDIO_HISTORY_FRAMES)
        h->discontinuity = false;
      h->end_rtp = cursor + (uint32_t)n;
      h->next = next + (uint32_t)n;
      if (h->next >= AUDIO_HISTORY_FRAMES)
        h->next -= AUDIO_HISTORY_FRAMES;
      h->replay_frames = 0;
    }
    if (still_valid && off + n >= t->frame_samples) {
      desc->used = false;
      if (t->count > 0U) {
        t->count--;
      }
      released_slot = true;
    }
    portEXIT_CRITICAL(&t->lock);

    if (!still_valid) {
      /* A flush landed mid-copy: the samples belong to a discarded stream. */
      memset(&out[produced * channels], 0, n * channels * sizeof(int16_t));
      produced += n;
      if (concealed) {
        *concealed += n;
      }
      break;
    }

    // After the history copy, which must keep the PCM as it was decoded.
    if (fade) {
      gap_ramp(t, &out[produced * channels], n, channels,
               hole_ahead ? avail : 0U);
    }
    produced += n;
    cursor += (uint32_t)n;
  }

  if (released_slot && t->space_available) {
    xSemaphoreGive(t->space_available);
  }
  return produced;
}

bool audio_timeline_get_diag(audio_timeline_t *t, uint32_t epoch,
                             uint32_t target, audio_timeline_diag_t *out) {
  if (!t || !t->desc || !out) {
    return false;
  }
  memset(out, 0, sizeof(*out));

  portENTER_CRITICAL(&t->lock);
  out->count = t->count;

  uint32_t oldest = 0U, newest = 0U;
  bool have_any = false;
  int32_t best_next_delta = INT32_MAX;

  for (uint16_t i = 0; i < t->capacity; ++i) {
    const audio_timeline_desc_t *desc = &t->desc[i];
    if (!desc->used || desc->epoch != epoch) {
      continue;
    }
    const uint32_t s = desc->rtp_start;
    const uint32_t e = s + t->frame_samples;

    if (!have_any) {
      oldest = newest = s;
      have_any = true;
    } else {
      if (rtp_diff(s, oldest) < 0) {
        oldest = s;
      }
      if (rtp_diff(s, newest) > 0) {
        newest = s;
      }
    }

    if (!out->target_covered && rtp_diff(target, s) >= 0 &&
        rtp_diff(e, target) > 0) {
      out->target_covered = true;
      out->covering_start_rtp = s;
      out->covering_end_rtp = e;
    }

    const int32_t delta = rtp_diff(s, target);
    if (delta > 0 && delta < best_next_delta) {
      best_next_delta = delta;
      out->has_next = true;
      out->next_rtp = s;
    }
  }

  if (have_any) {
    out->has_oldest = true;
    out->oldest_rtp = oldest;
    out->has_newest = true;
    out->newest_start_rtp = newest;
    out->newest_end_rtp = newest + t->frame_samples;
  }

  /* Count contiguous real PCM from target when covered, otherwise from the
   * first future block.  Fixed-size frame addressing makes this direct. */
  if (t->base_valid && t->base_epoch == epoch &&
      (out->target_covered || out->has_next)) {
    uint32_t cursor = out->target_covered ? target : out->next_rtp;
    for (uint16_t i = 0; i < t->capacity; ++i) {
      const uint32_t bs = block_start_for_cursor(t, cursor);
      if (ready_index_for_start(t, epoch, bs) == UINT16_MAX) {
        break;
      }
      const uint32_t end = bs + t->frame_samples;
      if (rtp_diff(cursor, bs) < 0 || rtp_diff(end, cursor) <= 0) {
        break;
      }
      out->contiguous_samples += end - cursor;
      cursor = end;
    }
  }

  portEXIT_CRITICAL(&t->lock);
  return true;
}

bool audio_timeline_prepare_overlap(audio_timeline_t *t, uint32_t epoch,
                                    uint32_t cursor, uint32_t target,
                                    uint32_t preroll, int16_t *old,
                                    int16_t *scratch, uint32_t frames) {
  const int32_t shift = rtp_diff(target, cursor);
  const uint32_t ahead = shift > 0 ? (uint32_t)shift : 0;
  const uint32_t behind = shift < 0 ? cursor - target : 0;
  uint32_t start;
  if (!old || !scratch || !frames || frames > preroll ||
      ahead > AUDIO_HISTORY_FRAMES || behind > AUDIO_HISTORY_FRAMES ||
      !audio_timeline_find_contiguous_from(t, epoch, cursor, preroll + ahead, 0,
                                           &start) ||
      start != cursor)
    return false;

  audio_history_t *h = &t->history;
  portENTER_CRITICAL(&t->lock);
  const uint32_t generation = h->generation;
  bool ready = t->base_valid && t->base_epoch == epoch && h->pcm &&
               t->frame_samples == AUDIO_TIMELINE_FRAME_SAMPLES &&
               !h->replay_frames && h->frames && h->frames >= behind &&
               h->end_rtp == cursor;
  portEXIT_CRITICAL(&t->lock);
  if (!ready)
    return false;

  // Read once through the later of the two start positions and the end
  // of the overlap. This pins and retires slots normally, even across a
  // block edge. The incoming read can now start in retained PCM on either
  // sign of the correction. Never synthesize a missing frame.
  const uint32_t total = ahead > frames ? ahead : frames;
  uint32_t read = 0;
  while (read < total) {
    uint32_t n = total - read > frames ? frames : total - read;
    size_t lost;
    if (audio_timeline_read(t, epoch, cursor + read, read ? scratch : old, n, 2,
                            false, &lost) != n ||
        lost)
      return false;
    read += n;
  }

  portENTER_CRITICAL(&t->lock);
  const uint32_t replay = h->end_rtp - target;
  ready = t->base_valid && t->base_epoch == epoch &&
          generation == h->generation && !h->replay_frames &&
          h->end_rtp == cursor + read && replay <= h->frames;
  if (ready) {
    h->replay_frames = replay;
    h->count_replay = false; // Independent of pause/resume statistics.
  }
  portEXIT_CRITICAL(&t->lock);
  return ready;
}
