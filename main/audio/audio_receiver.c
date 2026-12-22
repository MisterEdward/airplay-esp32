// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "audio_receiver.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "audio_align.h"
#include "audio_trace.h"
#include "esp_timer.h"

#include "audio_buffer.h"
#include "audio_decoder.h"
#include "audio_play_request.h"
#include "audio_output.h"
#include "audio_receiver_internal.h"
#include "audio_stream.h"
#include "audio_timing.h"
#include "ntp_clock.h"
#include "ptp_clock.h"

#define DEFAULT_SAMPLE_RATE     44100
#define DEFAULT_CHANNELS        2
#define DEFAULT_BITS_PER_SAMPLE 16
#define DEFAULT_FRAME_SIZE      352
#define DECRYPT_BUFFER_SIZE     8192

static const char *TAG = "audio_recv";

static audio_receiver_state_t receiver = {0};
// Crossfade a locked PTP handover instead of a silent re-acquisition.
// Edward heard no gap on group rejoins (18 Dec 2026); blend=0 turns it off.
static bool blend_enabled = true;
static uint32_t control_generation;

void audio_receiver_set_blend(bool enabled) {
  __atomic_store_n(&blend_enabled, enabled, __ATOMIC_RELEASE);
}

bool audio_receiver_get_blend(void) {
  return __atomic_load_n(&blend_enabled, __ATOMIC_ACQUIRE);
}

static uint32_t control_version(void) {
  return __atomic_load_n(&control_generation, __ATOMIC_ACQUIRE);
}

static void invalidate_overlap(void) {
  __atomic_add_fetch(&control_generation, 1, __ATOMIC_ACQ_REL);
}

// Set when an AirPlay session holds the audio path. Reported on the edges only:
// SETUP can restate the format mid-session, and the arbitration downstream ends
// a Sendspin stream, which is not something to repeat per track.
static audio_receiver_activity_cb_t s_activity_cb = NULL;
static bool s_session_active = false;
// The claim and the release arrive from different RTSP tasks -- a TEARDOWN on
// one connection races the SETUP that replaced it -- so the edge test has to be
// atomic even though the flag is a bool.
static portMUX_TYPE s_activity_mux = portMUX_INITIALIZER_UNLOCKED;

void audio_receiver_set_activity_callback(audio_receiver_activity_cb_t cb) {
  s_activity_cb = cb;
}

static void set_session_active(bool active) {
  bool changed = false;
  taskENTER_CRITICAL(&s_activity_mux);
  if (s_session_active != active) {
    s_session_active = active;
    changed = true;
  }
  taskEXIT_CRITICAL(&s_activity_mux);
  // Outside the critical section: the listener hands the output over, which
  // joins a task and talks to the amplifier over I2C.
  if (changed && s_activity_cb) {
    s_activity_cb(active);
  }
}

void audio_receiver_end_session(void) {
  set_session_active(false);
}

static void audio_receiver_reset_stats(void) {
  memset(&receiver.stats, 0, sizeof(receiver.stats));
}

static void audio_receiver_reset_resend_state(void) {
  // The realtime receive task owns the tracker and resets it before its next
  // packet, so a flush cannot tear it from under a packet being counted.
  __atomic_add_fetch(&receiver.resend_generation, 1U, __ATOMIC_RELEASE);
  receiver.last_resend_error_time_us = 0;
}

static void audio_receiver_reset_blocks(void) {
  receiver.blocks_read = 0;
  receiver.blocks_read_in_sequence = 0;
}

static void audio_receiver_copy_stream_state(audio_stream_t *dst,
                                             const audio_stream_t *src) {
  if (!dst || !src) {
    return;
  }

  dst->format = src->format;
  dst->encrypt = src->encrypt;
}

// True when the PCM timeline owns playback.  Both stream types use it; they
// never run at the same time, and the engine is re-pointed at the right codec
// frame length when each one starts.
static inline bool engine_v2_active(void) {
  return receiver.engine_v2_ready && receiver.stream;
}

// AAC frames are always 1024 samples.  ALAC packet length comes from the SDP
// (`a=fmtp` frame length), 352 on every sender seen so far.
static uint32_t engine_v2_frame_samples(audio_stream_type_t type,
                                        const audio_stream_t *stream) {
  if (type == AUDIO_STREAM_BUFFERED) {
    return AUDIO_TIMELINE_FRAME_SAMPLES;
  }
  return stream->format.frame_size > 0 ? (uint32_t)stream->format.frame_size
                                       : AUDIO_TIMELINE_RT_FRAME_SAMPLES;
}

static void audio_receiver_reset_engine_v2(void);

// Create the engine on first use.  It costs ~790 KB of PSRAM, and it is never
// torn down afterwards: the playback task calls audio_engine_v2_render() on
// every I2S refill and freeing the timeline underneath it would race.  The
// slot pool is therefore sized once for the longest frame either codec uses,
// and switching streams only re-points the addressing quantum -- 192 slots
// hold ~4.5 s of AAC or ~1.5 s of ALAC.
static esp_err_t audio_receiver_ensure_engine_v2(audio_stream_type_t type) {
  audio_stream_t *stream = type == AUDIO_STREAM_BUFFERED
                               ? receiver.buffered_stream
                               : receiver.realtime_stream;
  if (!stream) {
    return ESP_ERR_INVALID_STATE;
  }

  if (!receiver.decoder_mutex) {
    receiver.decoder_mutex = xSemaphoreCreateMutex();
    if (!receiver.decoder_mutex) {
      ESP_LOGE(TAG, "Failed to create decoder mutex");
      return ESP_ERR_NO_MEM;
    }
  }

  if (!receiver.engine_v2_ready) {
    esp_err_t err = audio_engine_v2_init(&receiver.engine_v2, &stream->format,
                                         AUDIO_TIMELINE_FRAME_SAMPLES,
                                         AUDIO_V2_TIMELINE_BLOCKS);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "Engine init failed: %s", esp_err_to_name(err));
      return err;
    }
    if (!audio_splice_init(&receiver.splice)) {
      ESP_LOGW(TAG, "No PSRAM to join RTP steps");
    }
    receiver.engine_v2_ready = true;
  }

  const uint32_t frame_samples = engine_v2_frame_samples(type, stream);

  if (receiver.engine_v2.timeline.frame_samples != frame_samples) {
    // Bump the epoch and drop queued work *before* the pool is re-cut.  The
    // re-cut moves every slot address, and a decode worker or the playback
    // task can still be copying through a pointer it took under the old
    // stride.  A stale epoch makes new pushes fail immediately, which lets
    // the re-cut wait the stragglers out instead of racing them.  The
    // outgoing stream's clock map and cursor describe nothing the timeline
    // still holds either.
    audio_receiver_reset_engine_v2();
  }

  if (!audio_engine_v2_set_frame_samples(&receiver.engine_v2, frame_samples)) {
    return ESP_ERR_INVALID_ARG;
  }

  // Realtime decodes inline on the rx task; only buffered offloads.
  if (type == AUDIO_STREAM_BUFFERED && !receiver.decode_worker) {
    // The worker is torn down by audio_receiver_stop() together with the
    // decoder it uses, so it is recreated on every buffered SETUP.
    esp_err_t err =
        audio_decode_worker_create(&receiver, &receiver.decode_worker);
    if (err != ESP_OK) {
      ESP_LOGE(TAG, "Decode worker create failed: %s", esp_err_to_name(err));
      return err;
    }
  }

  return ESP_OK;
}

