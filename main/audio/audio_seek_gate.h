// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stdint.h>

// Apple numbers buffered packets modulo 2^23. The other header bit is
// independent of sequence order. Pack the boundary and flags into a single
// atomic word so a reader can never disarm a replacement boundary.
#define SEEK_SEQ_MASK   0x7FFFFFU
#define SEEK_SEQ_ACTIVE (1U << 23)
#define SEEK_HOLD       (1U << 24)
#define SEEK_RESETTING  (1U << 25)
#define SEEK_ORDERED    (1U << 26)

typedef struct {
  uint32_t word;
} audio_seek_gate_t;

typedef enum {
  SEEK_PASS,
  SEEK_OLD,
  SEEK_FIRST,
  SEEK_RENUMBERED,
  SEEK_RETRY
} audio_seek_result_t;

static inline void audio_seek_reset(audio_seek_gate_t *g) {
  __atomic_store_n(&g->word, SEEK_RESETTING, __ATOMIC_RELEASE);
}

static inline void audio_seek_arm(audio_seek_gate_t *g, bool enabled,
                                  uint32_t until) {
  uint32_t word = enabled ? (until & SEEK_SEQ_MASK) | SEEK_SEQ_ACTIVE |
                                SEEK_HOLD | SEEK_ORDERED
                          : 0;
  __atomic_store_n(&g->word, word, __ATOMIC_RELEASE);
}

// The anchor releases the decoder. The TCP reader might still be draining
// old data, so only the reader may clear the sequence boundary.
static inline void audio_seek_release(audio_seek_gate_t *g) {
  __atomic_fetch_and(&g->word, ~SEEK_HOLD, __ATOMIC_RELEASE);
}

static inline bool audio_seek_held(const audio_seek_gate_t *g) {
  return (__atomic_load_n(&g->word, __ATOMIC_ACQUIRE) &
          (SEEK_HOLD | SEEK_RESETTING)) != 0;
}

// With a boundary, RTP window checks belong to the consumer. A reader
// checking a later packet could clear the window ahead of the held queue.
static inline bool audio_seek_ordered(const audio_seek_gate_t *g) {
  return (__atomic_load_n(&g->word, __ATOMIC_ACQUIRE) & SEEK_ORDERED) != 0;
}

static inline audio_seek_result_t audio_seek_packet(audio_seek_gate_t *g,
                                                    uint32_t seq) {
  uint32_t word = __atomic_load_n(&g->word, __ATOMIC_ACQUIRE);
  if (word & SEEK_RESETTING)
    return SEEK_RETRY;
  if (!(word & SEEK_SEQ_ACTIVE))
    return SEEK_PASS;
  const uint32_t behind = (word - seq) & SEEK_SEQ_MASK;
  // V1's bounded backlog rule. A much larger backwards jump starts a
  // different sequence space. A small forward jump can skip lost packets.
  if (behind > 0 && behind < 16384U)
    return SEEK_OLD;
  if (!__atomic_compare_exchange_n(&g->word, &word,
                                   word & (SEEK_ORDERED | SEEK_HOLD), false,
                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
    return SEEK_RETRY;
  return behind && behind <= (1U << 22) ? SEEK_RENUMBERED : SEEK_FIRST;
}
