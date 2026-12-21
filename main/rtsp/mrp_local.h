// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "mrp_codec.h"
#include "rtsp_conn.h"
#include <stddef.h>

// Initialize the optional shared preview cache before accepting clients.
void mrp_local_init(void);

// Called on the encrypted controller's task. Returning false keeps the
// original relay path, including the first DEVICE_INFO for every stream.
bool mrp_local_handle(rtsp_conn_t *conn, uint32_t stream, const uint8_t *body,
                      size_t len);
void mrp_local_poll(rtsp_conn_t *conn);
// Volatile Mac fallback switch. Never affects the native sender relay.
void mrp_local_set_enabled(bool on);
bool mrp_local_enabled(void);
void mrp_local_set_profile(mrp_profile_t profile);
mrp_profile_t mrp_local_profile(void);
bool mrp_local_should_close(rtsp_conn_t *conn);
void mrp_local_forget_stream(rtsp_conn_t *conn, uint32_t stream);
