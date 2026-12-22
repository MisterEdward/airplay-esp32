#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "hap.h"
#include "mdc_apap.h"

/**
 * RTSP Connection State Management
 * Consolidates all session state for an AirPlay connection
 */

// Data connections a remote control may hold open at once on its type 130
// data port (one per stream it set up and has not closed).
#define RTSP_RC_DATA_CLIENTS 4

// Forward declaration
typedef struct rtsp_conn rtsp_conn_t;

/**
 * Connection state struct - consolidates all session state
 */
struct rtsp_conn {
  // HAP session for pairing/encryption
  hap_session_t *hap_session;
  bool encrypted_mode;
  bool owns_session;
  volatile bool retired; // replaced: no more commands

  // Volume control: Q15 fixed-point (0-32768)
  // 32768 = 0 dB (unity), 0 = mute
  volatile int32_t volume_q15;
  float volume_db;
  // Stable identity of the sender (AirPlay 2 SETUP "deviceID", normalised),
  // used to remember its volume.  Empty until the sender identifies itself.
  char source_id[40];
  char source_name[48]; // friendly name from SETUP, for logs/status
  char source_model[32];
  bool volume_from_sender; // a volume was received on this session
  // Diagnostics: per-connection id and timestamps for the event log.
  uint32_t sid;
  int64_t connected_us;
  uint32_t requests;
  // Session-start trace: every request is logged at INFO until the first
  // anchor that starts playback, with the sender's gap since our previous
  // reply and our handling time.
  int64_t last_reply_us;
  bool start_traced;

  // Audio streaming state
  bool stream_active;
  mdc_apap_t apap; // sample_rate == 0 for RTP
  bool stream_paused;
  int64_t stream_type;    // 96=UDP realtime, 103=TCP buffered
  uint16_t data_port;     // UDP port for audio data (type 96)
  uint16_t control_port;  // UDP port for control (retransmit requests)
  uint16_t timing_port;   // UDP port for timing (our local port)
  uint16_t event_port;    // TCP port for server->client events
  uint16_t buffered_port; // TCP port for buffered audio (type 103)
  int data_socket;
  int control_socket;
  int event_socket; // TCP listener for event port

  // Client address for AirPlay 1 timing requests
  uint32_t client_ip;           // Client IP (network byte order)
  uint16_t client_timing_port;  // Client's timing port (for sending requests)
  uint16_t client_control_port; // Client's control port

  // Codec info from ANNOUNCE/SETUP
  char codec[32];
  int sample_rate;
  int channels;
  int bits_per_sample;

  // DACP identifiers for sending commands back to the client
  char dacp_id[32];       // DACP-ID header (hex string)
  char active_remote[32]; // Active-Remote header (token string)

  // A remote-control connection (its SETUP said isRemoteControlOnly): the
  // Home app adding the speaker, or a second device controlling the one that
  // plays. It never owns the session and never touches audio, NTP, PTP or
  // the session's event channel; it has event and data ports of its own.
  // Every socket of it is read and drained: Wi-Fi receive buffers are handed
  // to lwIP uncopied, so data left unread in one starves the audio stream.
  bool remote_control_only;
  int rc_event_client;           // the controller's event connection, accepted
  uint32_t rc_event_bytes;       // received on it, discarded
  struct mrp_local *rc_local;    // optional, owned by this controller's task
  uint64_t rc_event_write_nonce; // our requests on it (rtsp_relay.c)
  int rc_data_socket;            // listener for the type 130 data stream
  uint16_t rc_data_port;         // its port
  uint32_t rc_stream_cnt;        // type 130 streams set up, for their streamID
  int rc_data_clients[RTSP_RC_DATA_CLIENTS];    // its accepted connections
  uint32_t rc_data_bytes[RTSP_RC_DATA_CLIENTS]; // received, discarded

  // AirPlay protocol version detected from request shape:
  //   0 = unknown (handshake not complete)
  //   1 = classic RAOP (Apple-Challenge / rsaaeskey / Transport: header)
  //   2 = AirPlay 2 (HAP / bplist streams)
  uint8_t protocol_version;
};

/**
 * Create a new connection state
 * @return Allocated connection state, or NULL on failure
 */
rtsp_conn_t *rtsp_conn_create(void);
void rtsp_conn_claim(rtsp_conn_t *conn);

/**
 * Free connection state and associated resources
 */
void rtsp_conn_free(rtsp_conn_t *conn);

/**
 * Reset stream-related state (called on stream teardown)
 * Keeps session alive but clears audio stream state
 */
void rtsp_conn_reset_stream(rtsp_conn_t *conn);

/**
 * Close per-connection sockets and reset stream state. Shared clocks
 * and audio are released by the server before any reconnect grace period.
 */
void rtsp_conn_cleanup(rtsp_conn_t *conn);

/**
 * Set volume in dB (converts to Q15 internally)
 * @param conn Connection state
 * @param volume_db Volume in dB (0 = max, -30 = mute)
 */
void rtsp_conn_set_volume(rtsp_conn_t *conn, float volume_db);

/**
 * Bind the connection to a sender identity (from SETUP).  Restores that
 * sender's remembered volume if it has not sent one itself yet.
 */
void rtsp_conn_identify_source(rtsp_conn_t *conn, const char *device_id,
                               const char *name, const char *model);

/**
 * Get volume as Q15 scale factor
 * @param conn Connection state
 * @return Q15 fixed-point multiplier (0 = mute, 32768 = unity)
 */
int32_t rtsp_conn_get_volume_q15(rtsp_conn_t *conn);
