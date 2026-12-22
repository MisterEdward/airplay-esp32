// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "audio_stream.h"

#include "esp_log.h"
#include "audio_trace.h"

#include "audio_buffer.h"
#include "audio_decoder.h"
#include "audio_receiver_internal.h"

// How long a decoded frame waits for a timeline slot.  Ten minutes, not
// seconds: a paused sender leaves the timeline full for as long as the pause
// lasts, and a bound of a few seconds dropped a frame every time it expired,
// a hole a few seconds into the resume.  Flush and teardown bump the epoch,
// which ends the wait at once, so the bound is only a backstop.
#define AUDIO_DECODE_PUSH_TIMEOUT_MS 600000U

// Frames silenced after a break in the buffered stream's RTP sequence, while
// the AAC decoder's overlap buffers still hold the audio from before it.
#define AAC_PRIME_FRAMES 2U

static const char *TAG = "audio_stream";

// seek_mode?step. The offset is stored first and read last.
static int32_t debug_step_samples;
static uint32_t debug_step_epoch;

void audio_stream_debug_step(uint32_t epoch, int32_t samples) {
  __atomic_store_n(&debug_step_samples, samples, __ATOMIC_RELAXED);
  __atomic_store_n(&debug_step_epoch, epoch, __ATOMIC_RELEASE);
}

extern const audio_stream_ops_t audio_stream_realtime_ops;
extern const audio_stream_ops_t audio_stream_buffered_ops;

// The first frames after a resume or seek come out of the AAC decoder with the
// tail of the previous track still in its overlap buffers, so they are
// silenced.  A fresh start needs no priming, which is what the second test
// picks out: only a restart leaves the in-sequence count behind the total.
//
// Realtime path only.  The buffered path decides from the RTP sequence
// instead (audio_stream_decode_encoded_packet): a phone resuming a pause
// carries on in sequence, and muting there cut a hole where its new frames
// joined the buffered ones.
bool audio_stream_aac_prime_mute_wanted(const audio_receiver_state_t *state) {
  return state && (state->blocks_read_in_sequence <= 2) &&
         (state->blocks_read_in_sequence != state->blocks_read);
}

static bool apply_aac_transient_mute(audio_receiver_state_t *state, bool wanted,
                                     int16_t *buffer, size_t samples,
                                     int channels) {
  if (!wanted || !audio_decoder_is_aac(state->decoder)) {
    return false;
  }

  memset(buffer, 0, samples * channels * sizeof(int16_t));
  return true;
}

// Silence the frames after a break, and fade in the first one after them. A
// lost packet leaves a hole in the ring and then these frames, so the ring's
// own fade at the end of the hole falls on silence.
static void mute_after_break(audio_receiver_state_t *state, int16_t *pcm,
                             size_t samples, int channels) {
  if (state->aac_prime_left > 0) {
    state->aac_prime_left--;
    state->aac_muted =
        apply_aac_transient_mute(state, true, pcm, samples, channels);
  } else if (state->aac_muted) {
    state->aac_muted = false;
    if (audio_timeline_get_gap_fade()) {
      audio_splice_fade(pcm, samples, (uint8_t)channels, true);
    }
  }
}

