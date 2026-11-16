#pragma once

#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/**
 * Audio receiver for AirPlay RTP streams
 * Handles UDP packet reception and audio decoding
 */

// Audio format info from ANNOUNCE SDP
typedef struct {
  char codec[32];      // "AppleLossless", "AAC", etc.
  int sample_rate;     // 44100, 48000, etc.
  int channels;        // 1 or 2
  int bits_per_sample; // 16, 24
  int frame_size;      // Samples per frame (ALAC: 352)

  // ALAC-specific config (from fmtp line)
  uint32_t max_samples_per_frame;
  uint8_t sample_size;
  uint8_t rice_history_mult;
  uint8_t rice_initial_history;
  uint8_t rice_limit;
  uint8_t num_channels;
  uint16_t max_run;
  uint32_t max_coded_frame_size;
  uint32_t avg_bit_rate;
  uint32_t sample_rate_config;
} audio_format_t;

// Audio encryption types
typedef enum {
  AUDIO_ENCRYPT_NONE = 0,
  AUDIO_ENCRYPT_AES_CBC,
  AUDIO_ENCRYPT_CHACHA20_POLY1305
} audio_encrypt_type_t;

// Audio encryption configuration
typedef struct {
  audio_encrypt_type_t type;
  uint8_t key[32]; // AES-128 uses 16, ChaCha20 uses 32
  uint8_t iv[16];  // AES-CBC IV
  size_t key_len;
} audio_encrypt_t;

// Audio buffer statistics
typedef struct {
  uint32_t packets_received;
  uint32_t packets_decoded;
  uint32_t packets_dropped;
  uint32_t decrypt_errors;
  uint32_t buffer_underruns;
  uint32_t buffer_overruns;
  uint32_t late_frames;
  uint16_t last_seq;
  uint32_t last_timestamp;
} audio_stats_t;

/** Live diagnostics for the status API. */
typedef struct {
  const char *sync_domain; // "ptp" / "ntp" / "local"
  bool anchor_valid;
  bool playing;
  bool acquired;
  int64_t acquire_err_us;
  int64_t servo_err_us;
  bool servo_engaged;
  uint32_t servo_trims;
  int buffered_frames;
  uint32_t gaps;
  uint32_t late_frames;
  uint32_t packets_received;
  uint32_t packets_dropped;
  uint32_t decrypt_errors;
} audio_receiver_diag_t;

void audio_receiver_get_diag(audio_receiver_diag_t *out);

/** Receive-side diagnostics for the status API: what a dropout needs.
 *  Ages are in ms, UINT32_MAX = never. */
typedef struct {
  const char *stream; // "buffered", "realtime" or "none"
  bool data_connected;
  int ring_frames;
  uint32_t last_packet_age_ms;
  uint32_t last_byte_age_ms; // buffered: last recv() that returned data
  uint32_t bytes_received;   // buffered, off the socket; wraps
  uint32_t rx_bytes_per_s;
  const char *reader;      // idle, recv, slot_wait, debug_stall
  const char *decoder;     // idle, hold_anchor, ring_full, decoding
  uint32_t decoder_age_ms; // since the last frame went into the PCM ring
  int free_slots;          // -1 = no buffered stream
  int ready_packets;
  uint32_t late_frames;
  uint32_t stall_timeouts;
  uint32_t debug_stalls;
  uint32_t debug_stall_left_ms;
  // TCP receive side of the buffered data connection, sampled once a second.
  bool tcp_valid;
  uint32_t tcp_rcv_wnd;
  uint32_t tcp_ann_wnd;
  uint32_t tcp_ooseq_segs; // out-of-order segments waiting for a hole
  uint32_t tcp_ooseq_bytes;
  bool tcp_refused; // data lwIP could not hand to the socket yet
  uint32_t tcp_bytes_per_s;
  // Episodes: the PCM ring low or dry while playing.
  uint32_t episodes;
  uint32_t dry_episodes;
  bool episode_active;
  uint32_t last_episode_ms;
  uint32_t last_dry_ms;
} audio_rx_diag_t;

void audio_receiver_get_rx_diag(audio_rx_diag_t *out);

/** Test knob: the buffered reader stops reading the data socket for `ms`
 *  (capped at 30 s); 0 cancels.  Returns the time left in ms. */
uint32_t audio_receiver_debug_stall(int ms);

/**
 * Initialize audio receiver
 */
esp_err_t audio_receiver_init(void);

/**
 * Set audio format from ANNOUNCE SDP
 */
