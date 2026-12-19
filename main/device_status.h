#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"
#include "rtsp_events.h"
#include "mrp_progress.h"
#include "esp_err.h"

/**
 * One place that knows what the speaker is doing right now, for the web UI
 * (/api/status) and for diagnostics.  Subscribes to RTSP events to keep the
 * "now playing" metadata; everything else is read live from the modules.
 */

esp_err_t device_status_init(void);

// Read the same merged metadata as the web card, without JSON or art bytes.
bool device_status_metadata(rtsp_metadata_t *out, uint32_t *art_seq,
                            mrp_progress_t *progress);

/** Build the /api/status document.  Caller owns the returned object. */
cJSON *device_status_build_json(void);

/**
 * Copy the current artwork into a newly allocated PSRAM buffer owned by the
 * caller (free with heap_caps_free/free). Returns false when none is stored.
 */
bool device_status_copy_artwork(uint8_t **out_buf, size_t *out_len,
                                int *out_format);

// Optional catalog hint for a verified current song, valid only in RAM.
bool device_status_catalog(uint32_t seq, const char *title, const char *artist,
                           const char *album, uint64_t id, bool lyrics);

bool device_status_artwork_matches(uint32_t seq);

// Only return the artwork matching the metadata snapshot.
bool device_status_copy_artwork_seq(uint8_t **out_buf, size_t *out_len,
                                    int *out_format, uint32_t seq);

/** Mark the running image valid (OTA rollback) once the device is healthy. */
void device_status_ota_mark_valid_if_pending(const char *reason);
