#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Stream SETUP reply in the streamConnections schema, used when the sender's
 * request carries streams[].streamConnections (it does once the receiver
 * advertises feature bit 59).  Layout taken from macOS AirPlayReceiver
 * _GeneralAudioSetup (docs/MDC.md):
 *   { streams: [ { type, [streamID], audioBufferSize,
 *                  streamConnections: {
 *                    streamConnectionTypeRTP or APAP: { streamConnectionKeyPort
 * }, [streamConnectionTypeRTCP: { streamConnectionKeyPort }],
 *                    [streamConnectionTypeMediaDataControl:
 *                                              { streamConnectionKeyPort }] }
 * } ] }
 * There are no dataPort/controlPort keys in this schema.
 */
typedef struct {
  int64_t type;
  bool has_stream_id;
  int64_t stream_id;
  bool has_buffer_size;
  uint32_t audio_buffer_size;
  uint16_t rtp_port; /* exactly one media port */
  uint16_t apap_port;
  uint16_t rtcp_port; /* 0 = omit */
  uint16_t mdc_port;  /* 0 = omit */
} bplist_stream_reply_t;

// Flat reply dictionaries for MDC. Numeric fields preserve all 64 bits.
size_t bplist_build_int_dict(uint8_t *out, size_t cap, const char *const *keys,
                             const int64_t *values, size_t count);

/* Returns the plist length, or 0 if it does not fit. */
size_t bplist_build_stream_reply_v2(uint8_t *out, size_t cap,
                                    const bplist_stream_reply_t *r);
