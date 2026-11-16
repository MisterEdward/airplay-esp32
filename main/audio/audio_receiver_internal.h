#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lwip/sockets.h"

#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"

#include "audio_buffer.h"
#include "audio_decoder.h"
#include "audio_receiver.h"
#include "audio_stream.h"
#include "audio_timing.h"

#define MAX_RTP_PACKET_SIZE 2048

// Pending deferred FLUSHBUFFERED ranges (shairport-sync keeps the same few).
#define DEFERRED_FLUSH_SLOTS 4

typedef struct {
  volatile bool in_use; // written last by the RTSP task
  uint32_t from_seq;    // 23-bit
  uint32_t until_seq;   // 23-bit, exclusive
  uint32_t from_ts;
  uint32_t until_ts;
  uint32_t dropped;
  int64_t armed_us;
} deferred_flush_t;

// Signed distance a - b in the sender's 23-bit sequence space.
static inline int32_t seq23_diff(uint32_t a, uint32_t b) {
  return (int32_t)(((a - b) & 0x7FFFFF) << 9) >> 9;
}

// What the buffered reader and decoder tasks are doing right now.
typedef enum {
  BUFFERED_READER_IDLE = 0,    // no data connection
  BUFFERED_READER_RECV,        // in recv(): the TCP window is ours to fill
  BUFFERED_READER_SLOT_WAIT,   // no free slot: the TCP window is closing
  BUFFERED_READER_DEBUG_STALL, // /api/debug/stall
} buffered_reader_state_t;

typedef enum {
  BUFFERED_DECODER_IDLE = 0,    // ready queue empty
  BUFFERED_DECODER_HOLD_ANCHOR, // post-seek packet, waiting for the anchor
  BUFFERED_DECODER_RING_FULL,   // PCM ring full: normal back-pressure
  BUFFERED_DECODER_DECODING,
} buffered_decoder_state_t;

// Milliseconds since boot, 32-bit (wraps after 49 days; compare by
// subtraction).  0 is reserved for "never".
static inline uint32_t rx_now_ms(void) {
  uint32_t ms = (uint32_t)(esp_timer_get_time() / 1000LL);
  return ms ? ms : 1;
}

