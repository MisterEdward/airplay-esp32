// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "audio_engine_v2.h"

typedef struct {
  int packet_ms;
  int decode_ms;
  uint32_t dropouts;
  int64_t dropout_ms;
  const char *cause;
  uint32_t lost;
  uint32_t recovery_requests, resumed;
  int startup_ms, seek_ms;
  int setup_ms, ready_ms, data_ms, anchor_ms, ready_to_sample_ms;
} audio_trace_status_t;

#define AUDIO_DROPOUT_CAPACITY 320
typedef struct {
  int64_t start_ms; // Monotonic time since boot, independent of the PTP master.
  uint32_t duration_ms;
  const char *cause;
  uint32_t sid, epoch;
  int16_t packet_ms, decode_ms, ptp_ms;
  uint16_t blocks;
  bool tcp, resumed;
  uint8_t attempts;
  bool ptp_retry;
} audio_dropout_t;

// Called on verified play intent only. Returns true when the clock owner
// should retry. No allocations, socket calls or clock changes here.
bool audio_trace_clock_wait(uint32_t sid, uint32_t epoch, bool ptp,
                            size_t blocks);
void audio_trace_clock_ready(void);

// IDs start at 1 on each boot. False if the entry has been overwritten.
bool audio_trace_dropout(uint32_t id, audio_dropout_t *out, bool *ongoing);

// Reserve the interruption history. Without it only the totals are kept.
bool audio_trace_init(void);
void audio_trace_setup(uint32_t sid, int64_t connected_us, bool tcp);
void audio_trace_ready(void);
void audio_trace_data(void);
void audio_trace_anchor(void);
void audio_trace_seek(int64_t flush_us);
// Diagnostic only. Neither call changes the timeline or arms a flush.
void audio_trace_track_boundary(uint32_t sid, uint32_t from_rtp);
void audio_trace_track_blocked(uint32_t epoch, uint32_t rtp);
void audio_trace_epoch(uint32_t epoch);
void audio_trace_pause(void);
void audio_trace_packet(void);
void audio_trace_pcm(uint32_t epoch, uint32_t rtp);
void audio_trace_start_stall(const audio_engine_v2_t *engine, int64_t now_us,
                             size_t blocks);
void audio_trace_render(const audio_engine_v2_t *engine, uint32_t epoch,
                        int64_t local_ns, int64_t network_ns, bool ptp,
                        bool locked, uint32_t backlog, const int16_t *pcm,
                        size_t frames, size_t concealed);
void audio_trace_handover(uint32_t epoch, int64_t local_ns, uint32_t played,
                          uint32_t muted, int64_t error_us, const char *action,
                          int residual_us);
void audio_trace_status(audio_trace_status_t *out);
void audio_trace_drain(void);
