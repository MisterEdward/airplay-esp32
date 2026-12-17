#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "hap.h"

/*
 * Media Data Control listener, stage 1 (probe): accept the sender's MDC
 * connection, derive the DataStream keys, decrypt every message, log its
 * header and a sanitized plist tree, and answer each 'sync' request with an
 * empty-dictionary 'rply' (status 0).  Commands are not acted on yet, so a
 * session controlled over MDC does not start playback.  One listener at a
 * time; starting a new one stops the previous.  See docs/MDC.md.
 */

/* Listen on an ephemeral port for session sid.  The keys come from the
 * pairing secret of hap (the full SRP key for transient pairing and the
 * 32-byte shared secret are both tried) and the SETUP seed. */
esp_err_t rtsp_mdc_start(uint32_t sid, const hap_session_t *hap, uint64_t seed,
                         uint16_t *port);

/* Stop the listener if it belongs to sid (0 = whichever is running). */
void rtsp_mdc_stop(uint32_t sid);
