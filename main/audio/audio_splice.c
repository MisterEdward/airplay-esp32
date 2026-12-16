// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_splice.h"
#include "audio_trace.h"
#include "esp_log.h"

#include <inttypes.h>
#include <string.h>

enum { FRAME = AUDIO_TIMELINE_FRAME_SAMPLES, STEREO = 2 };

static bool publish(audio_splice_t *s, audio_engine_v2_t *engine,
                    int16_t *scratch, uint32_t timeout_ms) {
  uint32_t n = s->held < FRAME ? s->held : FRAME;
  if (!audio_engine_v2_push_pcm_wait(engine, s->epoch, s->first, scratch, n,
                                     STEREO, timeout_ms)) {
    s->held = 0;
    s->pending = false;
    return false;
  }
  audio_trace_pcm(s->epoch, s->first);
  s->first += FRAME;
  s->held -= n;
  if (s->held)
    memmove(scratch, scratch + STEREO * FRAME,
            s->held * STEREO * sizeof(*scratch));
  return true;
}

bool audio_splice_push(audio_splice_t *s, audio_engine_v2_t *engine,
                       uint32_t rtp, const int16_t *pcm, int16_t *scratch,
                       uint32_t step, uint32_t timeout_ms) {
  if (s->pending) {
    // The announcement alone must never delete PCM. A continuation instead
    // of the predicted short step releases the entire old packet unchanged.
    if (rtp == s->cut) {
      s->held = rtp - s->first;
      ESP_LOGI("audio_stream",
               "splice: epoch=%" PRIu32 " cut=%" PRIu32 " grid=%" PRIu32
               " prefix=%" PRIu32,
               s->epoch, rtp, s->first, s->held);
    }
    s->pending = false;
    if (s->held >= FRAME && !publish(s, engine, scratch, timeout_ms))
      return false;
  }

  if (s->held && s->first + s->held != rtp) {
    // Never concatenate across a real loss. Finish the previous prefix with
    // silence and keep the original grid for a whole-packet hole.
    uint32_t missing = rtp - (s->first + s->held);
    uint32_t prefix = s->held;
    if (!publish(s, engine, scratch, timeout_ms))
      return false;
    if ((int32_t)missing > 0 && missing % FRAME == 0) {
      s->held = prefix;
      s->first = rtp - prefix;
      memset(scratch, 0, prefix * STEREO * sizeof(*scratch));
    }
  }

  if (!s->held && !step) {
    if (!audio_engine_v2_push_pcm_wait(engine, s->epoch, rtp, pcm, FRAME,
                                       STEREO, timeout_ms))
      return false;
    audio_trace_pcm(s->epoch, rtp);
    return true;
  }

  // At entry here held < FRAME. Keep the original suffix until the next
  // packet confirms the cut, even across a pause. A flush changes epoch.
  if (!s->held)
    s->first = rtp;
  memcpy(scratch + STEREO * s->held, pcm, FRAME * STEREO * sizeof(*pcm));
  s->held += FRAME;
  if (step && step < FRAME) {
    s->pending = true;
    s->cut = rtp + step;
    if (s->cut - s->first < FRAME)
      return true;
  }
  return publish(s, engine, scratch, timeout_ms);
}
