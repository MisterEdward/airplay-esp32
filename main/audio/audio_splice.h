// SPDX-License-Identifier: GPL-3.0-or-later
// The PCM ring addresses blocks on one grid of frame-long steps per epoch. A
// sender can step its RTP by part of a frame without a new epoch, at a track
// change or in the middle of a song. Waiting for the ring to play out before
// taking the new grid leaves a gap. Cut the new frames on the old grid
// instead: every sample keeps its own RTP position, only the block borders
// move. Decode task only, apart from the switch.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "audio_engine_v2.h"

typedef struct {
  int16_t *pcm; // The block being filled, one storage block in PSRAM.
  int16_t *old; // Another, to read the old track from the ring.
  bool active;
  bool audio; // The block being filled ends in audio, not in padding.
  uint32_t epoch;
  uint8_t channels;
  uint32_t start; // RTP of the block being filled, always on the ring's grid.
  uint32_t fill;
  uint32_t count; // Splices since boot.
  bool late;      // Skipping a track that came after its start had played.
  uint32_t late_epoch;
  uint32_t late_rtp;
} audio_splice_t;

// Without storage the ring behaves as before, so a failure is not fatal.
bool audio_splice_init(audio_splice_t *splice);

// Can a frame that does not fit the ring's grid be joined to it now?
bool audio_splice_ready(const audio_splice_t *splice,
                        const audio_engine_v2_t *engine);

// audio_engine_v2_push_pcm_wait() for a decoded frame at any RTP. A step back
// without a flush keeps the audio already queued and drops the overlap.
bool audio_splice_push(audio_splice_t *splice, audio_engine_v2_t *engine,
                       uint32_t epoch, uint32_t rtp, const int16_t *pcm,
                       size_t samples, uint8_t channels, uint32_t timeout_ms);

// Ramp the first or last AUDIO_GAP_FADE_FRAMES frames next to silence.
void audio_splice_fade(int16_t *pcm, size_t frames, uint8_t channels, bool in);

// audio_engine_v2_deferred_flush() that keeps the samples ahead of a cut in
// the middle of a block.
size_t audio_splice_flush(audio_splice_t *splice, audio_engine_v2_t *engine,
                          uint32_t epoch, uint32_t flush_rtp);

// Is the frame at `rtp`, after the one at `last_rtp`, the first of the next
// track? A track rarely ends on the border of a block, so the next one starts
// inside the old one's last block, or up to 0.7 s before what was already sent
// of it (AutoMix). Both senders report that track's start at this very RTP.
// The iPhone announces the forward case (flushFromTS), the Mac only
// sometimes.
bool audio_splice_track_start(const audio_splice_t *splice,
                              const audio_engine_v2_t *engine,
                              uint32_t last_rtp, uint32_t rtp);

// What to do with each decoded frame, `track_start` being the answer above for
// it. A track sent after its start has played, as after a seek just before a
// track change, is decoded unheard up to the first frame that can still be cut
// in. Playing the old track to its end instead kept it for up to 4 s while the
// other speakers had moved on.
typedef enum {
  AUDIO_SPLICE_CUT_NONE,   // Push it.
  AUDIO_SPLICE_CUT_START,  // Cut, then push: the track's first frame.
  AUDIO_SPLICE_CUT_SKIP,   // Drop it.
  AUDIO_SPLICE_CUT_INSIDE, // Cut, then push: a later frame.
} audio_splice_cut_t;
audio_splice_cut_t audio_splice_track_cut_at(audio_splice_t *splice,
                                             audio_engine_v2_t *engine,
                                             uint32_t epoch, uint32_t rtp,
                                             bool track_start, bool forward);

// Drop the old track from `rtp` on. A decoder that starts afresh fades its
// first frame in, so mix the old track into it, fading out the same way. A
// frame from `inside` the track is faded in here first.
void audio_splice_track_cut(audio_splice_t *splice, audio_engine_v2_t *engine,
                            uint32_t epoch, uint32_t rtp, int16_t *pcm,
                            size_t samples, uint8_t channels, bool inside);

// seek_mode?trackcut. Applies at the next track.
void audio_splice_set_track_cut(bool enabled);
bool audio_splice_get_track_cut(void);

// seek_mode?splice. Applies at the next step.
void audio_splice_set_enabled(bool enabled);
bool audio_splice_get_enabled(void);