typedef struct {
  audio_stream_t *stream;
  audio_stream_t *realtime_stream;
  audio_stream_t *buffered_stream;

  audio_decoder_t *decoder;
  audio_buffer_t buffer;
  audio_timing_t timing;

  audio_stats_t stats;

  int data_socket;
  int control_socket;
  TaskHandle_t task_handle;
  TaskHandle_t control_task_handle;
  uint16_t data_port;
  uint16_t control_port;

  int buffered_listen_socket;
  int buffered_client_socket;
  uint16_t buffered_port;
  TaskHandle_t buffered_task_handle;         // TCP reader
  TaskHandle_t buffered_decoder_task_handle; // decrypt + decode
  uint8_t *buffered_recv_buffer;
  // Compressed-packet hand-off between the reader and the decoder.  Slots
  // live in PSRAM; the queues carry slot indices.  A generation counter,
  // bumped by audio_receiver_seek_flush(), lets the decoder tell packets
  // that were already in flight before a seek from packets that belong to
  // the new position — the former are dropped, the latter are HELD until the
  // anchor arrives and then gated by RTP timestamp.  Holding instead of
  // discarding is what makes a seek start ~0.5 s sooner: the sender's first
  // burst after FLUSHBUFFERED usually lands before SETRATEANCHORTIME.
  void *buffered_packet_pool;
  QueueHandle_t buffered_free_queue;
  QueueHandle_t buffered_ready_queue;
  volatile uint32_t buffered_generation;
  // Diagnostics
  uint32_t buffered_connections;
  uint32_t buffered_stall_timeouts;
  uint32_t buffered_held_packets;     // packets held for an anchor (total)
  uint32_t buffered_generation_drops; // packets dropped as pre-seek
  uint32_t buffered_pre_anchor_drops; // hold queue full before anchor
  int64_t buffered_last_packet_us;
  int64_t buffered_flush_us; // when the last seek flush happened
  // Dropout diagnostics, read from other tasks (audio_rx_monitor.c): 32-bit
  // so a read is never torn.  Times are rx_now_ms().
  volatile uint8_t buffered_reader_state;         // buffered_reader_state_t
  volatile uint8_t buffered_decoder_state;        // buffered_decoder_state_t
  volatile uint32_t buffered_bytes_received;      // off the socket; wraps
  volatile uint32_t buffered_last_byte_ms;        // last recv() with data
  volatile uint32_t buffered_last_packet_ms;      // last complete packet
  volatile uint32_t buffered_decoder_progress_ms; // last frame into the ring
  // /api/debug/stall: the reader does not call recv() until this time
  // (rx_now_ms(); 0 = off).  Test knob, never set by the firmware itself.
  volatile uint32_t buffered_debug_stall_until_ms;
  uint32_t buffered_debug_stalls;

  // Immediate FLUSHBUFFERED names the first sequence number of the new
  // position (flushUntilSeq).  Everything below it is old backlog still in
  // flight and can be dropped at the socket; everything from it on is the
  // new position.  23-bit sequence space, as the sender numbers it.
  uint32_t flush_until_seq;
  uint32_t flush_until_ts;
  volatile bool flush_until_active;

  // Seek trace: what the sender sends between an immediate flush and the
  // anchor.  Written by the reader, logged by the reader and the RTSP task.
  struct {
    bool active;        // until the anchor (RTSP task logs)
    bool reader_active; // until the first new-position packet
    uint32_t old_min_rtp;
    uint32_t old_max_rtp;
    uint32_t old_packets;
    uint32_t new_packets;
    uint32_t old_bytes;
    uint32_t new_bytes;
    uint32_t recycled;
    int64_t first_packet_us;
    int64_t last_old_us;
    int64_t first_new_us;
    int64_t last_packet_us;
    uint32_t first_new_seq;
    uint32_t first_new_rtp;
    int64_t last_report_us;
  } seek_trace;

  // Deferred-flush trace: what arrives after a FLUSHBUFFERED with
  // flushFrom*/flushUntil*, split by sequence number against [from, until).
  // Written by the reader; diagnostic only.
  struct {
    bool active;
    uint32_t from_seq;
    uint32_t until_seq;
    uint32_t from_ts;
    uint32_t until_ts;
    int64_t started_us;
    int64_t last_report_us;
    uint32_t below;  // seq < from
    uint32_t inside; // from <= seq < until
    uint32_t above;  // seq >= until
    uint32_t inside_min_rtp;
    uint32_t inside_max_rtp;
    uint32_t above_first_rtp;
    uint32_t above_first_seq;
    int64_t above_first_us;
  } deferred_trace;
  volatile uint32_t deferred_last_seq; // last seq the reader saw (23-bit)
  volatile uint32_t decoded_last_seq;  // last seq the decoder queued (23-bit)
  deferred_flush_t deferred_flushes[DEFERRED_FLUSH_SLOTS];

  uint8_t *decrypt_buffer;
  size_t decrypt_buffer_size;

  uint64_t blocks_read;
  uint64_t blocks_read_in_sequence;

  // NACK retransmission support
  struct sockaddr_in client_control_addr; // Client's control address for NACKs
  bool retransmit_enabled;                // True when client address is set
  int64_t last_resend_error_time_us;      // Backoff timer on sendto failure
  bool rtp_sequence_valid;
  uint16_t resend_window_first;
  uint64_t resend_missing_mask;
  int64_t resend_last_request_time_us;

  // Post-seek RTP gates: together they form a window [discard_before_rtp,
  // discard_above_rtp] around the new anchor.  Frames outside the window are
  // discarded in audio_stream_process_frame before they enter the ring buffer,
  // preventing the stale-frame / repeated-bulk-flush loop.
  //
  //   discard_before_rtp — drop frames with RTP < anchor (forward-seek stale)
  //   discard_above_rtp  — drop frames with RTP > anchor+10s (backward-seek
  //                        stale, e.g. seek-to-start where old pre-buffer
  //                        frames have much higher RTP than the new anchor)
  //
  // Both are always armed together; whichever direction the seek went, one
  // gate fires and the other is harmless.  Each self-disarms on the first
  // frame that passes it (FIFO TCP order guarantees stale frames drain first).
  // Written by the RTSP task, read by the TCP buffered task — uint32_t write
  // is atomic on Xtensa; arm bool last so reader never sees stale threshold.
  uint32_t discard_before_rtp;
  bool discard_before_rtp_valid;
  uint32_t discard_above_rtp;
  bool discard_above_rtp_valid;
  // Set by audio_receiver_seek_flush() to ensure the gates are armed on the
  // next SETRATEANCHORTIME even when the buffer was already empty (forward
  // seek: flush empties buffer before anchor arrives, so seek detection in
  // set_anchor_time would otherwise find no oldest_rtp and skip arming).
  bool arm_gate_on_next_anchor;
  // Set by audio_receiver_seek_flush() to reject ALL incoming frames until
  // the next SETRATEANCHORTIME provides a valid anchor.  Without this, stale
  // TCP data (from the old track still draining the socket buffer) fills the
  // ring buffer between FLUSHBUFFERED and the anchor, causing a second flush
  // and doubling the startup delay.
  bool discard_all_until_anchor;
  // Track boundary named by a deferred FLUSHBUFFERED (flushFromTS): the next
  // track starts at this timestamp.  The old track's last packet reaches
  // past it; those samples are cut before they enter the ring (see
  // audio_stream_process_accepted_frame).  Written by the RTSP task, value
  // first; read by the decoder task.
  uint32_t track_end_ts;
  volatile bool track_end_valid;
  uint32_t track_end_cuts; // packets cut (diagnostic)
  // The sender's last SETRATEANCHORTIME was rate=0 and no rate=1 has come
  // since: it is paused.  What it sends now is the lead for a later resume,
  // and only its next anchor may start it.
  volatile bool sender_paused;
  // Set when an RTSP reply could not be handed to the sender because its
  // receive window stayed shut past the socket's send timeout.  Cleared as
  // soon as it reads again.  A sender that will not read our reply is not
  // about to anchor either.
  volatile int64_t sender_unresponsive_us;

  // Snapshot of the expected RTP position taken the moment the sender signals
  // PAUSE (SETRATEANCHORTIME rate=0).  Path B in audio_receiver_set_anchor_time
  // uses this as the reference when comparing the new anchor on RESUME, so
  // that a long pause does not make the wall-clock-elapsed estimate overshoot
  // by (pause_duration × sample_rate) and false-trigger a seek flush.
  // Cleared on flush/reset and consumed after one use.
  uint32_t paused_rtp;
  bool paused_rtp_valid;
} audio_receiver_state_t;

