// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// All times are monotonic. Only missing scheduled media counts as a gap.
// A silent recording, initial preroll and intentional pauses do not.
typedef struct {
  bool acquired;
  const char *cause;
  int64_t since_us;
  int64_t total_us;
  uint32_t count;
} audio_gap_t;

static inline const char *audio_gap_cause(bool tcp, bool ptp, int packet_ms,
                                          int sample_ms, int decode_ms,
                                          bool jump) {
  if (ptp && jump)
    return "ptp_jump";
  if (ptp && (sample_ms < 0 || sample_ms >= 1000))
    return "ptp";
  if (packet_ms < 0 || packet_ms >= 500)
    return tcp ? "tcp" : "udp";
  if (decode_ms < 0 || decode_ms >= 250)
    return "decoder";
  return "underrun";
}

typedef enum { GAP_NONE, GAP_START, GAP_END } audio_gap_edge_t;

static inline audio_gap_edge_t audio_gap_begin(audio_gap_t *g, int64_t us,
                                               const char *cause) {
  if (g->cause)
    return GAP_NONE;
  g->count++;
  g->since_us = us;
  g->cause = cause;
  return GAP_START;
}

static inline audio_gap_edge_t audio_gap_update(audio_gap_t *g, int64_t us,
                                                bool playing, bool media,
                                                const char *cause) {
  if (!playing)
    g->acquired = false;
  else if (media)
    g->acquired = true;
  if (g->acquired && !media)
    return audio_gap_begin(g, us, cause);
  if (!g->cause)
    return GAP_NONE;
  if (us > g->since_us)
    g->total_us += us - g->since_us;
  g->cause = NULL;
  return GAP_END;
}

static inline int64_t audio_gap_total(const audio_gap_t *g, int64_t now_us) {
  return g->total_us +
         (g->cause && now_us > g->since_us ? now_us - g->since_us : 0);
}
