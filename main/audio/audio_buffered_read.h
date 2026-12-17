// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <errno.h>
#include <stdbool.h>

// Only poll faster on an empty nonblocking listener. Real socket errors
// keep the normal backoff even during the experiment.
static inline unsigned audio_buffered_accept_ticks(int error, bool fast_accept,
                                                   unsigned normal_ticks) {
  return fast_accept && (error == EAGAIN || error == EWOULDBLOCK)
             ? 1U
             : normal_ticks;
}

// A receive timeout says nothing about the lifetime of the RTSP session.
// Never retry hard socket errors. EOF is handled separately by the reader.
static inline bool audio_buffered_retry(int error, bool playing,
                                        bool keep_open) {
  return (error == EAGAIN || error == EWOULDBLOCK) && (!playing || keep_open);
}
