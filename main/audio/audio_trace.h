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
} audio_trace_status_t;

void audio_trace_setup(uint32_t sid, int64_t connected_us, bool tcp);
void audio_trace_ready(void);
void audio_trace_data(void);
void audio_trace_anchor(void);
void audio_trace_seek(int64_t flush_us);
void audio_trace_epoch(uint32_t epoch);
void audio_trace_pause(void);
void audio_trace_packet(void);
void audio_trace_pcm(uint32_t epoch, uint32_t rtp);
void audio_trace_render(const audio_engine_v2_t *engine, uint32_t epoch,
                        int64_t local_ns, int64_t network_ns, bool ptp,
                        bool locked, uint32_t backlog, const int16_t *pcm,
                        size_t frames, size_t concealed);
void audio_trace_status(audio_trace_status_t *out);
void audio_trace_drain(void);