bool audio_stream_accept_timestamp(audio_receiver_state_t *state,
                                   uint32_t timestamp) {
  if (!state) {
    return false;
  }

  // Old-position backlog after an immediate FLUSHBUFFERED: frames that carry
  // on the RTP sequence from before the flush.  The first break in the
  // sequence is the new position, and ends the gate.  Two frames of slack
  // cover the frame the reader was on when the flush landed.
  if (state->seek_backlog_valid) {
    const uint32_t frame_samples = state->engine_v2.timeline.frame_samples;
    const int32_t delta = (int32_t)(timestamp - state->seek_backlog_next_rtp);
    if (delta >= -2 * (int32_t)frame_samples &&
        delta <= 2 * (int32_t)frame_samples) {
      state->seek_backlog_next_rtp = timestamp + frame_samples;
      state->seek_backlog_dropped++;
      return false;
    }
    state->seek_backlog_valid = false;
    state->seek_backlog_ended = true;
    ESP_LOGI(TAG,
             "Seek: new audio from rtp=%" PRIu32 " after %" PRIu32
             " backlog frames (step %" PRId32 ")",
             timestamp, state->seek_backlog_dropped, delta);
  }

  // Post-seek RTP window gate: discard frames outside [discard_before_rtp,
  // discard_above_rtp].  The TCP socket buffer can hold many seconds of
  // pre-seek audio; both gates together handle both seek directions:
  //   discard_before_rtp — forward seek: stale frames have lower RTP
  //   discard_above_rtp  — backward seek: stale frames have much higher RTP
  // Each self-disarms on the first frame that passes it.
  if (state->discard_before_rtp_valid) {
    if ((int32_t)(timestamp - state->discard_before_rtp) < 0) {
      return false; // below lower bound — forward-seek stale frame
    }
    state->discard_before_rtp_valid = false;
  }
  if (state->discard_above_rtp_valid) {
    if ((int32_t)(timestamp - state->discard_above_rtp) > 0) {
      return false; // above upper bound — backward-seek stale frame
    }
    state->discard_above_rtp_valid = false;
  }

  return true;
}

// Read-only variant of the RTP gate used for the post-decode re-check.  Unlike
// audio_stream_accept_timestamp() it does NOT disarm the window gates on a
// passing frame — disarming is the job of the ordered pre-decode pass.  If a
// concurrent seek armed a window gate while this frame was mid-decode and the
// frame happens to fall inside the new window, disarming here would clear the
// gate and let subsequent stale TCP backlog through.  This check only reports
// whether the frame must be dropped.
static bool timestamp_is_gated(const audio_receiver_state_t *state,
                               uint32_t timestamp) {
  if (state->discard_before_rtp_valid &&
      (int32_t)(timestamp - state->discard_before_rtp) < 0) {
    return true;
  }
  if (state->discard_above_rtp_valid &&
      (int32_t)(timestamp - state->discard_above_rtp) > 0) {
    return true;
  }
  return false;
}

// Split a decoded packet across timeline blocks, so a sender whose packet
// length differs from the SDP frame length still lands somewhere.
static bool audio_stream_push_timeline_pcm(audio_receiver_state_t *state,
                                           uint32_t timestamp,
                                           const int16_t *pcm, size_t samples,
                                           int channels) {
  const size_t frame_samples = state->engine_v2.timeline.frame_samples;
  const uint32_t epoch = audio_epoch_get(&state->engine_v2.epoch);
  bool pushed = false;

  for (size_t offset = 0; offset < samples; offset += frame_samples) {
    size_t chunk = samples - offset;
    if (chunk > frame_samples) {
      chunk = frame_samples;
    }
    // Must not block: this runs on the UDP rx task, which drops packets while
    // it is not reading the socket.
    if (audio_engine_v2_push_pcm(
            &state->engine_v2, epoch, timestamp + (uint32_t)offset,
            &pcm[offset * (size_t)channels], chunk, (uint8_t)channels)) {
      audio_trace_pcm(epoch, timestamp + (uint32_t)offset);
      pushed = true;
    }
  }
  return pushed;
}

