// SPDX-License-Identifier: GPL-3.0-or-later

#include "audio_splice.h"

#include <inttypes.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"

#define FRAME AUDIO_TIMELINE_FRAME_SAMPLES

// Audio that must stay queued ahead of a cut further back, about 90 ms, for
// the new track to be decoded and queued behind it.
#define CUT_LEAD 4096

static const char *TAG = "audio_splice";

static bool splice_enabled = true;

void audio_splice_set_enabled(bool enabled) {
  __atomic_store_n(&splice_enabled, enabled, __ATOMIC_RELAXED);
}

bool audio_splice_get_enabled(void) {
  return __atomic_load_n(&splice_enabled, __ATOMIC_RELAXED);
}

static bool track_cut = true;

void audio_splice_set_track_cut(bool enabled) {
  __atomic_store_n(&track_cut, enabled, __ATOMIC_RELAXED);
}

bool audio_splice_get_track_cut(void) {
  return __atomic_load_n(&track_cut, __ATOMIC_RELAXED);
}

bool audio_splice_init(audio_splice_t *s) {
  if (s->pcm) {
    return true;
  }
  const size_t bytes = FRAME * AUDIO_V2_MAX_CHANNELS * sizeof(*s->pcm);
#ifdef CONFIG_SPIRAM
  s->pcm = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  s->old = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
  s->pcm = malloc(bytes);
  s->old = malloc(bytes);
#endif
  return s->pcm && s->old;
}

// Before the first start a block of another phase is a leftover of a seek,
// which audio_engine_v2_push_pcm_wait() sorts out. During preroll the ring
// can still be about to be trimmed.
bool audio_splice_ready(const audio_splice_t *s, const audio_engine_v2_t *e) {
  const audio_scheduler_state_t state =
      __atomic_load_n(&e->scheduler.state, __ATOMIC_RELAXED);
  return audio_splice_get_enabled() && s->pcm &&
         e->timeline.frame_samples == FRAME &&
         (state == AUDIO_SCHED_PLAYING || state == AUDIO_SCHED_PAUSED);
}

bool audio_splice_track_start(const audio_splice_t *s,
                              const audio_engine_v2_t *e, uint32_t last_rtp,
                              uint32_t rtp) {
  const int32_t step = (int32_t)(rtp - last_rtp);
  if (step % (int32_t)FRAME == 0 || step >= (int32_t)FRAME ||
      step < -(int32_t)(FRAME * AUDIO_V2_TIMELINE_BLOCKS) ||
      !audio_splice_get_track_cut() || !audio_splice_ready(s, e)) {
    return false;
  }
  return true;
}

audio_splice_cut_t audio_splice_track_cut_at(audio_splice_t *s,
                                             audio_engine_v2_t *e,
                                             uint32_t epoch, uint32_t rtp,
                                             bool track_start, bool forward) {
  const bool late = s->late && s->late_epoch == epoch;
  if (!late && (!track_start || forward)) {
    s->late = false;
    return track_start ? AUDIO_SPLICE_CUT_START : AUDIO_SPLICE_CUT_NONE;
  }
  if (!audio_splice_ready(s, e)) {
    s->late = false;
    return AUDIO_SPLICE_CUT_NONE;
  }
  const uint32_t cursor =
      __atomic_load_n(&e->scheduler.cursor_rtp, __ATOMIC_RELAXED);
  audio_timeline_diag_t diag;
  bool due = (int32_t)(rtp - cursor) >= CUT_LEAD;
  if (!due && s->active && s->epoch == epoch) {
    due = (int32_t)(rtp - (s->start + s->fill)) >= 0;
  } else if (!due) {
    // Nothing of the old track is left to cut.
    due = !audio_timeline_get_diag(&e->timeline, epoch, rtp, &diag) ||
          !diag.has_newest || (int32_t)(rtp - diag.newest_end_rtp) >= 0;
  }
  if (!late) {
    if (due) {
      return AUDIO_SPLICE_CUT_START;
    }
    s->late = true;
    s->late_epoch = epoch;
    s->late_rtp = rtp;
    return AUDIO_SPLICE_CUT_SKIP;
  }
  if (!due) {
    return AUDIO_SPLICE_CUT_SKIP;
  }
  s->late = false;
  ESP_LOGI(TAG,
           "track at rtp=%" PRIu32 " came late, joined %" PRId32 " samples in",
           s->late_rtp, (int32_t)(rtp - s->late_rtp));
  return AUDIO_SPLICE_CUT_INSIDE;
}