void audio_receiver_set_format(const audio_format_t *format);

/**
 * Set encryption parameters for RTP decryption
 */
void audio_receiver_set_encryption(const audio_encrypt_t *encrypt);

/**
 * Start receiving audio on specified port
 */
esp_err_t audio_receiver_start(uint16_t data_port, uint16_t control_port);

/**
 * Start the active stream type using the provided ports.
 */
esp_err_t audio_receiver_start_stream(uint16_t data_port, uint16_t control_port,
                                      uint16_t tcp_port);

/**
 * Stop receiving audio
 */
void audio_receiver_stop(void);

/**
 * Get audio statistics
 */
void audio_receiver_get_stats(audio_stats_t *stats);

/**
 * Read decoded PCM samples from buffer
 * @param buffer Output buffer for PCM samples (interleaved stereo, 16-bit)
 * @param samples Maximum number of samples to read (per channel)
 * @return Number of samples actually read
 */
size_t audio_receiver_read(int16_t *buffer, size_t samples);

/**
 * Like audio_receiver_read(), and reports whether the block is real media
 * (true) or scheduled silence (false) so the output can shape fades only
 * around actual audio.
 */
size_t audio_receiver_read_ex(int16_t *buffer, size_t max_frames, bool *media);

/**
 * Check if audio data is available
 */
bool audio_receiver_has_data(void);

/**
 * Flush audio buffer (full stop path — used by TEARDOWN and stop).
 */
void audio_receiver_flush(void);

/**
 * Flush audio buffer for a mid-stream seek (FLUSH / immediate FLUSHBUFFERED).
 * Identical to audio_receiver_flush() but also sets timing.post_flush so
 * that audio_timing_read plays frames immediately after the seek instead of
 * silencing them during the phone's pre-buffer window (which can be several
 * seconds with AirPlay 2 buffered streams).  Mirrors shairport-sync's
 * first_packet_timestamp==0 behaviour: post-flush frames play unconditionally
 * until the anchor reports on-time (early_us < TIMING_THRESHOLD_US).
 */
void audio_receiver_seek_flush(void);

/**
 * Immediate FLUSHBUFFERED with flushUntilSeq/flushUntilTS: the seek flush,
 * plus the sequence number where the new position starts, so the reader can
 * tell old backlog from new audio without waiting for the anchor.
 */
void audio_receiver_seek_flush_until(uint32_t until_seq, uint32_t until_ts);

/**
 * Diagnostic: what to do with new-position packets that arrive before the
 * anchor.  0 = drop them at the socket (b198d85), 1 = hold them.
 */
void audio_receiver_set_seek_hold_mode(int mode);
int audio_receiver_get_seek_hold_mode(void);

/**
 * A/B knob: cut the old track's last packet at the track boundary a
 * deferred FLUSHBUFFERED names (1, default) or queue it whole (0, the
 * behaviour until 2026-11-16).
 */
void audio_receiver_set_track_end_cut(int on);
int audio_receiver_get_track_end_cut(void);

/**
 * Diagnostic: audioBufferSize advertised in SETUP for buffered streams.  The
 * sender runs this many bytes ahead; more than we can hold ends up queued
 * in the sender's socket, where a seek has to wait for it to drain.
 */
void audio_receiver_set_advertised_buffer_bytes(uint32_t bytes);
uint32_t audio_receiver_get_advertised_buffer_bytes(void);

/**
 * The RTSP layer could not hand a reply to the sender: its receive window
 * stayed shut past the socket's send timeout.  A sender that will not read
 * our reply is not about to send SETRATEANCHORTIME either, so the decoder
 * uses this to stop waiting for an anchor sooner than the blind deadline.
 */
/**
 * The sender paused (SETRATEANCHORTIME rate=0) or is playing again.  While
 * it is paused, packets held for an anchor after a flush stay held: the
 * no-anchor fallback would play them into the pause.
 */
void audio_receiver_set_sender_paused(bool paused);
void audio_receiver_note_sender_unresponsive(void);
int64_t audio_receiver_sender_unresponsive_since(void);
void audio_receiver_note_sender_responsive(void);

/**
 * Deferred FLUSHBUFFERED (flushFromSeq/flushUntilSeq present): the packets
 * with sequence numbers in [from_seq, until_seq) must not be played.
 * Everything else, before and after, plays on the current anchor.
 *
 * Applied by sequence number, as shairport-sync does: the reader drops the
 * range at the socket and the decoder drops any of it already queued.  The
 * sender typically names packets it has not sent yet (the next track it had
 * prepared, invalidated by a pause) and re-sends that audio later under new
 * sequence numbers with the same timestamps, so any timestamp-based skip
 * would throw the re-sent audio away too.  An immediate flush cancels all
 * pending ranges.
 */
