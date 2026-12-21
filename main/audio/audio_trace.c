// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_trace.h"
#include "audio_gap.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "ptp_clock.h"
#include <limits.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "audio_v2";

// The log broadcaster formats these snapshots. Never wait for a logger,
// allocate memory or scan the timeline from the render task.
typedef enum { ACQUIRE, SESSION, SEEK, DRY, WET, HANDOVER } kind_t;
typedef struct {
  kind_t kind;
  uint32_t at, sid, epoch, rtp, blocks, backlog, dropped, trimmed;
  int err, ms, setup, ready, data, anchor, scheduled;
  const char *domain, *cause;
  int packet, ptp, decode;
} event_t;

#define PENDING 16
static event_t events[PENDING];
static unsigned head, count;
static uint32_t lost;
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;
// 12.8 KB in PSRAM. An entry is written once per interruption, not per block.
static audio_dropout_t *history;
static struct {
  uint32_t sid, epoch, first_rtp, last_rtp;
  bool tcp, started, have_pcm, scheduled;
  bool boundary_valid;
  const char *phase_blocked;
  int64_t drain_sample_us, drained_us;
  uint32_t drain_blocks;
  uint32_t boundary_rtp, old_end_rtp;
  int64_t connect, setup, ready, data, anchor, flush, first;
  int64_t packet, decode, first_sample;
  audio_gap_t gap;
  int64_t waiting_us, last_retry_us;
  uint32_t retry_count, resumed;
  int startup_ms, seek_ms;
  event_t seek;
} trace;

static int ms(int64_t end, int64_t start) {
  if (!start || !end)
    return -1;
  // An old packet must not look recent after a 32-bit millisecond wrap.
  int64_t delta = (end - start) / 1000;
  return delta > INT_MAX ? INT_MAX : (int)delta;
}

static uint32_t journal_ms(int64_t us) {
  return esp_log_timestamp() + (int32_t)((us - esp_timer_get_time()) / 1000);
}

// Called under mux. The journal clock on the printed prefix is drain time.
static void emit(event_t e, kind_t kind) {
  if (count == PENDING) {
    lost++;
    return;
  }
  e.kind = kind;
  events[(head + count++) % PENDING] = e;
}

static void sample_ages(event_t *e, bool ptp) {
  ptp_stats_t stats;
  ptp_clock_get_stats(&stats);
  e->packet = ms(esp_timer_get_time(), trace.packet);
  e->decode = ms(esp_timer_get_time(), trace.decode);
  e->ptp = (int)stats.last_sample_age_ms;
  if (!e->cause)
    e->cause = audio_gap_cause(trace.tcp, ptp, e->packet, e->ptp, e->decode,
                               stats.last_jump_age_ms < 1000);
}

// Freeze the evidence at detection. End-of-gap samples usually describe
// healthy playback and cannot explain the preceding interruption.
static int16_t age(int n) {
  return n < 0 ? -1 : n > INT16_MAX ? INT16_MAX : n;
}