static void begin(audio_splice_t *s, uint32_t epoch, uint8_t channels,
                  uint32_t start, uint32_t fill) {
  s->active = true;
  s->audio = fill != 0;
  s->epoch = epoch;
  s->channels = channels;
  s->start = start;
  s->fill = fill;
  s->count++;
}

size_t audio_splice_flush(audio_splice_t *s, audio_engine_v2_t *e,
                          uint32_t epoch, uint32_t flush_rtp) {
  if (s->active && s->epoch == epoch && (int32_t)(flush_rtp - s->start) >= 0) {
    // Only the block in hand can reach past the cut.
    if (flush_rtp - s->start < s->fill) {
      s->fill = flush_rtp - s->start;
    }
    return audio_engine_v2_deferred_flush(e, epoch, flush_rtp);
  }

  // The ring drops whole blocks. Save the one the cut goes through.
  s->active = false;
  const uint8_t channels = (uint8_t)e->format.channels;
  uint32_t start = 0;
  const bool saved = audio_splice_ready(s, e) &&
                     audio_timeline_copy_block(&e->timeline, epoch, flush_rtp,
                                               s->pcm, channels, &start) &&
                     start != flush_rtp;
  const size_t dropped = audio_engine_v2_deferred_flush(e, epoch, flush_rtp);
  if (saved) {
    begin(s, epoch, channels, start, flush_rtp - start);
    ESP_LOGI(TAG, "cut at rtp=%" PRIu32 " keeps %" PRIu32 " samples", flush_rtp,
             s->fill);
  }
  return dropped;
}

void audio_splice_track_cut(audio_splice_t *s, audio_engine_v2_t *e,
                            uint32_t epoch, uint32_t rtp, int16_t *pcm,
                            size_t samples, uint8_t channels, bool inside) {
  for (size_t i = 0; inside && i < samples; i++) {
    const float w = sinf(((float)i + 0.5f) * (float)M_PI_2 / (float)samples);
    for (uint8_t ch = 0; ch < channels; ch++) {
      int16_t *v = &pcm[i * channels + ch];
      *v = (int16_t)lrintf((float)*v * w * w);
    }
  }
  size_t done = 0;
  while (s->old && channels == e->format.channels && done < samples) {
    const uint32_t at = rtp + (uint32_t)done;
    const int16_t *old = s->old;
    uint32_t start = s->start;
    uint32_t end = s->start + s->fill;
    if (s->active && s->epoch == epoch && (int32_t)(at - start) >= 0) {
      old = s->pcm; // The block in hand, which the ring does not have yet.
    } else if (audio_timeline_copy_block(&e->timeline, epoch, at, s->old,
                                         channels, &start)) {
      end = start + FRAME;
    } else {
      break;
    }
    if ((int32_t)(end - at) <= 0) {
      break; // The old track ends here.
    }
    for (uint32_t i = at - start; i < end - start && done < samples;
         i++, done++) {
      const float c =
          cosf(((float)done + 0.5f) * (float)M_PI_2 / (float)samples);
      for (uint8_t ch = 0; ch < channels; ch++) {
        const float v = (float)pcm[done * channels + ch] +
                        (float)old[i * channels + ch] * c * c;
        pcm[done * channels + ch] =
            (int16_t)lrintf(fminf(fmaxf(v, -32768.f), 32767.f));
      }
    }
  }
  (void)audio_splice_flush(s, e, epoch, rtp);
}