bool audio_stream_process_accepted_frame(audio_receiver_state_t *state,
                                         uint32_t timestamp,
                                         const uint8_t *audio_data,
                                         size_t audio_len) {
  if (!state) {
    return false;
  }

  size_t capacity_samples = 0;
  int16_t *decode_buffer =
      audio_buffer_get_decode_buffer(&state->buffer, &capacity_samples);
  if (!decode_buffer || capacity_samples == 0) {
    return false;
  }

  // A second SETUP on a running stream recreates the decoder.
  if (!state->decoder_mutex ||
      xSemaphoreTake(state->decoder_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
    return false;
  }
  if (!state->decoder) {
    xSemaphoreGive(state->decoder_mutex);
    return false;
  }
  audio_decode_info_t info = {0};
  int decoded_samples =
      audio_decoder_decode(state->decoder, audio_data, audio_len, decode_buffer,
                           capacity_samples, &info);
  if (decoded_samples <= 0) {
    xSemaphoreGive(state->decoder_mutex);
    return false;
  }

  int channels =
      info.channels > 0 ? info.channels : state->stream->format.channels;
  if (channels <= 0) {
    channels = 2;
  }

  apply_aac_transient_mute(state, audio_stream_aac_prime_mute_wanted(state),
                           decode_buffer, (size_t)decoded_samples, channels);
  xSemaphoreGive(state->decoder_mutex);

  // Re-check the gates after decode.  A concurrent seek/anchor flush (RTSP
  // task) can arm the RTP window gates (discard_before_rtp /
  // discard_above_rtp, Path B) and flush the ring while this frame was being
  // decrypted/decoded.  Use the read-only predicate so a
  // stale mid-flight frame is dropped without disarming a gate a concurrent
  // seek just armed (which would let later backlog through).
  if (timestamp_is_gated(state, timestamp)) {
    return false;
  }

  state->stats.packets_decoded++;
  return audio_stream_push_timeline_pcm(state, timestamp, decode_buffer,
                                        (size_t)decoded_samples, channels);
}

bool audio_stream_process_frame(audio_receiver_state_t *state,
                                uint32_t timestamp, const uint8_t *audio_data,
                                size_t audio_len) {
  if (!audio_stream_accept_timestamp(state, timestamp)) {
    return false;
  }
  return audio_stream_process_accepted_frame(state, timestamp, audio_data,
                                             audio_len);
}

bool audio_stream_decode_encoded_packet(audio_receiver_state_t *state,
                                        const audio_encoded_packet_t *packet) {
  if (!state || !packet || !packet->payload || packet->payload_len == 0) {
    return false;
  }

  uint32_t rtp = packet->rtp_timestamp;
  if (__atomic_load_n(&debug_step_epoch, __ATOMIC_ACQUIRE) == packet->epoch) {
    rtp += (uint32_t)__atomic_load_n(&debug_step_samples, __ATOMIC_RELAXED);
  }

  // The decoder is destroyed and recreated by audio_receiver_set_format() on
  // the RTSP task, so the worker must hold the mutex across the whole decode.
  if (!state->decoder_mutex ||
      xSemaphoreTake(state->decoder_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
    return false;
  }

  if (!state->decoder || !state->engine_v2_ready ||
      !audio_epoch_matches(&state->engine_v2.epoch, packet->epoch)) {
    xSemaphoreGive(state->decoder_mutex);
    return false;
  }

  // Shared scratch with the realtime path.  Only one of the two stream types
  // is ever active, so there is no contention for it.
  size_t capacity_samples = 0;
  int16_t *decode_buffer =
      audio_buffer_get_decode_buffer(&state->buffer, &capacity_samples);
  if (!decode_buffer || capacity_samples == 0) {
    xSemaphoreGive(state->decoder_mutex);
    return false;
  }

  // The first frame of the next track. A restarted decoder plays it without the
  // old track's tail mixed in, so there is nothing to silence.
  const bool track_start =
      state->aac_diag_rtp_valid && state->aac_diag_epoch == packet->epoch &&
      audio_splice_track_start(&state->splice, &state->engine_v2,
                               state->aac_diag_last_rtp, rtp);
  const bool forward =
      track_start && (int32_t)(rtp - state->aac_diag_last_rtp) > 0;
  const bool clean_start = track_start && audio_decoder_restart(state->decoder);

  audio_decode_info_t info = {0};
  const int decoded_samples =
      audio_decoder_decode(state->decoder, packet->payload, packet->payload_len,
                           decode_buffer, capacity_samples, &info);
  if (decoded_samples <= 0) {
    (void)__atomic_add_fetch(&state->engine_v2.diag_decode_fail, 1U,
                             __ATOMIC_RELAXED);
    xSemaphoreGive(state->decoder_mutex);
    return false;
  }

  int channels =
      info.channels > 0 ? info.channels : state->stream->format.channels;
  if (channels <= 0) {
    channels = 2;
  }

  // Decoded frames must advance by exactly one timeline frame.  A break means a
  // packet was lost or reordered, which the timeline will show as a hole, or a
  // seek or flush.  Either way the decoder's overlap buffers hold the wrong
  // audio, so the next frames are silenced.  A pause resumed in sequence is
  // not a break: the phone carries on from where it stopped, and muting there
  // cut a hole where its new frames joined the buffered ones.
  const uint32_t frame_samples = state->engine_v2.timeline.frame_samples;
  bool off_grid = false;
  if (state->aac_diag_rtp_valid) {
    const int32_t delta = (int32_t)(rtp - state->aac_diag_last_rtp);
    if (state->aac_diag_epoch != packet->epoch) {
      state->aac_prime_left = AAC_PRIME_FRAMES;
    } else if (delta != (int32_t)frame_samples) {
      off_grid = frame_samples && delta % (int32_t)frame_samples != 0;
      ESP_LOGW(TAG,
               "RTP step %" PRId32 " at rtp=%" PRIu32 " (expected %" PRIu32 ")",
               delta, rtp, frame_samples);
      state->aac_prime_left = clean_start ? 0U : AAC_PRIME_FRAMES;
    }
  }
  state->aac_diag_epoch = packet->epoch;
  state->aac_diag_last_rtp = rtp;
  state->aac_diag_rtp_valid = true;

  mute_after_break(state, decode_buffer, (size_t)decoded_samples, channels);
  xSemaphoreGive(state->decoder_mutex);

  (void)__atomic_add_fetch(&state->engine_v2.diag_decode_ok, 1U,
                           __ATOMIC_RELAXED);

  // Re-check the gates: a concurrent seek can have armed them while this
  // frame was in the decoder.
  if (timestamp_is_gated(state, rtp)) {
    return false;
  }

  // The old track ends here, inside audio already queued.
  const audio_splice_cut_t cut =
      audio_splice_track_cut_at(&state->splice, &state->engine_v2,
                                packet->epoch, rtp, track_start, forward);
  if (cut == AUDIO_SPLICE_CUT_SKIP) {
    state->stats.packets_decoded++;
    return true;
  }
  if (cut != AUDIO_SPLICE_CUT_NONE) {
    audio_splice_track_cut(&state->splice, &state->engine_v2, packet->epoch,
                           rtp, decode_buffer, (size_t)decoded_samples,
                           (uint8_t)channels, cut == AUDIO_SPLICE_CUT_INSIDE);
  }

  // Record actual grid conflicts in either direction after both gates. Only a
  // frame that cannot be joined waits for the ring to drain.
  if (off_grid && !audio_splice_ready(&state->splice, &state->engine_v2) &&
      audio_timeline_phase_blocked(&state->engine_v2.timeline, packet->epoch,
                                   rtp)) {
    audio_trace_track_blocked(packet->epoch, rtp);
  }
  if (!audio_splice_push(&state->splice, &state->engine_v2, packet->epoch, rtp,
                         decode_buffer, (size_t)decoded_samples,
                         (uint8_t)channels, AUDIO_DECODE_PUSH_TIMEOUT_MS)) {
    return false;
  }

  audio_trace_pcm(packet->epoch, rtp);
  // The arrival was already counted by the TCP reader that enqueued it; this
  // path owns the decode side of the tally.
  state->stats.packets_decoded++;
  return true;
}

audio_stream_t *audio_stream_create_realtime(void) {
  audio_stream_t *stream = calloc(1, sizeof(*stream));
  if (!stream) {
    return NULL;
  }

  stream->ops = &audio_stream_realtime_ops;
  stream->type = AUDIO_STREAM_REALTIME;
  return stream;
}

audio_stream_t *audio_stream_create_buffered(void) {
  audio_stream_t *stream = calloc(1, sizeof(*stream));
  if (!stream) {
    return NULL;
  }

  stream->ops = &audio_stream_buffered_ops;
  stream->type = AUDIO_STREAM_BUFFERED;
  return stream;
}

void audio_stream_destroy(audio_stream_t *stream) {
  if (!stream) {
    return;
  }

  if (stream->ops && stream->ops->destroy) {
    stream->ops->destroy(stream);
    return;
  }

  free(stream);
}

bool audio_stream_uses_buffer(audio_stream_type_t type) {
  return type == AUDIO_STREAM_BUFFERED;
}