bool audio_trace_init(void) {
  if (history)
    return true;
  audio_dropout_t *h =
      heap_caps_calloc_prefer(AUDIO_DROPOUT_CAPACITY, sizeof(*h), 2,
                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                              MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  portENTER_CRITICAL(&mux);
  history = h;
  portEXIT_CRITICAL(&mux);
  return h != NULL;
}

static audio_dropout_t *current(void) {
  static audio_dropout_t only;
  if (!history)
    return &only;
  return &history[(trace.gap.count - 1) % AUDIO_DROPOUT_CAPACITY];
}

static void remember(const event_t *e) {
  *current() = (audio_dropout_t){.start_ms = trace.gap.since_us / 1000,
                                 .sid = trace.sid,
                                 .epoch = trace.epoch,
                                 .tcp = trace.tcp,
                                 .cause = e->cause,
                                 .blocks = e->blocks,
                                 .packet_ms = age(e->packet),
                                 .decode_ms = age(e->decode),
                                 .ptp_ms = age(e->ptp)};
}

bool audio_trace_clock_wait(uint32_t sid, uint32_t epoch, bool ptp,
                            size_t blocks) {
  const int64_t now = esp_timer_get_time();
  bool retry = false;
  portENTER_CRITICAL(&mux);
  if ((sid && sid != trace.sid) || (epoch && epoch != trace.epoch)) {
    portEXIT_CRITICAL(&mux);
    return false;
  }
  if (!trace.waiting_us)
    trace.waiting_us = now;
  audio_gap_t *g = &trace.gap;
  // A held clock emits zeroes even if the last scheduler state was PLAYING.
  // Never count those zeroes as successful output.
  if (!g->cause &&
      (trace.scheduled || now - trace.waiting_us >= AUDIO_START_STALL_US)) {
    const char *why = ptp ? "ptp_wait" : "ntp_wait";
    audio_gap_begin(g, trace.waiting_us, why);
    event_t e = {.sid = trace.sid,
                 .epoch = trace.epoch,
                 .cause = why,
                 .at = journal_ms(trace.waiting_us),
                 .blocks = blocks};
    sample_ages(&e, ptp);
    remember(&e);
    emit(e, DRY);
  }
  if (g->cause && now - trace.waiting_us >= AUDIO_START_STALL_US &&
      (!trace.last_retry_us || now - trace.last_retry_us >= 10000000LL) &&
      current()->attempts < 3) {
    trace.last_retry_us = now;
    trace.retry_count++;
    current()->attempts++;
    current()->ptp_retry = ptp;
    retry = true;
  }
  portEXIT_CRITICAL(&mux);
  return retry;
}

void audio_trace_clock_ready(void) {
  portENTER_CRITICAL(&mux);
  trace.waiting_us = 0;
  portEXIT_CRITICAL(&mux);
}

// A START STALL can precede the first acquired block. Count it once,
// including the full wait from the watchdog's first anchor. The normal
// gap path closes it on media, pause, teardown or an epoch transition.
void audio_trace_start_stall(const audio_engine_v2_t *engine, int64_t now_us,
                             size_t blocks) {
  portENTER_CRITICAL(&mux);
  int64_t start = engine->start_watchdog_anchor_us;
  audio_gap_t *g = &trace.gap;
  if (engine->playing && engine->clock_map.valid &&
      engine->start_watchdog_armed &&
      engine->start_watchdog_epoch == trace.epoch &&
      engine->scheduler.epoch == trace.epoch &&
      engine->scheduler.state != AUDIO_SCHED_PAUSED &&
      engine->scheduler.state != AUDIO_SCHED_PLAYING && start > 0 &&
      now_us - start >= AUDIO_START_STALL_US && !trace.scheduled &&
      !g->acquired && audio_gap_begin(g, start, "start_stall") == GAP_START) {
    event_t e = {.sid = trace.sid,
                 .epoch = trace.epoch,
                 .blocks = blocks,
                 .at = journal_ms(start),
                 .cause = g->cause};
    sample_ages(&e, false);
    remember(&e);
    emit(e, DRY);
  }
  portEXIT_CRITICAL(&mux);
}

static void gap(event_t *e, int64_t us, bool playing, bool media, bool ptp) {
  audio_gap_t *g = &trace.gap;
  if (g->cause && playing && !media)
    return;
  if (!g->cause && (!playing || media || !g->acquired)) {
    g->acquired = playing && media;
    return;
  }
  if (g->cause)
    e->cause = g->cause;
  sample_ages(e, ptp);
  if (!g->cause && trace.drained_us && !e->blocks &&
      us - trace.drained_us <= 1000000 && !strcmp(e->cause, "underrun"))
    e->cause = "tcp";
  trace.drained_us = 0;
  audio_gap_edge_t edge = audio_gap_update(g, us, playing, media, e->cause);
  if (edge != GAP_NONE) {
    e->ms = us > g->since_us ? ms(us, g->since_us) : 0;
    e->at = journal_ms(us);
    if (edge == GAP_START) {
      remember(e);
    } else {
      current()->duration_ms = (uint32_t)e->ms;
      current()->resumed = playing && media;
      if (current()->resumed)
        trace.resumed++;
    }
    emit(*e, edge == GAP_START ? DRY : WET);
  }
}

bool audio_trace_dropout(uint32_t id, audio_dropout_t *out, bool *ongoing) {
  portENTER_CRITICAL(&mux);
  const audio_gap_t *g = &trace.gap;
  if (!history || !id || id > g->count ||
      g->count - id >= AUDIO_DROPOUT_CAPACITY) {
    portEXIT_CRITICAL(&mux);
    return false;
  }
  *ongoing = id == g->count && g->cause;
  *out = history[(id - 1) % AUDIO_DROPOUT_CAPACITY];
  if (*ongoing) {
    int64_t now = esp_timer_get_time();
    out->duration_ms = now > g->since_us ? (uint32_t)ms(now, g->since_us) : 0;
  }
  portEXIT_CRITICAL(&mux);
  return true;
}

static void stop(void) {
  event_t e = {.sid = trace.sid, .epoch = trace.epoch};
  gap(&e, esp_timer_get_time(), false, false, false);
  trace.waiting_us = trace.last_retry_us = 0;
  trace.scheduled = false;
  trace.boundary_valid = false;
  trace.phase_blocked = NULL;
  trace.drain_sample_us = trace.drained_us = 0;
  trace.flush = trace.first = 0;
}

void audio_trace_setup(uint32_t sid, int64_t connected_us, bool tcp) {
  portENTER_CRITICAL(&mux);
  stop();
  if (trace.sid != sid || trace.connect != connected_us)
    trace.started = false;
  trace.startup_ms = trace.seek_ms = 0;
  trace.sid = sid;
  trace.tcp = tcp;
  trace.connect = connected_us;
  trace.setup = esp_timer_get_time();
  trace.first_sample = 0;
  trace.have_pcm = false;
  trace.ready = trace.data = trace.anchor = trace.packet = trace.decode = 0;
  portEXIT_CRITICAL(&mux);
}

void audio_trace_ready(void) {
  portENTER_CRITICAL(&mux);
  trace.ready = esp_timer_get_time();
  portEXIT_CRITICAL(&mux);
}

void audio_trace_data(void) {
  portENTER_CRITICAL(&mux);
  if (!trace.data)
    trace.data = esp_timer_get_time();
  portEXIT_CRITICAL(&mux);
}

void audio_trace_anchor(void) {
  portENTER_CRITICAL(&mux);
  if (!trace.anchor)
    trace.anchor = esp_timer_get_time();
  portEXIT_CRITICAL(&mux);
}

void audio_trace_seek(int64_t flush_us) {
  portENTER_CRITICAL(&mux);
  trace.flush = flush_us;
  portEXIT_CRITICAL(&mux);
}

void audio_trace_track_boundary(uint32_t sid, uint32_t from_rtp) {
  portENTER_CRITICAL(&mux);
  if (trace.tcp && sid == trace.sid) {
    trace.boundary_rtp = from_rtp;
    trace.boundary_valid = true;
  }
  portEXIT_CRITICAL(&mux);
}

void audio_trace_track_blocked(uint32_t epoch, uint32_t rtp) {
  portENTER_CRITICAL(&mux);
  if (epoch == trace.epoch && trace.tcp && trace.have_pcm && trace.scheduled) {
    uint32_t step = rtp - trace.last_rtp;
    if (step % AUDIO_TIMELINE_FRAME_SAMPLES) {
      bool boundary = trace.boundary_valid && rtp == trace.boundary_rtp;
      if (boundary)
        trace.boundary_valid = false;
      trace.phase_blocked = boundary && step < AUDIO_TIMELINE_FRAME_SAMPLES
                                ? "track_phase"
                                : "phase_wait";
      trace.old_end_rtp = trace.last_rtp + AUDIO_TIMELINE_FRAME_SAMPLES;
    }
  }
  portEXIT_CRITICAL(&mux);
}

void audio_trace_epoch(uint32_t epoch) {
  portENTER_CRITICAL(&mux);
  stop();
  trace.epoch = epoch;
  trace.have_pcm = false;
  if (!trace.first_sample)
    trace.anchor = 0;
  trace.decode = 0;
  portEXIT_CRITICAL(&mux);
}

void audio_trace_pause(void) {
  portENTER_CRITICAL(&mux);
  stop();
  portEXIT_CRITICAL(&mux);
}

void audio_trace_packet(void) {
  portENTER_CRITICAL(&mux);
  trace.packet = esp_timer_get_time();
  portEXIT_CRITICAL(&mux);
}

void audio_trace_pcm(uint32_t epoch, uint32_t rtp) {
  portENTER_CRITICAL(&mux);
  if (epoch == trace.epoch) {
    trace.decode = esp_timer_get_time();
    // A buffered seek can publish an old-phase frame before the new
    // position. Count skipped frames from the start of the new run.
    if (!trace.have_pcm ||
        (trace.tcp && !trace.scheduled &&
         rtp - trace.last_rtp != AUDIO_TIMELINE_FRAME_SAMPLES)) {
      trace.first_rtp = rtp;
      trace.have_pcm = true;
    }
    trace.last_rtp = rtp;
  }
  portEXIT_CRITICAL(&mux);
}

void audio_trace_status(audio_trace_status_t *out) {
  portENTER_CRITICAL(&mux);
  int64_t now = esp_timer_get_time();
  *out = (audio_trace_status_t){
      .packet_ms = ms(now, trace.packet),
      .decode_ms = ms(now, trace.decode),
      .dropouts = trace.gap.count,
      .dropout_ms = audio_gap_total(&trace.gap, now) / 1000,
      .cause = trace.gap.cause,
      .lost = lost,
      .startup_ms = trace.startup_ms,
      .setup_ms = ms(trace.setup, trace.connect),
      .ready_ms = ms(trace.ready, trace.connect),
      .data_ms = ms(trace.data, trace.connect),
      .anchor_ms = ms(trace.anchor, trace.connect),
      .ready_to_sample_ms = ms(trace.first_sample, trace.ready),
      .seek_ms = trace.seek_ms,
      .resumed = trace.resumed,
      .recovery_requests = trace.retry_count};
  portEXIT_CRITICAL(&mux);
}

void audio_trace_render(const audio_engine_v2_t *engine, uint32_t epoch,
                        int64_t local_ns, int64_t network_ns, bool ptp,
                        bool locked, uint32_t backlog, const int16_t *pcm,
                        size_t frames, size_t concealed) {
  const audio_scheduler_t *s = &engine->scheduler;
  bool scheduled = s->state == AUDIO_SCHED_PLAYING &&
                   s->wait_reason == AUDIO_SCHED_WAIT_NONE && frames;
  int64_t us = local_ns / 1000;
  uint32_t rate = engine->format.sample_rate;
  portENTER_CRITICAL(&mux);
  if (epoch != trace.epoch || epoch != s->epoch || !engine->playing || !rate) {
    portEXIT_CRITICAL(&mux);
    return;
  }
  if ((locked && engine->clock_map.valid) || (scheduled && !concealed))
    trace.waiting_us = 0;
  bool acquire = scheduled && !trace.scheduled;
  trace.scheduled = scheduled;
  // Detect a sustained TCP drain even if a late packet just arrived.
  // At 44.1 kHz half a second consumes about 22 AAC blocks. Keep a
  // margin for jitter, and forget the evidence on refill or recovery.
  uint32_t blocks = __atomic_load_n(&engine->timeline.count, __ATOMIC_RELAXED);
  if (trace.tcp && scheduled && !concealed) {
    if (acquire || blocks > 32)
      trace.drained_us = 0;
    if (acquire || !trace.drain_sample_us ||
        us - trace.drain_sample_us >= 500000) {
      if (!acquire && blocks <= 32 && trace.drain_blocks >= blocks + 12 &&
          trace.packet && us - trace.packet >= 500000)
        trace.drained_us = us;
      trace.drain_sample_us = us;
      trace.drain_blocks = blocks;
    }
  }
  const char *phase_gap = NULL;
  if (trace.phase_blocked) {
    // Retiring the last old block can wake the decoder before this trace
    // runs. Match the render cursor, independent of the current occupancy.
    int32_t past = (int32_t)(s->cursor_rtp - trace.old_end_rtp);
    if (past > 0 || !scheduled) {
      if (past >= 0 && (size_t)past <= frames + 1 && (!scheduled || concealed))
        phase_gap = trace.phase_blocked;
      trace.phase_blocked = NULL;
    }
  }
  if (!acquire && !trace.flush && !concealed && scheduled && !trace.gap.cause) {
    portEXIT_CRITICAL(&mux);
    return;
  }
  event_t e = {
      .epoch = epoch, .sid = trace.sid, .cause = phase_gap, .blocks = blocks};
  if (!e.cause && concealed && blocks > 8)
    e.cause = "hole";
  if (acquire) {
    // At acquisition there is no servo trim. cursor_rtp is already past
    // the first block; using it uncorrected adds ~8 ms to the error.
    e.rtp = s->cursor_rtp - (uint32_t)frames;
    int64_t due;
    if (audio_clock_map_rtp_to_network(&engine->clock_map, e.rtp, &due)) {
      e.at = journal_ms(us);
      e.err = (int)((network_ns - due) / 1000);
      e.domain = !locked ? "unlocked" : ptp ? "ptp" : "ntp";
      emit(e, ACQUIRE);
      // Status describes each SETUP, including a restart on the same
      // connection. Preserve one SESSION journal event per connection.
      if (!trace.first_sample && trace.connect) {
        trace.first_sample = us;
        trace.startup_ms = ms(us, trace.connect);
      }
      if (!trace.started && trace.connect) {
        trace.started = true;
        e.ms = trace.startup_ms;
        e.setup = ms(trace.setup, trace.connect);
        e.ready = ms(trace.ready, trace.connect);
        e.data = ms(trace.data, trace.connect);
        e.anchor = ms(trace.anchor, trace.connect);
        emit(e, SESSION);
      }
      if (trace.flush && !trace.first) {
        int32_t skip = (int32_t)(e.rtp - trace.first_rtp);
        uint32_t n = trace.have_pcm && skip > 0 ? (uint32_t)skip : 0;
        e.dropped = n / engine->timeline.frame_samples;
        e.trimmed = n % engine->timeline.frame_samples;
        e.backlog = backlog;
        e.scheduled = ms(us, trace.flush);
        trace.seek = e;
        trace.first = us;
      }
    }
  }
  if (trace.flush && trace.first && scheduled) {
    // Ignore AAC priming silence, even with the user volume at zero.
    const int64_t flush = trace.flush;
    const size_t channels = engine->format.channels;
    portEXIT_CRITICAL(&mux);
    size_t i = 0;
    while (i < frames * channels && !pcm[i])
      i++;
    portENTER_CRITICAL(&mux);
    if (epoch != trace.epoch || trace.flush != flush) {
      portEXIT_CRITICAL(&mux);
      return;
    }
    if (i < frames * channels) {
      int64_t sound = us + (i / channels) * 1000000LL / rate;
      trace.seek.ms = ms(sound, trace.flush);
      trace.seek_ms = trace.seek.ms;
      trace.seek.at = journal_ms(sound);
      emit(trace.seek, SEEK);
      trace.flush = trace.first = 0;
    }
  }
  gap(&e, us, true, scheduled && !concealed, ptp);
  portEXIT_CRITICAL(&mux);
}

void audio_trace_handover(uint32_t epoch, int64_t local_ns, uint32_t played,
                          uint32_t muted, int64_t error_us, const char *action,
                          int residual_us) {
  portENTER_CRITICAL(&mux);
  if (epoch == trace.epoch) {
    event_t e = {.sid = trace.sid,
                 .epoch = epoch,
                 .at = journal_ms(local_ns / 1000),
                 .scheduled = (int)played,
                 .dropped = muted,
                 .err = error_us > INT_MAX   ? INT_MAX
                        : error_us < INT_MIN ? INT_MIN
                                             : (int)error_us,
                 .domain = action,
                 .ms = residual_us};
    emit(e, HANDOVER);
  }
  portEXIT_CRITICAL(&mux);
}

void audio_trace_drain(void) {
  for (int i = 0; i < PENDING; i++) {
    portENTER_CRITICAL(&mux);
    if (!count) {
      portEXIT_CRITICAL(&mux);
      return;
    }
    event_t e = events[head];
    head = (head + 1) % PENDING;
    count--;
    portEXIT_CRITICAL(&mux);

    switch (e.kind) {
    case HANDOVER: {
      char detail[40] = "";
      if (strcmp(e.domain, "blend") == 0)
        snprintf(detail, sizeof(detail), " target_err_us=%+d", e.ms);
      ESP_LOGI(TAG,
               "handover: sid=%u epoch=%u at_ms=%u projected_frames=%d "
               "muted_frames=%u cursor_err_us=%+d action=%s%s",
               (unsigned)e.sid, (unsigned)e.epoch, (unsigned)e.at, e.scheduled,
               (unsigned)e.dropped, e.err, e.domain, detail);
      break;
    }
    case ACQUIRE:
      ESP_LOGI(TAG,
               "acquire: sid=%u epoch=%u at_ms=%u rtp=%u err_us=%+d domain=%s "
               "buffered=%u",
               (unsigned)e.sid, (unsigned)e.epoch, (unsigned)e.at,
               (unsigned)e.rtp, e.err, e.domain, (unsigned)e.blocks);
      break;
    case SESSION:
      ESP_LOGI(TAG,
               "session: sid=%u at_ms=%u setup_ms=%d ready_ms=%d data_ms=%d "
               "anchor_ms=%d sample_ms=%d err_us=%+d domain=%s",
               (unsigned)e.sid, (unsigned)e.at, e.setup, e.ready, e.data,
               e.anchor, e.ms, e.err, e.domain);
      break;
    case SEEK:
      ESP_LOGI(TAG,
               "seek: sid=%u epoch=%u at_ms=%u sample_ms=%d sound_ms=%d "
               "dropped=%u trimmed=%u old=%u err_us=%+d domain=%s",
               (unsigned)e.sid, (unsigned)e.epoch, (unsigned)e.at, e.scheduled,
               e.ms, (unsigned)e.dropped, (unsigned)e.trimmed,
               (unsigned)e.backlog, e.err, e.domain);
      break;
    case DRY:
    case WET:
      ESP_LOGI(TAG,
               "dropout: %s sid=%u epoch=%u at_ms=%u cause=%s duration_ms=%d "
               "buffered=%u packet_ms=%d ptp_ms=%d decode_ms=%d",
               e.kind == DRY ? "start" : "end", (unsigned)e.sid,
               (unsigned)e.epoch, (unsigned)e.at, e.cause, e.ms,
               (unsigned)e.blocks, e.packet, e.ptp, e.decode);
      break;
    }
  }
}