// Whoever changes the pending anchor or acts on it holds this. The render task
// arms one as soon as the clock allows, which could otherwise fall between the
// control task's "not armed yet" and its clearing of the old map: that wiped
// the map just installed, and nothing armed it again (silence until the next
// anchor). The render task only tries: it asks again 8 ms later.
static SemaphoreHandle_t anchor_mutex;

// Discard everything buffered for the buffered path and wait for a fresh
// anchor.  Advancing the epoch invalidates in-flight decode jobs and the whole
// timeline in one step, so no stale PCM can reach the new segment.
static void audio_receiver_reset_engine_v2(void) {
  invalidate_overlap();
  if (!receiver.engine_v2_ready) {
    return;
  }
  audio_decode_worker_discard_pending(receiver.decode_worker);
  xSemaphoreTake(anchor_mutex, portMAX_DELAY);
  audio_trace_epoch(
      audio_engine_v2_begin_epoch(&receiver.engine_v2, esp_timer_get_time()));
  // aac_diag_rtp_valid stays set: the first frame of the new epoch then
  // differs from the last one decoded in epoch, which primes the decoder
  // (audio_stream_decode_encoded_packet()). The AAC decoder is not reset by
  // a flush, so its overlap buffers still hold the old position.
  // aac_prime_left is left alone too: the decode worker owns it under the
  // decoder mutex, and may already have primed a frame of the new epoch.
  receiver.engine_v2_anchor_pending = false;
  xSemaphoreGive(anchor_mutex);
  receiver.handover = (audio_handover_t){0};
}

// Local -> sender clock offset, and whether that clock is actually locked.
//
// The sender's anchor timestamps are PTP for AirPlay 2 (control packet 0x57)
// and NTP for AirPlay 1 (0x54), so the engine cannot assume PTP the way it did
// while only the buffered path used it.  Which one applies is decided by the
// anchor itself, not by whichever clock happens to be locked: a PTP lock left
// over from a previous session (or kept alive by another sender on the
// network) would otherwise map an AirPlay 1 anchor into the PTP timeline, and
// vice versa, putting every block decades from its real playout time.  Like
// compute_early_us() in audio_timing.c this must be re-read on every render:
// before a lock the offset is 0, and freezing that value places the anchor
// days from local time and wraps the int32 RTP delta.
// An armed buffered start that has not played yet may use holdover or a
// provisional offset (fast start). The first full lock then corrects it like
// a holdover: continue, crossfade or re-acquire.
static bool start_may_bridge(void) {
  const audio_engine_v2_t *e = &receiver.engine_v2;
  return receiver.stream == receiver.buffered_stream &&
         !receiver.engine_v2_anchor_pending && e->playing && e->clock_map.valid;
}

static int64_t audio_receiver_network_offset_ns(bool *locked, bool *bridged,
                                                size_t frames,
                                                ptp_playout_t *how) {
  const audio_engine_v2_t *e = &receiver.engine_v2;
  *bridged = false;
  *how = PTP_UNAVAILABLE;
  if (!receiver.engine_v2_anchor_uses_ptp) {
    *locked = ntp_clock_is_locked();
    return *locked ? ntp_clock_get_offset_ns() : 0;
  }
  int64_t offset;
  const uint64_t id = receiver.engine_v2_anchor_clock_id;
  ptp_playout_t state;
  if (e->scheduler.state == AUDIO_SCHED_PLAYING) {
    const bool continuing = receiver.stream == receiver.buffered_stream &&
                            !receiver.engine_v2_anchor_pending && e->playing &&
                            e->clock_map.valid;
    state = audio_handover_read(&receiver.handover, id, continuing, frames,
                                &offset);
  } else if (start_may_bridge()) {
    state = ptp_clock_start_playout(id, &offset);
  } else {
    state = ptp_clock_playout(id, false, &offset);
  }
  *how = state;
  *locked = state == PTP_LOCKED;
  *bridged = state == PTP_HOLDOVER || state == PTP_PROVISIONAL;
  return offset;
}

// Publish the pending anchor once a network clock is usable.  Before the first
// lock the offset is 0, which would place the anchor days away from local time
// and wrap the int32 RTP delta into a meaningless position.
// Retried from the playback task; re-arming with identical values is a no-op.
bool audio_receiver_anchor_shift(int64_t *shift_ns) {
  return receiver.engine_v2_ready && !receiver.engine_v2_anchor_pending &&
         audio_engine_v2_anchor_shift(&receiver.engine_v2, shift_ns);
}

// Local time of the anchor's arrival, moved along with the anchor.
static int64_t anchor_local_us(void) {
  int64_t shift_ns = 0;
  (void)audio_receiver_anchor_shift(&shift_ns);
  return (receiver.timing.anchor_local_time_ns + shift_ns) / 1000LL;
}

// Caller holds anchor_mutex.
static void arm_anchor(void) {
  if (!receiver.engine_v2_anchor_pending) {
    return;
  }
  bool usable;
  if (!receiver.engine_v2_anchor_uses_ptp) {
    usable = ntp_clock_is_locked();
  } else if (ptp_clock_is_locked()) {
    usable = true;
  } else {
    // Fast start: arm a buffered anchor on holdover or a provisional offset.
    int64_t offset;
    usable = receiver.stream == receiver.buffered_stream &&
             ptp_clock_start_playout(receiver.engine_v2_anchor_clock_id,
                                     &offset) != PTP_UNAVAILABLE;
  }
  if (!usable) {
    return;
  }
  if (audio_engine_v2_set_anchor(&receiver.engine_v2,
                                 receiver.engine_v2_anchor_rtp,
                                 receiver.engine_v2_anchor_network_ns,
                                 receiver.engine_v2_playout_offset_ns)) {
    if (receiver.engine_v2_anchor_local &&
        receiver.stream == receiver.buffered_stream) {
      audio_engine_v2_allow_late_start(&receiver.engine_v2);
    }
    receiver.engine_v2_anchor_pending = false;
  }
}

static void render_arm_anchor(void) {
  if (receiver.engine_v2_anchor_pending &&
      xSemaphoreTake(anchor_mutex, 0) == pdTRUE) {
    arm_anchor();
    xSemaphoreGive(anchor_mutex);
  }
}

typedef struct {
  uint32_t rtp;
  uint64_t network_ns;
  uint64_t clock_id; // 0 on the AirPlay 1 sync path, which runs on NTP
  int64_t playout_offset_ns;
  bool local;
} anchor_request_t;

static void publish_anchor(const anchor_request_t *a) {
  xSemaphoreTake(anchor_mutex, portMAX_DELAY);
  receiver.engine_v2_anchor_rtp = a->rtp;
  receiver.engine_v2_anchor_network_ns = a->network_ns;
  receiver.engine_v2_anchor_local = a->local;
  receiver.engine_v2_anchor_uses_ptp = a->clock_id != 0;
  receiver.engine_v2_anchor_clock_id = a->clock_id;
  receiver.engine_v2_playout_offset_ns = a->playout_offset_ns;
  receiver.engine_v2_anchor_pending = true;
  arm_anchor();
  if (receiver.engine_v2_anchor_pending) {
    // No usable clock yet.  Keep the buffered PCM and wait rather than
    // discarding a full pre-buffer.
    audio_engine_v2_wait_for_anchor(&receiver.engine_v2, esp_timer_get_time());
  }
  xSemaphoreGive(anchor_mutex);
}

