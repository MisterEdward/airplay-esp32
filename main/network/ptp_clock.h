#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

/**
 * Simple PTP (IEEE 1588) slave for AirPlay time synchronization.
 * Listens for SYNC/FOLLOW_UP messages and tracks offset to PTP master.
 */

/**
 * Initialize and start PTP clock synchronization.
 * Creates a task that listens for PTP multicast messages.
 */
esp_err_t ptp_clock_init(void);

/**
 * Stop PTP clock and free resources.
 */
void ptp_clock_stop(void);

// Test knob: drop every PTP message for this long, as when multicast is lost.
void ptp_clock_debug_mute(uint32_t ms);

// Nonblocking request. Only the PTP task touches multicast sockets.
void ptp_clock_request_rejoin(void);

/**
 * Clear PTP clock synchronization state.
 * Resets offset and lock status without stopping the clock.
 * Called during TEARDOWN to allow re-sync on new session.
 */
void ptp_clock_clear(void);

/**
 * Check if PTP is locked to a master clock.
 * @return true if synchronized with acceptable accuracy
 */
bool ptp_clock_is_locked(void);

/**
 * Get current PTP time in nanoseconds.
 * Returns local time adjusted by PTP offset.
 * @return PTP time in nanoseconds since epoch
 */
uint64_t ptp_clock_get_time_ns(void);

/**
 * Get current offset from local clock to PTP time in nanoseconds.
 * PTP_time = local_time + offset
 */
int64_t ptp_clock_get_offset_ns(void);

/**
 * Offset to use for an anchor whose timeline is timeline_id.  Equal to
 * ptp_clock_get_offset_ns() unless the tracked source has since switched to
 * another grandmaster: then the old timescale is reached through the
 * relation measured at the switch, so playback continues instead of waiting
 * for an anchor the sender may never send.
 */
int64_t ptp_clock_get_offset_for_ns(uint64_t timeline_id);

/**
 * Notify the PTP clock that playback is resuming after a pause.
 *
 * If the pause lasted longer than PTP_LONG_PAUSE_THRESHOLD_MS, this
 * resets the asymmetric smoothing filter so the next received PTP sample is
 * accepted unconditionally — mirroring the nqptp "B" (begin) signal behaviour
 * described in nqptp-shm-structures.h.
 *
 * Without this, after a pause long enough for the local crystal to drift,
 * the 1/256-negative-jitter damping would take several minutes to re-converge,
 * causing audible multi-room sync loss on resume.
 *
 * @param pause_duration_ms  Wall-clock length of the pause in milliseconds.
 */
void ptp_clock_notify_resume(uint32_t pause_duration_ms);

// Only a continuing buffered render may opt into holdover. It never counts
// as lock for an anchor, a restart or any other PTP user.
typedef enum {
  PTP_UNAVAILABLE,
  PTP_HOLDOVER,    // last locked offset: grandmaster just left, or silent
  PTP_PROVISIONAL, // a few consistent samples of the new one, before lock
  PTP_LOCKED,
} ptp_playout_t;
ptp_playout_t ptp_clock_playout(uint64_t timeline_id, bool continuing,
                                int64_t *offset_ns);
// For an armed buffered start that has not played yet: with fast start on,
// holdover and the provisional offset count too; otherwise only the lock.
ptp_playout_t ptp_clock_start_playout(uint64_t timeline_id, int64_t *offset_ns);
void ptp_clock_set_holdover(bool enabled);
bool ptp_clock_get_holdover(void);
// Volatile, on at boot: let an armed buffered start use holdover or a
// provisional offset (3 samples within 10 ms) instead of waiting for the full
// lock.
void ptp_clock_set_fast_start(bool enabled);
bool ptp_clock_get_fast_start(void);

/**
 * Follow a larger offset at once until the filter settles. Default on.
 */
void ptp_clock_set_settle(bool enabled);
bool ptp_clock_get_settle(void);

/**
 * Get synchronization statistics.
 */
typedef struct {
  uint32_t sync_count;         // Number of SYNC messages received
  uint32_t followup_count;     // Number of FOLLOW_UP messages received
  int64_t last_offset_ns;      // Last RAW measured offset (pre-smoothing)
  int64_t filtered_offset_ns;  // Filtered/averaged offset (what timing uses)
  uint32_t lock_time_ms;       // Time since lock achieved (0 if not locked)
  uint32_t outlier_count;      // Samples rejected as outliers since start
  uint32_t step_count;         // Master timescale steps followed
  uint32_t rejoin_count;       // Multicast re-joins after a PTP silence
  uint32_t last_sample_age_ms; // Offset sample incl. outliers
  uint32_t last_jump_age_ms;   // Applied offset step >= 5 ms
  uint32_t last_sync_age_ms;   // Since the last SYNC; UINT32_MAX = none yet
} ptp_stats_t;

void ptp_clock_get_stats(ptp_stats_t *stats);

#define PTP_TRACE_SAMPLES 160 // 20 s of Sync at 8 Hz
typedef struct {
  int64_t start_us; // esp_timer time of the first sample
  int64_t base_ns;  // its raw offset; the values below are relative to it
  uint32_t count;
  struct {
    int32_t ms, raw_us, filtered_us;
  } at[PTP_TRACE_SAMPLES];
} ptp_trace_t;
// Diagnostic only and read without a lock: a reset can overwrite it. NULL
// without PSRAM.
const ptp_trace_t *ptp_clock_trace(void);

/**
 * Restrict the PTP clock to a single master identified by its 8-byte
 * clockIdentity (the value carried in the AirPlay 2 0xD7 anchor packet at
 * offset +20, and in the PTP common-header sourcePortIdentity field at
 * bytes 20-27).
 *
 * Pass 0 to clear the filter (accept any master — the default at startup).
 *
 * When the expected clock_id changes, the filter resets samples and lock
 * state so a stale offset to a previous (possibly wrong) master is not
 * carried over.  On a network with multiple PTP-speaking Apple devices
 * (HomePods, AppleTVs, other receivers), this is what prevents us from
 * locking to the wrong master and computing nonsense early/late deltas.
 */
void ptp_clock_set_master_clock_id(uint64_t clock_id);

/**
 * Read the current expected master clock_id (0 if none / filter cleared).
 */
uint64_t ptp_clock_get_master_clock_id(void);

/**
 * True when the filter is locked AND every sample in it came from
 * `clock_id`.  This is the question the timing engine asks when an anchor
 * arrives: "may I schedule this anchor on the PTP timeline right now?"
 */
bool ptp_clock_is_locked_to(uint64_t clock_id);

/**
 * Clock identity that produced the samples currently in the filter (0 if
 * none yet).  Learned from the first SYNC seen after a clear, before the
 * AirPlay anchor names the expected master.
 */
uint64_t ptp_clock_get_tracked_clock_id(void);
