// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

// MediaRemote relay, as Shairport Sync's mrp_relay.c does it (and an AirPort
// Express before it). Controller messages are relayed unchanged.
// An optional subscription initiated by the receiver uses its own stream.
//
// A controller (a remote-control connection: another iPhone or iPad, or the
// playing iPhone's own) sends MediaRemote messages as POST /command with
// {params: {data}} and X-Apple-StreamID. Each of its streams gets a stream
// number of ours on the source, opened with remoteConrolSessionCreate on the
// source's event channel, and its messages go to the source as POST /command
// on that channel, tagged with that number. The source's replies and updates
// come back as POST /command on its own RTSP connection with the number, and
// go to the controller as POST /command on the controller's event channel.
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "rtsp_conn.h"
#include "mrp_codec.h"

bool rtsp_relay_init(void);

// Optional receiver subscription. Only for the next eligible Mac session.
void rtsp_relay_arm(bool enable);
bool rtsp_relay_armed(void);
void rtsp_relay_prepare(uint32_t sid, const mrp_mac_t *info);
void rtsp_relay_record(uint32_t sid, int64_t now);
void rtsp_relay_poll(int64_t now);

// POST /command on a remote-control connection.
void rtsp_relay_from_controller(rtsp_conn_t *conn, uint32_t controller_stream,
                                const uint8_t *body, size_t body_len);

// POST /command with X-Apple-StreamID on the source's connection. Returns
// false if the stream is none of ours.
bool rtsp_relay_from_source(uint32_t source_stream, const uint8_t *body,
                            size_t body_len);

// An unanswered Mac stream may switch to a local responder. A native
// reply and this claim are mutually exclusive for the entire stream.
bool rtsp_relay_claim_silent(rtsp_conn_t *conn, uint32_t stream);
bool rtsp_relay_write_local(rtsp_conn_t *conn, uint32_t stream,
                            const uint8_t *data, size_t len);

// A controller's event connection was accepted (sock) or has closed (-1).
// Serialised with the writes to it.
void rtsp_relay_set_event_client(rtsp_conn_t *conn, int sock);

// A controller connection is going away: forget its streams. Call before its
// sockets are closed.
void rtsp_relay_forget(rtsp_conn_t *conn);

// TEARDOWN can retire just one channel on a persistent connection.
void rtsp_relay_forget_stream(rtsp_conn_t *conn, uint32_t stream);

// The source has gone, and its sessions with it: forget every stream. The
// server closes the controller connections; they come back when the relay
// is advertised again.
void rtsp_relay_reset(void);
