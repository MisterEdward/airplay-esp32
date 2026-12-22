// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Per-connection state, owned by RTSP and MDC under the command lock.
typedef struct {
  uint32_t sample_rate;
  uint32_t scale;
  int64_t value;
  uint64_t clock_id;
  uint64_t network_ns;
  int64_t shift_ns; // Part of network_ns added by mdc_apap_shift().
  bool running;
} mdc_apap_t;

typedef enum {
  APAP_NO_CHANGE,
  APAP_PLAY,
  APAP_PAUSE,
  APAP_QUERY,
  APAP_NEED_CLOCK, // Valid local play request, no usable PTP sample yet.
  APAP_INVALID,
} apap_action_t;

// strt selects local PTP time, srat carries the sender's PTP anchor.
// Returns the sample on the same grid used by the TCP reader.
apap_action_t mdc_apap_command(mdc_apap_t *state, uint32_t cmd,
                               const uint8_t *body, size_t len,
                               uint64_t clock_id, uint64_t now_ns,
                               uint32_t *sample);
// A local anchor waited for its audio: `shift_ns` in all since it was set.
void mdc_apap_shift(mdc_apap_t *state, int64_t shift_ns);
size_t mdc_apap_reply(const mdc_apap_t *state, uint8_t *out, size_t cap);

// Lead between a strt and the receiver-chosen first sample (volatile probe
// knob, 20..1000 ms, default 120).
void mdc_apap_set_local_lead_ms(uint32_t ms);
uint32_t mdc_apap_get_local_lead_ms(void);
