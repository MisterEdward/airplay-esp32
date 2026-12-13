// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <errno.h>
#include <stdbool.h>

// A receive timeout says nothing about the lifetime of the RTSP session.
// Never retry hard socket errors. EOF is handled separately by the reader.
static inline bool audio_buffered_retry(int error, bool playing,
                                        bool keep_open) {
  return (error == EAGAIN || error == EWOULDBLOCK) && (!playing || keep_open);
}