// Lightweight RTP gate used by the buffered TCP task before decrypt/decode.
// Returns false for frames that belong to the pre-seek/old-track backlog.
bool audio_stream_accept_timestamp(audio_receiver_state_t *state,
                                   uint32_t timestamp);

// Decode and queue a frame whose timestamp has already passed the RTP gate.
bool audio_stream_process_accepted_frame(audio_receiver_state_t *state,
                                         uint32_t timestamp,
                                         const uint8_t *audio_data,
                                         size_t audio_len);

// Convenience entry point for realtime paths: gate, then decode and queue.
bool audio_stream_process_frame(audio_receiver_state_t *state,
                                uint32_t timestamp, const uint8_t *audio_data,
                                size_t audio_len);

// Slots in the buffered free and ready queues; false when there are none
// (no buffered stream).  Safe against a concurrent stream stop.
bool audio_stream_buffered_queue_depths(audio_receiver_state_t *state,
                                        int *free_slots, int *ready);

// Dropout monitor (audio_rx_monitor.c): logs when the PCM ring runs low or
// dry while playing, and backs audio_receiver_get_rx_diag().
void audio_rx_monitor_start(audio_receiver_state_t *state);

static inline audio_receiver_state_t *
audio_stream_state(audio_stream_t *stream) {
  return (audio_receiver_state_t *)stream->ctx;
}
