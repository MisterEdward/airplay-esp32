#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "hap.h"
#include "rtsp_conn.h"

/*
 * Media Data Control listener. RTP commands use the RTSP anchor and flush
 * handlers. APAP starts return an anchor dictionary on the media timeline.
 * One listener at a time. Starting a new one stops the previous.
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
                    size_t plist_len, volatile bool *stop, uint8_t *reply,
                    size_t cap, size_t *written);

/* Stop the listener if it belongs to sid (0 = whichever is running). */
void rtsp_mdc_stop(uint32_t sid);

/* Full plist dumps of SETUP bodies and MDC messages in the log.  Off by
 * default: they fill the journal.  One summary line per MDC message is
 * always logged. */
void rtsp_mdc_set_verbose(bool verbose);
bool rtsp_mdc_get_verbose(void);