void audio_receiver_set_deferred_flush(uint32_t from_seq, uint32_t from_ts,
                                       uint32_t until_seq, uint32_t until_ts);

/**
 * Diagnostic: log where playback, the PCM ring and the compressed queue stand
 * when a deferred FLUSHBUFFERED arrives, and trace what the sender sends
 * after it.  No behaviour change.
 */
void audio_receiver_trace_deferred_flush(uint32_t from_seq, uint32_t from_ts,
                                         uint32_t until_seq, uint32_t until_ts);

/**
 * Pause playback while preserving the timing anchor.
 * Flushes the audio buffer and resets playback-start state, but does NOT
 * call audio_timing_reset() so the anchor remains valid.  The pause start
 * time is recorded so that audio_receiver_set_playing(true) can compensate
 * for the pause duration on resume.
 */
void audio_receiver_pause(void);

/**
 * Set the stream playout latency in samples, added to every frame's
 * anchor-scheduled play time.  Realtime streams (type 96): latencyMin from
 * SETUP (default 11025 = 250 ms).  Buffered streams (type 103): 0.
 */
void audio_receiver_set_playout_latency_samples(uint32_t latency_samples);

/**
 * Set advertised/target output latency in microseconds.
 */
void audio_receiver_set_output_latency_us(uint32_t latency_us);

/**
 * Get current output latency in microseconds (buffer latency only).
 */
uint32_t audio_receiver_get_output_latency_us(void);

/**
 * Get hardware output latency in microseconds (I2S DMA pipeline delay).
 */
uint32_t audio_receiver_get_hardware_latency_us(void);

/**
 * Get total latency in microseconds (jitter-buffer target depth + hardware
 * DMA delay + fixed pipeline constant).
 *
 * DIAGNOSTIC ONLY — do NOT report this in outputLatencyMicros.  The RTSP
 * layer intentionally advertises 0; see audio_timing_get_advertised_latency()
 * in audio_timing.h for why advertising a non-zero value double-compensates
 * and makes this device play ahead of other speakers.
 */
uint32_t audio_receiver_get_advertised_latency_us(void);

/**
 * Provide anchor timing information from SETRATEANCHORTIME.
 * @param clock_id PTP clock ID (networkTimeTimelineID)
 * @param network_time_ns Anchor time in nanoseconds (PTP timeline)
 * @param rtp_time RTP timestamp for the anchor
 */
void audio_receiver_set_anchor_time(uint64_t clock_id, uint64_t network_time_ns,
                                    uint32_t rtp_time);

/**
 * Enable or pause playout scheduling.
 */
void audio_receiver_set_playing(bool playing);

/**
 * Check if playback is currently active (not paused).
 */
bool audio_receiver_is_playing(void);

/**
 * Reset timing anchor (call when PTP clock changes, e.g., SETPEERS)
 */
void audio_receiver_reset_timing(void);

/**
 * Set the client's control address for NACK retransmission requests.
 * @param client_ip Client IP in network byte order
 * @param client_control_port Client's control port (host byte order)
 */
void audio_receiver_set_client_control(uint32_t client_ip,
                                       uint16_t client_control_port);

/**
 * Stream types for AirPlay 2
 */
typedef enum {
  AUDIO_STREAM_NONE = 0,
  AUDIO_STREAM_REALTIME = 96, // UDP, ALAC
  AUDIO_STREAM_BUFFERED = 103 // TCP, AAC-ELD
} audio_stream_type_t;

/**
 * Start buffered audio receiver (type=103) on TCP port
 * @param tcp_port Port to listen on for TCP connections
 * @return ESP_OK on success
 */
esp_err_t audio_receiver_start_buffered(uint16_t tcp_port);

/**
 * Get the active stream port (data or buffered).
 */
uint16_t audio_receiver_get_stream_port(void);

/**
 * Get the TCP port for buffered audio (after start_buffered)
 */
uint16_t audio_receiver_get_buffered_port(void);

/**
 * Stop only the buffered receiver but keep playing buffered data
 * Used when TEARDOWN with streams array is received (sender done sending)
 */
void audio_receiver_stop_buffered_only(void);

/**
 * Set the stream type (realtime vs buffered)
 */
void audio_receiver_set_stream_type(audio_stream_type_t type);
