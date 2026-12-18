#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * Write a binary plist as an indented, sanitized text tree for diagnostics.
 * Data values are reduced to their length, strings are shortened, and string
 * or integer values under identifying or secret keys (seed, token, UUID,
 * device ID, MAC address, secret, password, and exactly "name", "ID" or
 * "ClockID") are replaced by "<redacted>".
 * Malformed input stops the walk with an "!" line; nesting and the number of
 * visited objects are bounded.  Returns the number of characters written
 * (always NUL-terminated when cap > 0); output that does not fit ends with
 * "...\n".
 */
size_t bplist_dump_sanitized(const uint8_t *plist, size_t len, char *out,
                             size_t cap);

/* Connection types in streams[i].streamConnections of a SETUP request. */
#define BPLIST_CONN_RTP   0x01U
#define BPLIST_CONN_RTCP  0x02U
#define BPLIST_CONN_APAP  0x04U
#define BPLIST_CONN_APAT  0x08U
#define BPLIST_CONN_MDC   0x10U
#define BPLIST_CONN_OTHER 0x80U

/*
 * Read streams[stream_index] of a SETUP request.  Returns false when there
 * is no such stream or it has no streamConnections dictionary (the legacy
 * schema).  Otherwise sets *mask to the BPLIST_CONN_* types present and
 * *dynamic_id to the stream's supportsDynamicStreamID flag.
 */
bool bplist_stream_connections(const uint8_t *plist, size_t len,
                               size_t stream_index, uint32_t *mask,
                               bool *dynamic_id);

/* Single APAP connection using the stream's 32-byte key. */
bool bplist_stream_apap_key(const uint8_t *plist, size_t len);

/* streams[i].streamConnections.streamConnectionTypeMediaDataControl
 * .streamConnectionKeyEncryptionSeed as an unsigned 64-bit value. */
bool bplist_stream_mdc_seed(const uint8_t *plist, size_t len,
                            size_t stream_index, uint64_t *seed);

// Optional fields of Home's ConfigurationDictionary. Missing fields are -1.
// The password is never copied, only its presence and nonempty status.
typedef struct {
  int enabled, level, password_set;
} bplist_home_t;
bool bplist_home_configuration(const uint8_t *plist, size_t len,
                               bplist_home_t *out);
