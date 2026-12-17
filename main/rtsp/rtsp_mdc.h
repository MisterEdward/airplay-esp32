#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "hap.h"
#include "rtsp_conn.h"

/*
 * Media Data Control listener, stage 1 (probe): accept the sender's MDC
 * connection, derive the DataStream keys, decrypt every message, log its
 * header and a sanitized plist tree, and answer each 'sync' request with an
 * empty-dictionary 'rply' (status 0).  'srat'/'strt' and 'fshb' are applied
 * through the SETRATEANCHORTIME and FLUSHBUFFERED code before the reply;
 * other commands are only logged.  One listener at a time; starting a new
 * one stops the previous.  See docs/MDC.md.
 */

/* Listen on an ephemeral port for session sid.  The keys come from the
 * pairing secret of hap (the full SRP key for transient pairing and the
 * 32-byte shared secret are both tried) and the SETUP seed. */
esp_err_t rtsp_mdc_start(rtsp_conn_t *conn, uint32_t sid,
                         const hap_session_t *hap, uint64_t seed,
                         uint16_t *port);

/* Implemented in rtsp_handlers.c: apply an MDC command to the session the
 * way the matching RTSP method would ('srat'/'strt' as SETRATEANCHORTIME,
 * 'fshb' as FLUSHBUFFERED), serialized with the RTSP handlers.  Returns
 * false for commands not mapped yet or when *stop was raised while waiting
 * for the lock. */
bool rtsp_mdc_apply(rtsp_conn_t *conn, uint32_t command, const uint8_t *plist,
                    size_t plist_len, volatile bool *stop);

/* Stop the listener if it belongs to sid (0 = whichever is running). */
void rtsp_mdc_stop(uint32_t sid);