esp_err_t audio_receiver_init(void) {
  if (receiver.buffer.decode_buffer) {
    return ESP_OK;
  }

  if (!anchor_mutex && !(anchor_mutex = xSemaphoreCreateMutex())) {
    return ESP_ERR_NO_MEM;
  }
  receiver.realtime_stream = audio_stream_create_realtime();
  if (receiver.realtime_stream) {
    receiver.realtime_stream->ctx = &receiver;
  }
  receiver.buffered_stream = audio_stream_create_buffered();
  if (receiver.buffered_stream) {
    receiver.buffered_stream->ctx = &receiver;
  }
  if (!receiver.realtime_stream || !receiver.buffered_stream) {
    ESP_LOGE(TAG, "Failed to allocate audio streams");
    audio_stream_destroy(receiver.realtime_stream);
    audio_stream_destroy(receiver.buffered_stream);
    receiver.realtime_stream = NULL;
    receiver.buffered_stream = NULL;
    return ESP_ERR_NO_MEM;
  }

  receiver.stream = receiver.realtime_stream;

  audio_format_t default_format = {0};
  strcpy(default_format.codec, "AppleLossless");
  default_format.sample_rate = DEFAULT_SAMPLE_RATE;
  default_format.channels = DEFAULT_CHANNELS;
  default_format.bits_per_sample = DEFAULT_BITS_PER_SAMPLE;
  default_format.frame_size = DEFAULT_FRAME_SIZE;

  receiver.realtime_stream->format = default_format;
  receiver.buffered_stream->format = default_format;

  esp_err_t err = audio_buffer_init(&receiver.buffer);
  if (err != ESP_OK) {
    audio_stream_destroy(receiver.realtime_stream);
    audio_stream_destroy(receiver.buffered_stream);
    receiver.realtime_stream = NULL;
    receiver.buffered_stream = NULL;
    return err;
  }

  receiver.decrypt_buffer_size = DECRYPT_BUFFER_SIZE;
#ifdef CONFIG_SPIRAM
  receiver.decrypt_buffer = heap_caps_malloc(
      receiver.decrypt_buffer_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
  if (!receiver.decrypt_buffer) {
    receiver.decrypt_buffer = malloc(receiver.decrypt_buffer_size);
  }
  if (!receiver.decrypt_buffer) {
    ESP_LOGE(TAG, "Failed to allocate decrypt buffer");
    audio_buffer_deinit(&receiver.buffer);
    audio_stream_destroy(receiver.realtime_stream);
    audio_stream_destroy(receiver.buffered_stream);
    receiver.realtime_stream = NULL;
    receiver.buffered_stream = NULL;
    return ESP_ERR_NO_MEM;
  }

  audio_timing_init(&receiver.timing);

  receiver.buffered_listen_socket = -1;
  receiver.buffered_client_socket = -1;

  audio_receiver_reset_blocks();
  if (!audio_trace_init())
    ESP_LOGW(TAG, "Interruption history disabled: no memory");
  // Optional. A failed reservation must not prevent live playback or USB.
  if (!audio_receiver_set_history(true))
    ESP_LOGW(TAG, "Resume history disabled: 176 KiB PSRAM unavailable");

  return ESP_OK;
}

void audio_receiver_set_format(const audio_format_t *format) {
  if (!format) {
    return;
  }
  if (!receiver.realtime_stream || !receiver.buffered_stream) {
    return;
  }

  receiver.realtime_stream->format = *format;
  receiver.buffered_stream->format = *format;

  // The decode worker task may be inside audio_decoder_decode() right now.
  if (receiver.decoder_mutex) {
    xSemaphoreTake(receiver.decoder_mutex, portMAX_DELAY);
  }
  audio_decoder_destroy(receiver.decoder);
  receiver.decoder = NULL;

  audio_decoder_config_t cfg = {.format = *format};
  receiver.decoder = audio_decoder_create(&cfg);
  if (receiver.decoder_mutex) {
    xSemaphoreGive(receiver.decoder_mutex);
  }
  if (!receiver.decoder) {
    ESP_LOGW(TAG, "Decoder not initialized for codec: %s", format->codec);
  }

  if (receiver.engine_v2_ready) {
    audio_engine_v2_set_format(&receiver.engine_v2, format);
  }
  audio_output_set_source_rate(format->sample_rate);
  set_session_active(true);
}

void audio_receiver_set_encryption(const audio_encrypt_t *encrypt) {
  if (!receiver.realtime_stream || !receiver.buffered_stream) {
    return;
  }
  if (encrypt) {
    receiver.realtime_stream->encrypt = *encrypt;
    receiver.buffered_stream->encrypt = *encrypt;
  } else {
    memset(&receiver.realtime_stream->encrypt, 0,
           sizeof(receiver.realtime_stream->encrypt));
    memset(&receiver.buffered_stream->encrypt, 0,
           sizeof(receiver.buffered_stream->encrypt));
  }
}

void audio_receiver_set_playout_latency_samples(uint32_t latency_samples) {
  audio_timing_set_playout_latency(&receiver.timing, latency_samples);
}

void audio_receiver_set_output_latency_us(uint32_t latency_us) {
  audio_timing_set_output_latency(&receiver.timing, latency_us);
}

uint32_t audio_receiver_get_output_latency_us(void) {
  return audio_timing_get_output_latency(&receiver.timing);
}

uint32_t audio_receiver_get_hardware_latency_us(void) {
  return audio_timing_get_hardware_latency();
}

uint32_t audio_receiver_get_advertised_latency_us(void) {
  return audio_timing_get_advertised_latency(&receiver.timing);
}

static bool anchor_guard = true;
static bool seq_gate = true;
static bool history_enabled;
static int16_t *history_pcm;

bool audio_receiver_get_history(void) {
  return __atomic_load_n(&history_enabled, __ATOMIC_ACQUIRE);
}

static void apply_history_mode(void) {
  if (receiver.engine_v2_ready) {
    bool buffered = receiver.stream == receiver.buffered_stream;
    audio_timeline_set_history(
        &receiver.engine_v2.timeline,
        buffered && audio_receiver_get_history() ? history_pcm : NULL);
  }
}

bool audio_receiver_debug_drop_aac(bool arm) {
  return receiver.engine_v2_ready &&
         (!arm ||
          (receiver.stream && receiver.stream == receiver.buffered_stream)) &&
         audio_engine_v2_debug_drop_aac(&receiver.engine_v2, arm);
}

bool audio_receiver_debug_step_aac(int32_t samples) {
  if (!receiver.engine_v2_ready || !receiver.stream ||
      receiver.stream != receiver.buffered_stream) {
    return false;
  }
  audio_stream_debug_step(audio_epoch_get(&receiver.engine_v2.epoch), samples);
  return true;
}

bool audio_receiver_set_history(bool enabled) {
  // Reserve at receiver init, before HTTP starts. An explicit enable can
  // retry after a failed allocation. Keep storage across toggles so a
  // render copy can finish safely after a disable. Never use internal RAM.
  if (enabled && !history_pcm) {
#ifdef CONFIG_SPIRAM
    history_pcm = heap_caps_malloc(
        AUDIO_HISTORY_FRAMES * AUDIO_V2_MAX_CHANNELS * sizeof(*history_pcm),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#endif
    if (!history_pcm)
      return false;
  }
  __atomic_store_n(&history_enabled, enabled, __ATOMIC_RELEASE);
  apply_history_mode();
  return true;
}

bool audio_receiver_get_seq_gate(void) {
  return __atomic_load_n(&seq_gate, __ATOMIC_RELAXED);
}

void audio_receiver_set_seq_gate(bool enable) {
  __atomic_store_n(&seq_gate, enable, __ATOMIC_RELAXED);
}

bool audio_receiver_get_anchor_guard(void) {
  return __atomic_load_n(&anchor_guard, __ATOMIC_RELAXED);
}

void audio_receiver_set_anchor_guard(bool enable) {
  __atomic_store_n(&anchor_guard, enable, __ATOMIC_RELAXED);
}

void audio_receiver_set_anchor_time(uint64_t clock_id, uint64_t network_time_ns,
                                    uint32_t rtp_time) {
  audio_receiver_set_rate_anchor(clock_id, network_time_ns, rtp_time, false,
                                 false);
}

void audio_receiver_set_rate_anchor(uint64_t clock_id, uint64_t network_time_ns,
                                    uint32_t rtp_time, bool resuming,
                                    bool local) {
  invalidate_overlap();
  if (!receiver.stream) {
    return;
  }

  int sample_rate = receiver.stream->format.sample_rate;
  if (sample_rate <= 0) {
    sample_rate = 44100;
  }
  // Window size for the upper RTP gate: 10 s of samples.  Large enough that
  // a normal 2-4 s pre-buffer passes, but small enough to reject stale frames
  // left in the TCP socket buffer after a backward seek.
  const uint32_t gate_window = (uint32_t)(10 * sample_rate);
  const int32_t seek_threshold = 5 * sample_rate;

  // --- Phase 1: Arm the RTP gates ----------------------------------------
  //
  // The per-RTP gates filter by timestamp range.  They are armed before
  // anything else here: on single-core ESP32-S2, ESP_LOGI can yield to the
  // scheduler, and the TCP task must not queue stale frames in that gap.
  bool gates_armed = false;

  // Path A: seek_flush set arm_gate_on_next_anchor because the buffer was
  // already empty when the flush happened (forward-seek).
  if (receiver.arm_gate_on_next_anchor) {
    receiver.arm_gate_on_next_anchor = false;
    // Once the backlog gate has seen the sequence break, the reader is on the
    // new position, and an iPhone may have streamed well over 10 s of it by
    // now. The upper gate only disarms on a frame that passes it, so a bound
    // below what has already been read would reject every frame from here
    // on. It is measured from the newest frame read instead.
    uint32_t above_from = rtp_time;
    const uint32_t last_read = receiver.stats.last_timestamp;
    if (receiver.engine_v2_ready && receiver.seek_backlog_ended &&
        (int32_t)(last_read - rtp_time) > 0) {
      above_from = last_read;
    }
    receiver.seek_backlog_valid = false;
    receiver.seek_backlog_ended = false;
    receiver.discard_before_rtp = rtp_time;
    receiver.discard_before_rtp_valid = true;
    receiver.discard_above_rtp = above_from + gate_window;
    receiver.discard_above_rtp_valid = true;
    gates_armed = true;
    ESP_LOGI(
        TAG, "RTP gates armed on anchor: discard_before=%lu discard_above=%lu",
        (unsigned long)rtp_time, (unsigned long)(above_from + gate_window));
    // What arrived between the flush and this anchor was kept: an iPhone
    // streams the new position for seconds before it sends the anchor, and
    // rejecting it all left the start waiting for the clock to reach the
    // first frame kept, 6-9 s of silence after a seek.  Blocks before the
    // anchor are of no use. A 10 s upper bound would cut a hole into the
    // phone's valid pre-buffer, so allow room for all queued data.
    if (receiver.engine_v2_ready) {
      audio_timeline_t *timeline = &receiver.engine_v2.timeline;
      const uint32_t epoch = audio_epoch_get(&receiver.engine_v2.epoch);
      // Allow the whole compressed queue, the PCM ring and the TCP
      // window. A phone may have sent much more than 10 s of valid audio.
      // Only a different RTP space can be farther ahead than all three.
      const bool guard = receiver.stream == receiver.buffered_stream &&
                         audio_receiver_get_anchor_guard();
      const uint32_t span =
          guard
              ? gate_window + (AUDIO_DECODE_QUEUE_DEPTH + timeline->capacity) *
                                  timeline->frame_samples
              : 0U;
      const size_t stale =
          audio_timeline_trim_for_anchor(timeline, epoch, rtp_time, span);
      if (stale > 0U) {
        ESP_LOGI(TAG, "Dropped %u blocks outside the anchor window",
                 (unsigned)stale);
      }
    }
  }

  // Path B: Anchor-change detection — the phone changed track with a
  // PAUSE → RESUME cycle but no FLUSHBUFFERED.
  //
  // Compare the new anchor against the EXPECTED current playback position
  // (old_anchor_rtp + elapsed_time × sample_rate), NOT against the raw old
  // anchor.  The raw old anchor was set at the start of the previous play
  // segment; comparing against it gives a delta equal to (elapsed_play_time +
  // new_anchor_lead_time), which easily exceeds the 5-second threshold on a
  // normal pause/resume within the same track — causing a false flush that
  // empties valid pre-buffered frames and produces 6+ seconds of silence.
  // Using the expected position instead, normal resume gives a delta of only
  // the anchor's lead-time offset (< 2 s), while a real track-change or seek
  // gives a huge delta (many minutes).
  if (!gates_armed && receiver.timing.anchor_valid) {
    // Choose reference point for the seek-detection comparison:
    //   - If we have a pause snapshot, use it. The snapshot was taken at the
    //     exact moment the sender said PAUSE, so it reflects the true pause
    //     position rather than a wall-clock estimate that keeps running during
    //     the pause and overshoots by (pause_duration x sample_rate).
    //   - Otherwise fall back to the elapsed-time estimate (covers the edge
    //     case where a track changes without a prior PAUSE signal).
    uint32_t reference_rtp;
    bool have_snapshot = receiver.paused_rtp_valid;
    if (have_snapshot) {
      reference_rtp = receiver.paused_rtp;
      receiver.paused_rtp_valid = false; // one-shot: consume after use
      // Compute the pause duration from the RTP snapshot so we can notify
      // the PTP clock without tracking a separate wall-clock timestamp.
      // anchor_local_time_ns/1000 is the µs when the anchor was set;
      // adding the played-sample offset gives the µs when play paused.
      int32_t played =
          (int32_t)(reference_rtp - receiver.timing.anchor_rtp_time);
      int64_t pause_time_us =
          anchor_local_us() + (int64_t)played * 1000000LL / sample_rate;
      int64_t pause_us = esp_timer_get_time() - pause_time_us;
      ptp_clock_notify_resume((pause_us > 0) ? (uint32_t)(pause_us / 1000LL)
                                             : 0);
      ESP_LOGD(TAG, "Path B: pause snapshot rtp=%lu pause=%.1f s",
               (unsigned long)reference_rtp, (float)pause_us / 1e6f);
    } else {
      int64_t elapsed_us = esp_timer_get_time() - anchor_local_us();
      if (elapsed_us < 0) {
        elapsed_us = 0;
      }
      // Cap elapsed to prevent int64 overflow on very long pauses.
      if (elapsed_us > 600000000LL) {
        elapsed_us = 600000000LL;
      }
      int32_t elapsed_samples =
          (int32_t)((elapsed_us * (int64_t)sample_rate) / 1000000LL);
      reference_rtp =
          receiver.timing.anchor_rtp_time + (uint32_t)elapsed_samples;
    }
    // A rapid Play can cancel the pause ramp before a snapshot exists.
    // Count that miss without authorizing the elapsed-time estimate.
    if ((have_snapshot || resuming) &&
        receiver.stream == receiver.buffered_stream &&
        receiver.engine_v2_ready) {
      audio_engine_v2_t *engine = &receiver.engine_v2;
      audio_timeline_resume_history(&engine->timeline,
                                    audio_epoch_get(&engine->epoch),
                                    reference_rtp, rtp_time, have_snapshot);
    }
    // The previous anchor is still the one in force here.
    int64_t shift_ns = 0;
    (void)audio_receiver_anchor_shift(&shift_ns);
    int32_t delta = audio_align_anchor_jump(
        rtp_time, reference_rtp,
        (uint32_t)(shift_ns / 1000LL * sample_rate / 1000000LL));
    int32_t abs_delta = delta < 0 ? -delta : delta;
    if (abs_delta > seek_threshold) {
      ESP_LOGI(TAG,
               "Anchor change detected: ref_rtp=%lu new_rtp=%lu "
               "delta=%ld samples (%.1f s) - flushing & arming gates",
               (unsigned long)reference_rtp, (unsigned long)rtp_time,
               (long)delta, (float)delta / sample_rate);
      audio_receiver_reset_engine_v2();
      receiver.blocks_read_in_sequence = 0;
      receiver.discard_before_rtp = rtp_time;
      receiver.discard_before_rtp_valid = true;
      receiver.discard_above_rtp = rtp_time + gate_window;
      receiver.discard_above_rtp_valid = true;
    } else {
      ESP_LOGD(TAG,
               "Anchor resume OK: ref_rtp=%lu new_rtp=%lu "
               "delta=%ld samples (%.2f s) - same track, no flush",
               (unsigned long)reference_rtp, (unsigned long)rtp_time,
               (long)delta, (float)delta / (float)sample_rate);
    }
  }

  // A second pass used to re-check the sorted buffer's oldest frame here,
  // because a frame queued before seek_flush could still be sitting below the
  // new anchor.  The timeline needs no such sweep: blocks are addressed by
  // RTP, so anything stranded below the cursor is never scheduled.

  // Pin the PTP clock to the master announced by the anchor packet's
  // clock_id field.  Without this, ptp_clock can lock to any PTP master
  // on the LAN (HomePods, AppleTVs, NTP-PTP gateways) and produce offsets
  // that have nothing to do with the AirPlay sender's clock domain.
  // clock_id == 0 happens on the AirPlay 1 NTP path; in that case leave
  // the filter as-is (set or cleared by a prior 0xD7 anchor / TEARDOWN).
  if (clock_id != 0) {
    ptp_clock_set_master_clock_id(clock_id);
  }

  audio_trace_anchor();
  audio_timing_set_anchor(&receiver.timing, &receiver.stream->format, clock_id,
                          network_time_ns, rtp_time,
                          receiver.stream == receiver.realtime_stream);

  if (engine_v2_active()) {
    // Keep the clock map in the sender's clock domain and let
    // audio_receiver_read() convert local time into it with the live offset,
    // exactly as audio_timing.c's compute_early_us() re-reads the offset on
    // every frame.  Baking the offset into the anchor here instead strands the
    // stream whenever the anchor lands before a lock: SETPEERS zeroes the
    // offset, so the anchor would sit days in the future and never be reached.
    const int64_t playout_offset_ns =
        ((int64_t)receiver.timing.playout_latency_samples * 1000000000LL) /
        sample_rate;
    publish_anchor(&(anchor_request_t){.rtp = rtp_time,
                                       .network_ns = network_time_ns,
                                       .clock_id = clock_id,
                                       .playout_offset_ns = playout_offset_ns,
                                       .local = local});
  }
  if (gates_armed) {
    audio_seek_release(&receiver.seek_gate);
  }
}

// Snapshot the RTP position at the moment of pause so that Path B in
// audio_receiver_set_anchor_time() can compare the next resume anchor against
// the actual pause position.  Call it before pausing the scheduler.
//
// Without it, Path B uses (anchor_rtp + wall_clock_elapsed), which overshoots
// by the pause duration and fires a false seek flush on any pause >=
// seek_threshold (5 s) -- the flush drops the buffer the phone will not
// resend, and the resume stalls ~5 s before a fallback start.
//
// The scheduler's render cursor is the true position.  The wall-clock
// estimate assumes playback has run from the moment the anchor arrived, and
// is only the fallback, for a pause that lands before playback started.
static void snapshot_pause_position(void) {
  invalidate_overlap();
  if (receiver.engine_v2_ready &&
      receiver.engine_v2.scheduler.state == AUDIO_SCHED_PLAYING) {
    receiver.paused_rtp = receiver.engine_v2.scheduler.cursor_rtp;
    receiver.paused_rtp_valid = true;
    ESP_LOGD(TAG, "Pause: RTP snapshot=%lu (render cursor)",
             (unsigned long)receiver.paused_rtp);
  } else if (receiver.timing.anchor_valid && receiver.stream) {
    int sample_rate = receiver.stream->format.sample_rate;
    if (sample_rate <= 0) {
      sample_rate = 44100;
    }
    int64_t elapsed_us = esp_timer_get_time() - anchor_local_us();
    if (elapsed_us < 0) {
      elapsed_us = 0;
    }
    if (elapsed_us > 600000000LL) {
      elapsed_us = 600000000LL;
    }
    int32_t elapsed_samples =
        (int32_t)((elapsed_us * (int64_t)sample_rate) / 1000000LL);
    receiver.paused_rtp =
        receiver.timing.anchor_rtp_time + (uint32_t)elapsed_samples;
    receiver.paused_rtp_valid = true;
    ESP_LOGD(TAG, "Pause: RTP snapshot=%lu (elapsed=%.2f s)",
             (unsigned long)receiver.paused_rtp, (float)elapsed_us / 1e6f);
  }
}

static audio_play_request_t play_request;

static void apply_playing(bool playing) {
  audio_timing_set_playing(&receiver.timing, playing);
  if (!playing) {
    snapshot_pause_position();
  }
  if (receiver.engine_v2_ready) {
    audio_engine_v2_set_playing(&receiver.engine_v2, playing);
  }
  if (!playing) {
    audio_trace_pause();
    receiver.blocks_read_in_sequence = 0;
  }
}

void audio_receiver_set_playing(bool playing) {
  audio_play_request_set(&play_request, playing);
  apply_playing(playing);
}

uint32_t audio_receiver_play_request(void) {
  return audio_play_request_get(&play_request);
}

void audio_receiver_reset_timing(void) {
  audio_timing_reset(&receiver.timing);
}

bool audio_receiver_is_playing(void) {
  return receiver.timing.playing;
}

void audio_receiver_set_stream_type(audio_stream_type_t type) {
  if (!receiver.realtime_stream || !receiver.buffered_stream) {
    return;
  }
  audio_stream_t *target = receiver.realtime_stream;
  if (type == AUDIO_STREAM_BUFFERED) {
    target = receiver.buffered_stream;
  }

  if (!target) {
    return;
  }

  if (receiver.stream != target) {
    if (receiver.stream) {
      audio_receiver_copy_stream_state(target, receiver.stream);
      if (receiver.stream->running && receiver.stream->ops &&
          receiver.stream->ops->stop) {
        receiver.stream->ops->stop(receiver.stream);
      }
    }
    receiver.stream = target;
  }

  receiver.stream->type = type;
  apply_history_mode();
}

esp_err_t audio_receiver_start(uint16_t data_port, uint16_t control_port) {
  esp_err_t engine_err = audio_receiver_ensure_engine_v2(AUDIO_STREAM_REALTIME);
  if (engine_err != ESP_OK) {
    return engine_err;
  }

  audio_receiver_set_stream_type(AUDIO_STREAM_REALTIME);

  if (!receiver.stream || !receiver.stream->ops ||
      !receiver.stream->ops->start) {
    return ESP_FAIL;
  }

  // Always stop and restart fresh
  if (receiver.stream->running) {
    receiver.stream->ops->stop(receiver.stream);
  }

  receiver.data_port = data_port;
  receiver.control_port = control_port;

  // Starting a stream resets all timing state (including pause tracking)
  audio_receiver_reset_stats();
  audio_receiver_reset_engine_v2();
  audio_timing_reset(&receiver.timing);
  // audio_timing defaults to playing; mirror that onto the engine, which
  // starts paused, so a sender that never sends an explicit rate=1 still
  // produces audio.
  audio_engine_v2_set_playing(&receiver.engine_v2, receiver.timing.playing);
  audio_receiver_reset_resend_state();

  receiver.timing.ptp_locked = ptp_clock_is_locked();
  audio_receiver_reset_blocks();

  return receiver.stream->ops->start(receiver.stream, data_port);
}

esp_err_t audio_receiver_start_buffered(uint16_t tcp_port, bool apap) {
  esp_err_t engine_err = audio_receiver_ensure_engine_v2(AUDIO_STREAM_BUFFERED);
  if (engine_err != ESP_OK) {
    return engine_err;
  }

  audio_receiver_set_stream_type(AUDIO_STREAM_BUFFERED);

  if (!receiver.stream || !receiver.stream->ops ||
      !receiver.stream->ops->start) {
    return ESP_FAIL;
  }

  // Never reinterpret a live socket using another framing.
  if (receiver.stream->running) {
    return receiver.stream->apap == apap ? ESP_OK : ESP_ERR_INVALID_STATE;
  }
  receiver.stream->apap = apap;

  audio_seek_arm(&receiver.seek_gate, false, 0);
  receiver.seek_backlog_valid = false;
  receiver.seek_backlog_ended = false;
  receiver.arm_gate_on_next_anchor = false;

  // Starting a stream resets all timing state (including pause tracking)
  audio_receiver_reset_stats();
  audio_receiver_reset_engine_v2();
  audio_timing_reset(&receiver.timing);
  // audio_timing defaults to playing; mirror that onto the engine, which
  // starts paused, so a sender that never sends an explicit rate=1 still
  // produces audio.
  audio_engine_v2_set_playing(&receiver.engine_v2, receiver.timing.playing);
  audio_receiver_reset_resend_state();

  receiver.timing.ptp_locked = ptp_clock_is_locked();
  audio_receiver_reset_blocks();

  return receiver.stream->ops->start(receiver.stream, tcp_port);
}

esp_err_t audio_receiver_start_stream(uint16_t data_port, uint16_t control_port,
                                      uint16_t tcp_port) {
  if (!receiver.stream) {
    return ESP_FAIL;
  }
  if (receiver.stream->type == AUDIO_STREAM_BUFFERED) {
    return audio_receiver_start_buffered(tcp_port, receiver.stream->apap);
  }

  return audio_receiver_start(data_port, control_port);
}

uint16_t audio_receiver_get_stream_port(void) {
  if (!receiver.stream || !receiver.stream->ops ||
      !receiver.stream->ops->get_port) {
    return 0;
  }

  return receiver.stream->ops->get_port(receiver.stream);
}

void audio_receiver_set_client_control(uint32_t client_ip,
                                       uint16_t client_control_port) {
  if (client_ip == 0 || client_control_port == 0) {
    receiver.retransmit_enabled = false;
    audio_receiver_reset_resend_state();
    return;
  }
  memset(&receiver.client_control_addr, 0,
         sizeof(receiver.client_control_addr));
  receiver.client_control_addr.sin_family = AF_INET;
  receiver.client_control_addr.sin_addr.s_addr = client_ip;
  receiver.client_control_addr.sin_port = htons(client_control_port);
  receiver.retransmit_enabled = true;
  audio_receiver_reset_resend_state();
  ESP_LOGI(TAG, "NACK retransmission enabled, client control port %u",
           client_control_port);
}

// Stopping the receiver does not give up the claim on the output: a
// stream-level TEARDOWN is a pause, and handing the speaker to Sendspin there
// would have Music Assistant playing out loud the moment the phone pauses.
// Only audio_receiver_end_session() releases it.
void audio_receiver_stop(void) {
  if (receiver.realtime_stream && receiver.realtime_stream->ops &&
      receiver.realtime_stream->ops->stop) {
    receiver.realtime_stream->ops->stop(receiver.realtime_stream);
  }

  if (receiver.buffered_stream && receiver.buffered_stream->ops &&
      receiver.buffered_stream->ops->stop) {
    receiver.buffered_stream->ops->stop(receiver.buffered_stream);
  }

  // Stop the decode worker before the decoder it uses goes away.  The engine
  // itself is kept: the playback task renders from it on every I2S refill.
  // A new epoch first: the worker may be waiting on a full timeline that a
  // paused scheduler will never drain, and only an epoch change ends that.
  audio_receiver_reset_engine_v2();
  audio_decode_worker_destroy(receiver.decode_worker);
  receiver.decode_worker = NULL;

  if (receiver.decoder_mutex) {
    xSemaphoreTake(receiver.decoder_mutex, portMAX_DELAY);
  }
  audio_decoder_destroy(receiver.decoder);
  receiver.decoder = NULL;
  if (receiver.decoder_mutex) {
    xSemaphoreGive(receiver.decoder_mutex);
  }

  if (receiver.realtime_stream) {
    memset(&receiver.realtime_stream->encrypt, 0,
           sizeof(receiver.realtime_stream->encrypt));
  }
  if (receiver.buffered_stream) {
    memset(&receiver.buffered_stream->encrypt, 0,
           sizeof(receiver.buffered_stream->encrypt));
  }

  receiver.retransmit_enabled = false;
  memset(&receiver.client_control_addr, 0,
         sizeof(receiver.client_control_addr));
  audio_receiver_reset_resend_state();
  audio_receiver_flush();
}

void audio_receiver_stop_buffered_only(void) {
  if (receiver.buffered_stream && receiver.buffered_stream->ops &&
      receiver.buffered_stream->ops->stop) {
    receiver.buffered_stream->ops->stop(receiver.buffered_stream);
  }
}

void audio_receiver_get_stats(audio_stats_t *stats) {
  if (!stats) {
    return;
  }
  memcpy(stats, &receiver.stats, sizeof(receiver.stats));
}

static size_t read_pcm(int16_t *buffer, size_t samples, int16_t *old) {
  if (!buffer || samples == 0) {
    return 0;
  }

  if (engine_v2_active()) {
    render_arm_anchor();
    // The scheduler works in the sender's clock domain: network = local +
    // offset.
    audio_engine_v2_t *e = &receiver.engine_v2;
    uint32_t epoch = e->scheduler.epoch;
    uint64_t before = e->concealed_samples;
    bool locked, bridged;
    ptp_playout_t how;
    audio_handover_t *h = &receiver.handover;
    uint32_t projected = h->played;
    uint32_t control = control_version();
    const int64_t local_ns =
        audio_output_get_next_playout_time_ns(esp_timer_get_time());
    const int64_t network_ns = local_ns + audio_receiver_network_offset_ns(
                                              &locked, &bridged, samples, &how);
    const char *domain = how == PTP_PROVISIONAL               ? "provisional"
                         : bridged                            ? "holdover"
                         : !locked                            ? "unlocked"
                         : receiver.engine_v2_anchor_uses_ptp ? "ptp"
                                                              : "ntp";
    // The PTP filter restarts on a grandmaster change and is unlocked for
    // about 0.8 s.  Rendering meanwhile maps local time with offset 0, days
    // from the anchor: the scheduler then raises its playback floor there
    // and recycles the buffered audio, so after the re-lock it waited ~3.6 s
    // for new data. Hold if the old timeline is unavailable. Also protect
    // the floor if a dry ring entered recovery while running on holdover,
    // and before the start: an armed anchor waiting for preroll publishes
    // the floor at every render, and with offset 0 it recycled the audio
    // around the anchor (18 Dec: a group started while playing lost its
    // lock 100 ms after the anchor and stalled 4.5 s).
    // Distinguish a missing clock from an intentionally quiet sender.
    // Never use sample amplitude, an idle connection or mere WAIT_ANCHOR
    // as proof of play intent. A holdover is already valid playout.
    const bool waiting =
        !locked && !bridged && e->playing &&
        e->scheduler.state != AUDIO_SCHED_PAUSED &&
        (receiver.engine_v2_anchor_pending || e->clock_map.valid);
    if (waiting && audio_trace_clock_wait(
                       0, epoch, receiver.engine_v2_anchor_uses_ptp,
                       __atomic_load_n(&e->timeline.count, __ATOMIC_RELAXED))) {
      if (receiver.engine_v2_anchor_uses_ptp)
        ptp_clock_request_rejoin();
      else
        ntp_clock_request_probe();
      // The old cursor is seconds behind. Re-enter timed preroll on
      // relock, retaining the buffered media and the original anchor.
      if (e->scheduler.state == AUDIO_SCHED_PLAYING && !h->played)
        audio_scheduler_request_reacquire(&e->scheduler);
    }
    if (bridged && !projected)
      h->control = control;
    if (!locked && !bridged && receiver.engine_v2_anchor_uses_ptp &&
        (e->scheduler.state == AUDIO_SCHED_PLAYING || h->played ||
         e->clock_map.valid)) {
      if (e->scheduler.state != AUDIO_SCHED_PLAYING && h->played) {
        h->muted += samples;
      }
      memset(buffer, 0, samples * (size_t)e->format.channels * sizeof(int16_t));
      // This block is a clock hold, not media. Clock wait is traced above.
      return samples;
    }
    bool blend = false;
    int residual_us = 0;
    int64_t error_us = 0;
    if (locked && (h->played || h->muted)) {
      const audio_clock_map_t map = audio_engine_v2_clock_map(e);
      bool reacquire = audio_handover_reacquire(
          h, &map, e->scheduler.cursor_rtp, network_ns, &error_us);
      if (reacquire && old && audio_receiver_get_blend() &&
          receiver.engine_v2_anchor_uses_ptp &&
          receiver.stream == receiver.buffered_stream &&
          !receiver.engine_v2_anchor_pending && e->playing &&
          e->format.channels == 2 && e->scheduler.epoch == epoch) {
        blend = audio_handover_prepare(h, control_version(), &e->scheduler,
                                       &e->timeline, &map, network_ns, old,
                                       buffer, &residual_us);
      }
      if (!blend) {
        audio_trace_handover(epoch, local_ns, h->played, h->muted, error_us,
                             reacquire ? "reacquire" : "continuous", 0);
        *h = (audio_handover_t){0};
      }
      if (!blend && reacquire && e->scheduler.state == AUDIO_SCHED_PLAYING) {
        audio_scheduler_request_reacquire(&e->scheduler);
      }
    }
    size_t n = audio_engine_v2_render(e, network_ns, domain, buffer, samples);
    // A start on a bridge has projected nothing before its first sample.
    if (bridged && h->played &&
        (e->concealed_samples != before ||
         e->scheduler.state != AUDIO_SCHED_PLAYING))
      h->interrupted = true;
    if (blend) {
      // A seek or pause during either read revokes the outgoing prefix.
      bool valid = control == control_version() &&
                   e->scheduler.epoch == epoch && e->playing &&
                   e->scheduler.state == AUDIO_SCHED_PLAYING &&
                   e->concealed_samples == before && n == samples;
      if (valid)
        audio_scheduler_overlap(buffer, old, AUDIO_HANDOVER_OVERLAP);
      else if (e->scheduler.epoch == epoch && e->playing &&
               e->scheduler.state == AUDIO_SCHED_PLAYING)
        audio_scheduler_request_reacquire(&e->scheduler);
      audio_trace_handover(epoch, local_ns, h->played, h->muted, error_us,
                           valid ? "blend" : "revoked", residual_us);
      *h = (audio_handover_t){0};
    }
    audio_trace_render(e, epoch, local_ns, network_ns,
                       receiver.engine_v2_anchor_uses_ptp, locked,
                       receiver.seek_backlog_dropped, buffer, n,
                       (size_t)(e->concealed_samples - before));
    return n;
  }

  return 0;
}

size_t audio_receiver_read(int16_t *buffer, size_t samples) {
  return read_pcm(buffer, samples, NULL);
}

bool audio_receiver_has_data(void) {
  return engine_v2_active() &&
         audio_timeline_count(&receiver.engine_v2.timeline) > 0;
}

static void flush_pipeline(void) {
  // Flush is an explicit reset — clear all timing state including pause
  // tracking.  The sender will provide fresh anchor times after flush.
  // Also disarm any pending deferred flush so it does not fire on the
  // next track's frames.
  audio_receiver_reset_engine_v2();
  audio_timing_reset(&receiver.timing);
  audio_receiver_reset_resend_state();

  receiver.discard_before_rtp_valid = false;
  receiver.discard_above_rtp_valid = false;
  receiver.arm_gate_on_next_anchor = false;
  receiver.paused_rtp_valid = false;
  receiver.blocks_read_in_sequence = 1;
}

void audio_receiver_flush(void) {
  audio_seek_reset(&receiver.seek_gate);
  flush_pipeline();
  receiver.seek_backlog_valid = false;
  receiver.seek_backlog_ended = false;
  audio_seek_arm(&receiver.seek_gate, false, 0);
}

static void seek_flush(bool ordered, uint32_t until_seq) {
  // Publish the new boundary only after the epoch and both gates are reset.
  // A reader already past the check still owns an old-epoch packet.
  audio_seek_reset(&receiver.seek_gate);
  receiver.seek_backlog_next_rtp =
      receiver.stats.last_timestamp + receiver.engine_v2.timeline.frame_samples;
  receiver.seek_backlog_dropped = 0;
  receiver.seek_backlog_valid = receiver.engine_v2_ready && !ordered;
  receiver.seek_backlog_ended = false;
  flush_pipeline();
  receiver.arm_gate_on_next_anchor = true;
  audio_seek_arm(&receiver.seek_gate, ordered, until_seq);
}

void audio_receiver_seek_flush(void) {
  seek_flush(false, 0);
}

void audio_receiver_seek_flush_until(uint32_t until_seq) {
  seek_flush(receiver.stream == receiver.buffered_stream &&
                 audio_receiver_get_seq_gate(),
             until_seq);
}

void audio_receiver_realtime_flush(bool until_valid, uint32_t until_rtp) {
  if (receiver.stream != receiver.realtime_stream) {
    audio_receiver_seek_flush();
    return;
  }
  audio_receiver_flush();
  // A realtime sender streams the new audio over UDP straight after FLUSH,
  // and macOS sends its next anchor ~1.6 s later.  The blanket gate of a
  // buffered seek flush threw all of that away, and the start then waited
  // for the play position to reach the first packet it kept.  No old-track
  // backlog queues behind a UDP socket the way it does behind the buffered
  // TCP one: what is stale is from before the flush point, and below it.
  if (until_valid) {
    receiver.discard_before_rtp = until_rtp;
    receiver.discard_before_rtp_valid = true;
  }
  // An old NTP sync packet can be queued behind a FLUSH. Its 10 s
  // window must not override an explicit realtime RTP lower bound.
  receiver.arm_gate_on_next_anchor = !(until_valid && ntp_clock_is_locked());
}

void audio_receiver_finish_pause(uint32_t seen) {
  audio_receiver_pause();
  bool playing;
  while (audio_play_request_changed(&play_request, &seen, &playing)) {
    ESP_LOGI(TAG, "Request during the end of a pause: %s",
             playing ? "play" : "stop");
    apply_playing(playing);
  }
}

void audio_receiver_pause(void) {
  // Stop the consumer.  The receiver tasks keep running so the audio buffer
  // continues to fill with pre-buffered audio — TCP back-pressure naturally
  // throttles the sender.  On resume the phone sends a fresh
  // SETRATEANCHORTIME anchor that re-aligns the buffered frames to the
  // correct wall-clock position; no flush or offset compensation is needed.
  audio_timing_set_playing(&receiver.timing, false);
  snapshot_pause_position();
  if (receiver.engine_v2_ready) {
    audio_engine_v2_set_playing(&receiver.engine_v2, false);
  }
  audio_trace_pause();
  receiver.blocks_read_in_sequence = 0;
}

uint16_t audio_receiver_get_buffered_port(void) {
  return receiver.buffered_port;
}

/* ------------------------------------------------------------------ */
/*  Fork additions (not in upstream)                                    */
/* ------------------------------------------------------------------ */

// Set while an RTSP reply could not be handed to the sender because its
// receive window stayed shut past the socket's send timeout; cleared as soon
// as it reads again.  Diagnostic only.
static volatile int64_t s_sender_unresponsive_us;

void audio_receiver_note_sender_unresponsive(void) {
  if (s_sender_unresponsive_us == 0) {
    s_sender_unresponsive_us = esp_timer_get_time();
  }
}

int64_t audio_receiver_sender_unresponsive_since(void) {
  return s_sender_unresponsive_us;
}

void audio_receiver_note_sender_responsive(void) {
  s_sender_unresponsive_us = 0;
}

/*
 * audioBufferSize advertised in SETUP for buffered streams.  The sender keeps
 * this many bytes of lead in flight; 512 KiB is ~16 s of AAC.
 */
static uint32_t s_advertised_buffer_bytes = 512 * 1024;

void audio_receiver_set_advertised_buffer_bytes(uint32_t bytes) {
  s_advertised_buffer_bytes = bytes;
  ESP_LOGI(TAG,
           "Advertised audioBufferSize -> %" PRIu32
           " bytes (applies from the next SETUP)",
           bytes);
}

uint32_t audio_receiver_get_advertised_buffer_bytes(void) {
  return s_advertised_buffer_bytes;
}

size_t audio_receiver_read_ex(int16_t *buffer, size_t max_frames, bool *media) {
  if (media) {
    *media = false;
  }
  if (!buffer || max_frames == 0 || !engine_v2_active()) {
    return 0;
  }
  // One render quantum plus the spare frame a drift trim may consume, as
  // upstream's playback task asks for.
  size_t want = AUDIO_V2_BLOCK_SAMPLES + 1;
  if (want > max_frames) {
    want = max_frames;
  }
  // I2S already reserves 1025 stereo frames. Other consumers with only
  // one quantum keep the existing exact recovery path.
  int16_t *old = want >= AUDIO_HANDOVER_OVERLAP &&
                         max_frames - want >= AUDIO_HANDOVER_OVERLAP
                     ? buffer + 2 * want
                     : NULL;
  size_t frames = read_pcm(buffer, want, old);
  if (media) {
    *media =
        frames > 0 && receiver.engine_v2.scheduler.state == AUDIO_SCHED_PLAYING;
  }
  return frames;
}

void audio_receiver_get_diag(audio_receiver_diag_t *out) {
  if (!out) {
    return;
  }
  memset(out, 0, sizeof(*out));
  out->state = "off";
  out->wait = "none";
  out->packets_received = receiver.stats.packets_received;
  out->packets_dropped = receiver.stats.packets_dropped;
  out->decrypt_errors = receiver.stats.decrypt_errors;
  if (receiver.engine_v2_ready)
    audio_timeline_history_stats(&receiver.engine_v2.timeline, &out->history);
  if (!engine_v2_active()) {
    return;
  }
  const audio_engine_v2_t *e = &receiver.engine_v2;
  const audio_scheduler_t *sc = &e->scheduler;
  int rate = e->format.sample_rate > 0 ? e->format.sample_rate : 44100;
  out->state = audio_scheduler_state_name(sc->state);
  out->wait = audio_scheduler_wait_reason_name(sc->wait_reason);
  out->playing = e->playing;
  out->scheduled = sc->state == AUDIO_SCHED_PLAYING;
  out->err_us =
      (int32_t)(((sc->filtered_playout_error_q16 >> 16) * 1000000LL) / rate);
  out->raw_err_us =
      (int32_t)(((int64_t)sc->raw_playout_error_samples * 1000000LL) / rate);
  out->drift_ppm = sc->estimated_drift_ppm;
  out->trims = sc->drift_servo_trims;
  out->steps = sc->drift_steps;
  out->buffered_blocks =
      (uint32_t)audio_timeline_count((audio_timeline_t *)&e->timeline);
  out->conceal_events = (uint32_t)e->conceal_events;
  out->concealed_ms = (uint32_t)((e->concealed_samples * 1000ULL) / rate);
  out->start_attempts = (uint32_t)sc->start_attempts;
}