void audio_splice_fade(int16_t *pcm, size_t frames, uint8_t channels, bool in) {
  const size_t len =
      frames < AUDIO_GAP_FADE_FRAMES ? frames : AUDIO_GAP_FADE_FRAMES;
  int16_t *at = in ? pcm : pcm + (frames - len) * channels;
  for (size_t i = 0; i < len; i++) {
    const int32_t gain = (int32_t)(in ? i + 1 : len - i);
    for (uint8_t ch = 0; ch < channels; ch++) {
      int16_t *v = &at[i * channels + ch];
      *v = (int16_t)((int32_t)*v * gain / (int32_t)(len + 1));
    }
  }
}

bool audio_splice_push(audio_splice_t *s, audio_engine_v2_t *e, uint32_t epoch,
                       uint32_t rtp, const int16_t *pcm, size_t samples,
                       uint8_t channels, uint32_t timeout_ms) {
  const int32_t limit = (int32_t)(FRAME * AUDIO_V2_TIMELINE_BLOCKS);
  if (s->active && (s->epoch != epoch || s->channels != channels)) {
    s->active = false;
  }
  if (s->active) {
    const int32_t step = (int32_t)(rtp - (s->start + s->fill));
    if (step > limit || step < -limit) {
      s->active = false;
    }
  } else if (audio_timeline_phase_blocked(&e->timeline, epoch, rtp) &&
             audio_splice_ready(s, e)) {
    audio_timeline_diag_t diag;
    if (audio_timeline_get_diag(&e->timeline, epoch, rtp, &diag) &&
        diag.has_newest) {
      const int32_t step = (int32_t)(rtp - diag.newest_end_rtp);
      if (step <= limit && step >= -limit) {
        begin(s, epoch, channels, diag.newest_end_rtp, 0);
        ESP_LOGI(TAG, "join at rtp=%" PRIu32 " step=%" PRId32, s->start, step);
      }
    }
  }
  if (!s->active) {
    return audio_engine_v2_push_pcm_wait(e, epoch, rtp, pcm, samples, channels,
                                         timeout_ms);
  }

  size_t used = 0;
  while (used < samples) {
    const int32_t gap = (int32_t)(rtp + (uint32_t)used - (s->start + s->fill));
    const size_t room = FRAME - s->fill;
    size_t n = samples - used;
    if (gap < 0) {
      // Audio for this position is queued already.
      used += (size_t)-gap < n ? (size_t)-gap : n;
      continue;
    }
    if (gap > 0) {
      if (s->fill == 0 && gap >= (int32_t)FRAME) {
        // Whole missing blocks stay holes in the ring.
        s->start += (uint32_t)gap / FRAME * FRAME;
        continue;
      }
      // Audio of this stream is missing. Only what is still in hand can fade
      // out; the ring sees no hole here.
      if (s->audio && audio_timeline_get_gap_fade()) {
        audio_splice_fade(s->pcm, s->fill, channels, false);
      }
      s->audio = false;
      n = (size_t)gap < room ? (size_t)gap : room;
      memset(&s->pcm[s->fill * channels], 0, n * channels * sizeof(*pcm));
    } else {
      n = n < room ? n : room;
      memcpy(&s->pcm[s->fill * channels], &pcm[used * channels],
             n * channels * sizeof(*pcm));
      used += n;
      s->audio = true;
    }
    s->fill += (uint32_t)n;
    if (s->fill == FRAME) {
      if (!audio_engine_v2_push_pcm_wait(e, epoch, s->start, s->pcm, FRAME,
                                         channels, timeout_ms)) {
        s->active = false;
        return false;
      }
      s->start += FRAME;
      s->fill = 0;
      s->audio = false;
    }
  }
  // Ending exactly on a border means the sender is back on the ring's grid.
  if (s->fill == 0 && s->start == rtp + (uint32_t)samples) {
    s->active = false;
  }
  return true;
}
