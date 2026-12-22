#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "ptp_clock.h"
#include "spiram_task.h"

static const char *TAG = "ptp_clock";

// PTP multicast addresses and ports
#define PTP_MULTICAST_ADDR "224.0.1.129"
#define PTP_EVENT_PORT     319
#define PTP_GENERAL_PORT   320

// PTP message types
#define PTP_MSG_SYNC       0x0
#define PTP_MSG_DELAY_REQ  0x1
#define PTP_MSG_FOLLOW_UP  0x8
#define PTP_MSG_DELAY_RESP 0x9
#define PTP_MSG_ANNOUNCE   0xB

// PTP header size and timestamp offset
#define PTP_HEADER_SIZE      34
#define PTP_TIMESTAMP_OFFSET 34
#define PTP_TIMESTAMP_SIZE   10

// Synchronization parameters
//
// WiFi-side timestamping jitter on ESP32 is ~20–30 ms in practice, so a tight
// 40 ms lock threshold can take 10+ seconds to satisfy.  Loosen the lock
// criteria to converge in <1 s while still rejecting genuine outliers via
// the median filter:
//   • LOCK_THRESHOLD_NS:    50 ms  — accept normal WiFi jitter
//   • OUTLIER_THRESHOLD_NS: 75 ms  — keep the threshold strictly larger than
//                                   LOCK_THRESHOLD_NS so a borderline sample
//                                   isn't both kept and counted against lock
//   • MIN_SAMPLES_FOR_LOCK: 4      — ~500 ms at 8 Hz SYNC rate
//   • LOCK_STABLE_TIME_MS:  250    — confirm stability without long wait
#define LOCK_THRESHOLD_NS    50000000LL // 50ms - tolerant of WiFi jitter
#define MIN_SAMPLES_FOR_LOCK 4
#define LOCK_STABLE_TIME_MS  250 // 250ms of stable readings to declare lock
#define LOCK_TIMEOUT_MS      5000
#define OUTLIER_THRESHOLD_NS 50000000LL // 50ms - reject samples beyond this
// Master timescale step.  After a long pause the iPhone tore down the stream
// and, by the time it resumed, its PTP timescale had jumped by 11.37 s.
// Every Sync from then on was 11.37 s from our estimate, so every one was
// rejected as an outlier (outliers 108 -> 487, ptp_gap=-11371810 us) and the
// filter stayed on the old offset: each anchor looked 11.4 s in the past,
// ~14 s of audio was dropped as late and playback stuttered, while the Mac
// in the same group followed the jump.  Jitter never looks like that: a
// run this long, this consistent and at least a second away is the master's
// clock having moved, so follow it.  Delay spikes on a congested link are
// hundreds of milliseconds and do not agree to 30 ms for 1.5 s.
#define STEP_MIN_NS      1000000000LL // only steps of 1 s or more
#define STEP_AGREE_NS    30000000LL   // run members within 30 ms of the first
#define STEP_MIN_SAMPLES 12           // ~1.5 s of Sync at 8 Hz
#define STEP_MIN_MS      1500
// A smaller step back, 50 ms to 1 s, looks like a queue: every Sync is late
// by as much. No rejected sample ever ends that, so the filter stayed where
// it was for good. A queue varies, though, and none stays the same for a
// minute. No such step is on record, so be slow. Follow only if over
// FALL_MIN_MS nothing came near our estimate and at least half the samples lie
// within STEP_AGREE_NS of the earliest. Late ones (15 to 25 % on a good link)
// must not start the count again.
#define FALL_MIN_MS      60000
#define FALL_MIN_SAMPLES 240 // half of what 8 Hz gives
// Asymmetric filter parameters (modeled after nqptp):
// Network delays only ADD positive bias to the measured offset, so
//   offset_measured = true_offset - one_way_delay
// The LARGEST measured offsets correspond to the SHORTEST delays and are
// therefore the most accurate.  We accept positive jitter (= shorter delay)
// quickly and dampen negative jitter (= longer delay) heavily.  This causes
// the filter to converge to the minimum-delay offset, matching the behaviour
// of nqptp used by shairport-sync and ensuring tight multi-room sync.
#define SMOOTH_POS_STARTUP_DIV 1   // accept positive jitter fully at start
#define SMOOTH_POS_STEADY_DIV  16  // later, apply 1/16 of positive jitter
#define SMOOTH_NEG_DIV         256 // always apply only 1/256 of negative jitter
#define SMOOTH_NEG_CLAMP_NS    (-2500000LL) // clamp negative jitter at -2.5ms
#define STARTUP_DURATION_MS 1000 // first second: aggressive positive tracking
// Delay only ever makes an offset smaller, so a larger one is always nearer
// the truth. Measured 2026-12-22: 15 to 25 % of Syncs arrive 5 to 98 ms late.
// When the first one did, the good ones that followed were over 50 ms away
// and all rejected; after the first second they counted for 1/16. A start
// could then play tens of ms off and creep back for 9 s.
// So track upwards in full until SETTLE_QUIET samples in a row no longer
// raise the filter. A larger rise, or any rise over LIFT_MIN_NS later on,
// needs two samples that agree. seek_mode?settle=0 restores the old filter.
#define SETTLE_QUIET    8
#define SETTLE_RISE_NS  1000000LL
#define LIFT_MIN_NS     5000000LL
#define LIFT_AGREE_NS   5000000LL
#define LIFT_EXPIRES_MS 2000
static bool settle_enabled = true;

// Threshold above which we reset the PTP smoothing filter on resume.
// E.g. at 50 ppm crystal accuracy, 30 s of pause accumulates ~1.5 ms of drift —
// large enough to be audible in multi-room but well within the 50 ms outlier
// window.  Below this threshold the drift is negligible (<0.25 ms at 5 s).
#define PTP_LONG_PAUSE_THRESHOLD_MS 30000

// The last accepted sample must be recent before the handover, and its
// local projection must expire even if the new GM never sends a Sync.
#define HOLDOVER_FRESH_MS 375
#define HOLDOVER_LIMIT_MS 1250
// Playback that is running when Sync stops for LOCK_TIMEOUT_MS goes on with
// the last offset this long after the last sample. The crystals drift about
// 1.2 ms apart in 30 s at 40 ppm. Muting instead lost 4.2 s with a full ring
// (sid 44, Dec 2026). Starts still wait for the clock.
#define COAST_LIMIT_MS 30000
// A start may use the new grandmaster before the full lock once the last
// this many accepted samples agree within this spread, the filter has come
// to them and the last one is recent. Only the latest ones count: the first
// sample after a reset is often tens of ms off (ptp_jump right after).
// The full lock then corrects the cursor (continue, crossfade or
// re-acquire), as after a holdover.
#define PROVISIONAL_SAMPLES   3
#define PROVISIONAL_SPREAD_NS 10000000LL
#define PROVISIONAL_AGE_MS    500
// On: group starts heard together with the MacBook (18 Dec 2026).
static bool fast_start_enabled = true;
// On by default; seek_mode?holdover=0 restores the plain silent hold.
static bool holdover_enabled = true;
static portMUX_TYPE playout_mux = portMUX_INITIALIZER_UNLOCKED;

// PTP state
static struct {
  bool running;
  bool rejoin_requested;
  TaskHandle_t task_handle;
  spiram_task_mem_t task_mem;
  int event_socket;
  int general_socket;

  // Synchronization state
  bool locked;
  uint32_t lock_start_ms;
  uint32_t lock_candidate_start_ms;
  uint32_t last_sync_ms;
  uint32_t last_jump_ms;
  int64_t filtered_offset_ns; // PTP_time = local_time + offset
  uint32_t sample_count;

  // Asymmetric smoothing state (replaces median ring buffer)
  int64_t previous_offset;
  // Most recent RAW (unsmoothed) offset sample.  The smoothing filter is
  // deliberately asymmetric (see SMOOTH_* below), so filtered_offset_ns can
  // sit a long way from the truth without any existing log revealing it —
  // every timing figure the firmware prints is derived from the filtered
  // value, so an error in it is invisible to those figures.  Keeping the raw
  // sample lets callers compare the two and detect filter divergence.
  int64_t raw_offset_ns;
  uint32_t previous_offset_time_ms; // 0 = no previous sample yet
  uint32_t mastership_start_ms;     // when continuous tracking began
  uint32_t quiet_run;               // samples since the filter last rose
  bool settled;
  int64_t lift_candidate_ns;
  uint32_t lift_ms; // when it was seen, 0 = none

  // Two-step sync tracking
  uint16_t last_sync_seq;
  int64_t last_sync_local_ns;
  bool awaiting_followup;

  // Statistics
  uint32_t sync_count;
  uint32_t followup_count;
  uint32_t announce_count;
  uint32_t rejected_master_count; // SYNC/FOLLOW_UP from a non-matching master
  uint32_t outlier_count;         // samples rejected by 50ms threshold
  uint32_t step_count;            // master timescale steps followed
  uint32_t rejoin_count;          // multicast re-joins after a PTP silence
  uint32_t last_rx_ms;            // any PTP message, either port
  uint32_t last_rejoin_ms;

  // Timescale step detection: a run of outliers that agree with each other.
  int64_t step_candidate_ns; // first offset of the current run
  int64_t step_best_ns;      // largest offset in the run (shortest delay)
  uint32_t step_run;         // consecutive agreeing outliers
  uint32_t step_start_ms;
  // The same for a step back of less than STEP_MIN_NS.
  int64_t fall_best_ns;
  uint32_t fall_near; // samples close to fall_best_ns
  uint32_t fall_seen; // all samples since fall_start_ms
  uint32_t fall_start_ms;

  // Master clock filter (0 = accept any master)
  uint64_t expected_clock_id;
  // Clock that produced the samples currently in the filter.  Learned from
  // the first SYNC after a clear so that every sample in the filter comes
  // from ONE clock even before AirPlay tells us which master to expect.
  // When the anchor then names that same clock, the lock is kept instead of
  // thrown away.
  uint64_t tracked_clock_id;
  uint32_t last_lock_log_ms;

  // Grandmaster each PTP talker announces (Announce grandmasterIdentity).
  // In a group, only one device may be sending us Sync while the timeline
  // the anchor names is another device's clock that it relays: measured,
  // after the iPhone's AirPlay session was reset the group elected a new
  // grandmaster, the phone kept sending Sync but now carried the new
  // master's time, and the anchor named the new master.  We waited for Sync
  // from a clock that never sends us any and played unsynced (domain=local).
  struct {
    uint64_t source;
    uint64_t grandmaster;
    uint32_t seen_ms;
  } announced[4];

  // Timescales the tracked source has left behind (grandmaster changes) and
  // how far each sits from the current one: offset(gm) - offset(current).
  // An anchor that still names an old grandmaster keeps playing through it.
  // Measured 2026-12-18: the MacBook left an iPhone group, the phone became
  // grandmaster and sent no new anchor (RTSP or MDC alike); the speaker
  // re-locked in 0.8 s but its anchor sat 46176 s away in the MacBook's
  // timescale, so playback stopped until the MacBook rejoined (23-32 s).
  struct {
    uint64_t gm;
    int64_t rel_ns;
  } left[4];
  bool relate_pending;
  uint64_t relate_from_gm;
  uint64_t relate_to_gm;
  int64_t relate_from_offset_ns;
  uint32_t holdover_sample_ms;
  uint32_t coast_sample_ms; // last Sync before the lock timed out, 0 = none
  uint32_t prov_samples;    // accepted samples since the filter was reset
  int64_t prov_window[PROVISIONAL_SAMPLES]; // the latest ones, circular
} ptp = {0};

// The first samples after a reset, to see what a start was locked on.
static ptp_trace_t *s_trace; // PSRAM, written by the PTP task only

static void trace_sample(int64_t raw, int64_t filtered) {
  ptp_trace_t *t = s_trace;
  if (!t)
    return;
  uint32_t n = ptp.sample_count - 1;
  if (n >= PTP_TRACE_SAMPLES)
    return;
  const int64_t now_us = esp_timer_get_time();
  if (n == 0) {
    t->start_us = now_us;
    t->base_ns = raw;
  }
  t->at[n].ms = (int32_t)((now_us - t->start_us) / 1000);
  t->at[n].raw_us = (int32_t)((raw - t->base_ns) / 1000);
  t->at[n].filtered_us = (int32_t)((filtered - t->base_ns) / 1000);
  __atomic_store_n(&t->count, n + 1, __ATOMIC_RELEASE);
}

const ptp_trace_t *ptp_clock_trace(void) {
  return s_trace;
}

static uint64_t parse_ptp_clock_id(const uint8_t *data);

// Grandmaster announced by a source, 0 if unknown.
static uint64_t announced_gm(uint64_t source) {
  for (int i = 0; i < 4; i++) {
    if (ptp.announced[i].source == source) {
      return ptp.announced[i].grandmaster;
    }
  }
  return 0;
}

// A source that announces this grandmaster, 0 if none.
static uint64_t source_relaying(uint64_t grandmaster) {
  for (int i = 0; i < 4; i++) {
    if (ptp.announced[i].source &&
        ptp.announced[i].grandmaster == grandmaster) {
      return ptp.announced[i].source;
    }
  }
  return 0;
}

static void forget_left_timescales(void) {
  memset(ptp.left, 0, sizeof(ptp.left));
  ptp.relate_pending = false;
}

// First lock after a grandmaster change: express every timescale left
// behind relative to the new one.
static int64_t relate_timescales(void) {
  ptp.relate_pending = false;
  const int64_t delta = ptp.relate_from_offset_ns - ptp.filtered_offset_ns;
  int free_slot = -1;
  for (int i = 0; i < 4; i++) {
    if (ptp.left[i].gm == 0) {
      free_slot = free_slot < 0 ? i : free_slot;
      continue;
    }
    if (ptp.left[i].gm == ptp.relate_to_gm ||
        ptp.left[i].gm == ptp.relate_from_gm) {
      ptp.left[i].gm = 0; // native again, or re-added below
      free_slot = free_slot < 0 ? i : free_slot;
      continue;
    }
    ptp.left[i].rel_ns += delta;
  }
  if (free_slot < 0) {
    free_slot = 0; // keep the newest relations
  }
  ptp.left[free_slot].gm = ptp.relate_from_gm;
  ptp.left[free_slot].rel_ns = delta;
  return delta;
}

static void reset_filter(void) {
  ptp.locked = false;
  ptp.lock_start_ms = 0;
  ptp.lock_candidate_start_ms = 0;
  ptp.filtered_offset_ns = 0;
  ptp.sample_count = 0;
  ptp.previous_offset = 0;
  ptp.previous_offset_time_ms = 0;
  ptp.awaiting_followup = false;
  ptp.step_run = 0;
  ptp.fall_seen = 0;
  ptp.coast_sample_ms = 0;
  ptp.last_jump_ms = 0;
  ptp.prov_samples = 0;
  ptp.lift_ms = 0;
}

static void note_announce(const uint8_t *data, size_t len) {
  // Announce body: originTimestamp(10) currentUtcOffset(2) reserved(1)
  // priority1(1) clockQuality(4) priority2(1) grandmasterIdentity(8) ...
  if (len < PTP_HEADER_SIZE + 27) {
    return;
  }
  uint64_t source = parse_ptp_clock_id(data);
  uint64_t gm = 0;
  for (int i = 0; i < 8; i++) {
    gm = (gm << 8) | data[PTP_HEADER_SIZE + 19 + i];
  }
  uint32_t now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
  int slot = -1;
  int oldest = 0;
  for (int i = 0; i < 4; i++) {
    if (ptp.announced[i].source == source) {
      slot = i;
      break;
    }
    if (ptp.announced[i].seen_ms < ptp.announced[oldest].seen_ms) {
      oldest = i;
    }
  }
  if (slot < 0) {
    slot = oldest;
    ptp.announced[slot].source = source;
    ptp.announced[slot].grandmaster = 0;
  }
  uint64_t previous = ptp.announced[slot].grandmaster;
  ptp.announced[slot].grandmaster = gm;
  ptp.announced[slot].seen_ms = now_ms;
  if (previous == gm) {
    return;
  }
  ESP_LOGI(TAG,
           "PTP source %016llx announces grandmaster %016llx (was %016llx)",
           (unsigned long long)source, (unsigned long long)gm,
           (unsigned long long)previous);
  // The source we take samples from now relays a different timescale.
  // Start the filter afresh rather than wait for the step detector.
  if (previous != 0 && source == ptp.tracked_clock_id) {
    ESP_LOGW(TAG, "Tracked source changed grandmaster: re-locking");
    // Remember where the old timescale was, to relate it to the new one at
    // the next lock (a filter that never locked has nothing trustworthy to
    // keep). A lock that expired in silence still does: it drifts 40 us per
    // second, while an anchor left unrelated is off by the whole difference
    // between the two clocks, seconds or days.
    portENTER_CRITICAL(&playout_mux);
    ptp.relate_pending = ptp.locked || ptp.coast_sample_ms != 0;
    const uint32_t accepted = ptp.previous_offset_time_ms;
    ptp.holdover_sample_ms = holdover_enabled && gm && accepted &&
                                     now_ms - accepted <= HOLDOVER_FRESH_MS
                                 ? accepted
                                 : 0;
    ptp.relate_from_gm = previous;
    ptp.relate_to_gm = gm;
    ptp.relate_from_offset_ns = ptp.filtered_offset_ns;
    reset_filter();
    portEXIT_CRITICAL(&playout_mux);
  }
}

// Parse 8-byte clockIdentity (big-endian) from PTP sourcePortIdentity
// (header bytes 20-27).
static uint64_t parse_ptp_clock_id(const uint8_t *data) {
  uint64_t id = 0;
  for (int i = 0; i < 8; i++) {
    id = (id << 8) | data[20 + i];
  }
  return id;
}

// Parse 48-bit seconds + 32-bit nanoseconds from PTP timestamp
static uint64_t parse_ptp_timestamp_ns(const uint8_t *data) {
  // Seconds: 6 bytes big-endian
  uint64_t seconds = 0;
  for (int i = 0; i < 6; i++) {
    seconds = (seconds << 8) | data[i];
  }

  // Nanoseconds: 4 bytes big-endian
  uint32_t nanos = ((uint32_t)data[6] << 24) | ((uint32_t)data[7] << 16) |
                   ((uint32_t)data[8] << 8) | (uint32_t)data[9];

  return seconds * 1000000000ULL + nanos;
}

// Get local time in nanoseconds (from esp_timer)
static inline int64_t get_local_time_ns(void) {
  return (int64_t)esp_timer_get_time() * 1000LL;
}

// Report applied steps only. A raw late Wi-Fi packet is not a clock jump.
static void log_jump(int64_t next, uint32_t now_ms) {
  int64_t delta = next - ptp.filtered_offset_ns;
  if (ptp.filtered_offset_ns && (delta >= 5000000 || delta <= -5000000)) {
    ptp.last_jump_ms = now_ms;
    ESP_LOGW(TAG, "ptp_jump: delta_us=%+lld steps=%lu",
             (long long)(delta / 1000), (unsigned long)ptp.step_count);
  }
}

// Two samples that agree on a much larger offset replace the estimate.
static bool lift_agrees(int64_t offset_ns, uint32_t now_ms, int64_t *lifted) {
  const int64_t seen = ptp.lift_candidate_ns;
  const bool fresh = ptp.lift_ms && now_ms - ptp.lift_ms <= LIFT_EXPIRES_MS;
  const int64_t apart = offset_ns - seen;
  if (fresh && apart <= LIFT_AGREE_NS && apart >= -LIFT_AGREE_NS) {
    *lifted = apart < 0 ? offset_ns : seen;
    ptp.lift_ms = 0;
    return true;
  }
  ptp.lift_candidate_ns = offset_ns;
  ptp.lift_ms = now_ms;
  return false;
}

// The master's timescale moved: take the new offset over whole.
static void follow_step(int64_t offset_ns, uint32_t now_ms) {
  ptp.step_count++;
  log_jump(offset_ns, now_ms);
  portENTER_CRITICAL(&playout_mux);
  ptp.filtered_offset_ns = offset_ns;
  portEXIT_CRITICAL(&playout_mux);
  ptp.previous_offset = offset_ns;
  ptp.previous_offset_time_ms = now_ms;
  // Aggressive positive tracking again, as after a fresh start.
  ptp.mastership_start_ms = now_ms;
  ptp.step_run = 0;
  ptp.fall_seen = 0;
}

// One more sample 50 ms to 1 s below the estimate, with none near it since
// the first. Is it the master rather than a queue?
static bool fell_back(int64_t offset_ns, uint32_t now_ms) {
  if (ptp.fall_seen == 0 || offset_ns - ptp.fall_best_ns > STEP_AGREE_NS) {
    ptp.fall_best_ns = offset_ns;
    ptp.fall_near = 1;
    ptp.fall_seen = 1;
    ptp.fall_start_ms = now_ms;
    return false;
  }
  ptp.fall_seen++;
  if (offset_ns > ptp.fall_best_ns) {
    ptp.fall_best_ns = offset_ns;
  }
  if (ptp.fall_best_ns - offset_ns <= STEP_AGREE_NS) {
    ptp.fall_near++;
  }
  return now_ms - ptp.fall_start_ms >= FALL_MIN_MS &&
         ptp.fall_near >= FALL_MIN_SAMPLES &&
         ptp.fall_near * 2U >= ptp.fall_seen;
}

// Update offset with new sample using asymmetric smoothing (nqptp-style).
//
// The key insight from nqptp: since we are a passive PTP listener (no
// DELAY_REQ/DELAY_RESP), every measured offset contains a one-way network
// delay bias:  offset_measured = true_offset - delay.
// LARGER offsets come from SHORTER delays and are MORE accurate.
//
// By accepting positive jitter (larger offset = shorter delay) quickly and
// dampening negative jitter (smaller offset = longer delay) slowly, the
// filter converges to the offset corresponding to the minimum network
// delay — the best available approximation of the true clock offset.
static void update_offset(int64_t new_offset_ns) {
  uint32_t now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
  portENTER_CRITICAL(&playout_mux);
  ptp.last_sync_ms = now_ms;
  portEXIT_CRITICAL(&playout_mux);
  ptp.sample_count++;
  // Record the raw sample before any smoothing or outlier rejection, so the
  // divergence between measured and filtered offset stays observable.
  ptp.raw_offset_ns = new_offset_ns;

  int64_t smoothed_offset;

  if (ptp.previous_offset_time_ms == 0) {
    // First sample (or after reset): accept unconditionally
    smoothed_offset = new_offset_ns;
    ptp.mastership_start_ms = now_ms;
    ptp.quiet_run = 0;
    ptp.settled = false;
    ptp.lift_ms = 0;
  } else {
    // Reject obvious outliers (more than 50ms from current estimate)
    int64_t diff = new_offset_ns - ptp.filtered_offset_ns;
    if (diff < 0) {
      diff = -diff;
    }
    bool lifted = false;
    if (settle_enabled && new_offset_ns > ptp.filtered_offset_ns &&
        diff > (ptp.settled ? LIFT_MIN_NS : OUTLIER_THRESHOLD_NS) &&
        diff < STEP_MIN_NS) {
      lifted = lift_agrees(new_offset_ns, now_ms, &smoothed_offset);
    }
    if (diff > OUTLIER_THRESHOLD_NS && !lifted) {
      ptp.outlier_count++;
      int64_t from_candidate = new_offset_ns - ptp.step_candidate_ns;
      if (from_candidate < 0) {
        from_candidate = -from_candidate;
      }
      if (diff < STEP_MIN_NS) {
        ptp.step_run = 0;
      } else if (ptp.step_run == 0 || from_candidate > STEP_AGREE_NS) {
        ptp.step_candidate_ns = new_offset_ns;
        ptp.step_best_ns = new_offset_ns;
        ptp.step_run = 1;
        ptp.step_start_ms = now_ms;
      } else {
        ptp.step_run++;
        if (new_offset_ns > ptp.step_best_ns) {
          ptp.step_best_ns = new_offset_ns;
        }
        if (ptp.step_run >= STEP_MIN_SAMPLES &&
            now_ms - ptp.step_start_ms >= STEP_MIN_MS) {
          follow_step(ptp.step_best_ns, now_ms);
        }
      }
      if (new_offset_ns < ptp.filtered_offset_ns && diff < STEP_MIN_NS &&
          fell_back(new_offset_ns, now_ms)) {
        follow_step(ptp.fall_best_ns, now_ms);
      }
      trace_sample(new_offset_ns, ptp.filtered_offset_ns);
      return;
    }
    ptp.step_run = 0;
    ptp.fall_seen = 0;

    int64_t jitter = new_offset_ns - ptp.previous_offset;
    uint32_t mastership_time_ms = now_ms - ptp.mastership_start_ms;

    const bool starting = settle_enabled
                              ? !ptp.settled
                              : mastership_time_ms < STARTUP_DURATION_MS;
    if (lifted || (settle_enabled && jitter > SETTLE_RISE_NS)) {
      ptp.quiet_run = 0;
    } else if (++ptp.quiet_run >= SETTLE_QUIET &&
               mastership_time_ms >= STARTUP_DURATION_MS) {
      ptp.settled = true;
    }
    if (settle_enabled && (lifted || (starting && jitter > LIFT_MIN_NS))) {
      // Not stable yet: count the lock time from here.
      ptp.lock_candidate_start_ms = 0;
    }

    if (lifted) {
      // smoothed_offset is set
    } else if (jitter >= 0) {
      // Positive jitter: offset increased → shorter network delay → more
      // accurate.  Accept quickly, especially during startup.
      if (starting) {
        smoothed_offset = ptp.previous_offset + jitter / SMOOTH_POS_STARTUP_DIV;
      } else {
        smoothed_offset = ptp.previous_offset + jitter / SMOOTH_POS_STEADY_DIV;
      }
    } else {
      // Negative jitter: offset decreased → longer network delay → less
      // reliable.  Clamp and apply only a tiny fraction.
      int64_t clamped_jitter = jitter;
      if (clamped_jitter < SMOOTH_NEG_CLAMP_NS) {
        clamped_jitter = SMOOTH_NEG_CLAMP_NS;
      }
      smoothed_offset = ptp.previous_offset + clamped_jitter / SMOOTH_NEG_DIV;
    }
  }

  portENTER_CRITICAL(&playout_mux);
  ptp.prov_window[ptp.prov_samples % PROVISIONAL_SAMPLES] = new_offset_ns;
  ptp.prov_samples++;
  portEXIT_CRITICAL(&playout_mux);
  ptp.previous_offset = smoothed_offset;
  ptp.previous_offset_time_ms = now_ms;
  log_jump(smoothed_offset, now_ms);
  portENTER_CRITICAL(&playout_mux);
  ptp.filtered_offset_ns = smoothed_offset;
  portEXIT_CRITICAL(&playout_mux);
  trace_sample(new_offset_ns, smoothed_offset);

  // Check lock status: once we have enough samples and the offset is stable,
  // declare lock.  Use the deviation between the raw sample and the smoothed
  // value as a stability indicator.
  if (ptp.sample_count >= MIN_SAMPLES_FOR_LOCK) {
    int64_t dev = new_offset_ns - smoothed_offset;
    if (dev < 0) {
      dev = -dev;
    }

    if (dev < LOCK_THRESHOLD_NS) {
      if (!ptp.locked) {
        if (ptp.lock_candidate_start_ms == 0) {
          ptp.lock_candidate_start_ms = now_ms;
        }
        if ((now_ms - ptp.lock_candidate_start_ms) >= LOCK_STABLE_TIME_MS) {
          // A render must never see the new offset and the old relations,
          // even while this task is blocked writing the LOCKED line.
          portENTER_CRITICAL(&playout_mux);
          const bool changed = ptp.relate_pending;
          const uint64_t from = ptp.relate_from_gm, to = ptp.relate_to_gm;
          const int64_t delta = changed ? relate_timescales() : 0;
          ptp.locked = true;
          ptp.coast_sample_ms = 0;
          ptp.lock_start_ms = now_ms;
          ptp.lock_candidate_start_ms = 0;
          portEXIT_CRITICAL(&playout_mux);
          ESP_LOGI(TAG,
                   "LOCKED: offset=%+lldns dev=%lldns samples=%lu "
                   "sync=%lu followup=%lu",
                   (long long)ptp.filtered_offset_ns, (long long)dev,
                   (unsigned long)ptp.sample_count,
                   (unsigned long)ptp.sync_count,
                   (unsigned long)ptp.followup_count);
          if (changed) {
            ESP_LOGW(
                TAG,
                "PTP timescale %016llx -> %016llx: anchors in the old one are "
                "shifted by %+lld ns",
                (unsigned long long)from, (unsigned long long)to,
                (long long)delta);
          }
        }
      }
    } else {
      ptp.lock_candidate_start_ms = 0;
    }
  }
}

// Process SYNC message (records receive time)
static void process_sync(const uint8_t *data, size_t len, uint16_t seq) {
  ptp.sync_count++;
  ptp.last_sync_seq = seq;
  ptp.last_sync_local_ns = get_local_time_ns();
  ptp.awaiting_followup = true;

  // Check if this is a one-step sync (timestamp in SYNC itself)
  // One-step: flags bit 9 (twoStepFlag) is 0
  uint16_t flags = ((uint16_t)data[6] << 8) | data[7];
  bool two_step = (flags & 0x0200) != 0;

  if (!two_step && len >= PTP_HEADER_SIZE + PTP_TIMESTAMP_SIZE) {
    // One-step sync - timestamp is in the SYNC message
    uint64_t ptp_time_ns = parse_ptp_timestamp_ns(data + PTP_TIMESTAMP_OFFSET);
    // Apply correctionField for one-step sync as well
    if (len >= 16) {
      int64_t correction_field =
          ((int64_t)data[8] << 56) | ((int64_t)data[9] << 48) |
          ((int64_t)data[10] << 40) | ((int64_t)data[11] << 32) |
          ((int64_t)data[12] << 24) | ((int64_t)data[13] << 16) |
          ((int64_t)data[14] << 8) | (int64_t)data[15];
      correction_field /= 65536; // convert from 2^-16 ns to ns
      ptp_time_ns = (uint64_t)((int64_t)ptp_time_ns + correction_field);
    }
    int64_t offset = (int64_t)ptp_time_ns - ptp.last_sync_local_ns;
    update_offset(offset);
    ptp.awaiting_followup = false;
  }
}

// Process FOLLOW_UP message (contains precise timestamp for preceding SYNC)
static void process_followup(const uint8_t *data, size_t len, uint16_t seq) {
  if (!ptp.awaiting_followup) {
    return;
  }

  // FOLLOW_UP should match the sequence of the last SYNC
  if (seq != ptp.last_sync_seq) {
    return;
  }

  ptp.followup_count++;
  ptp.awaiting_followup = false;

  if (len >= PTP_HEADER_SIZE + PTP_TIMESTAMP_SIZE) {
    uint64_t ptp_time_ns = parse_ptp_timestamp_ns(data + PTP_TIMESTAMP_OFFSET);

    // Apply correctionField (IEEE 1588 §11.4.4.2.1):
    // The correctionField accumulates residence time and path delay
    // corrections from PTP-aware network elements.  It is a signed
    // 64-bit value in units of 2^-16 nanoseconds.
    if (len >= 16) {
      int64_t correction_field =
          ((int64_t)data[8] << 56) | ((int64_t)data[9] << 48) |
          ((int64_t)data[10] << 40) | ((int64_t)data[11] << 32) |
          ((int64_t)data[12] << 24) | ((int64_t)data[13] << 16) |
          ((int64_t)data[14] << 8) | (int64_t)data[15];
      correction_field /= 65536; // convert from 2^-16 ns to ns
      ptp_time_ns = (uint64_t)((int64_t)ptp_time_ns + correction_field);
    }

    // offset = PTP_time - local_time_at_sync_receipt
    int64_t offset = (int64_t)ptp_time_ns - ptp.last_sync_local_ns;
    update_offset(offset);
  }
}

static uint32_t debug_mute_until_ms;

void ptp_clock_debug_mute(uint32_t ms) {
  const uint32_t now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
  __atomic_store_n(&debug_mute_until_ms, ms ? now_ms + ms : 0,
                   __ATOMIC_RELAXED);
}

static bool debug_muted(uint32_t now_ms) {
  const uint32_t until =
      __atomic_load_n(&debug_mute_until_ms, __ATOMIC_RELAXED);
  return until && (int32_t)(until - now_ms) > 0;
}

// Process received PTP message
static void process_ptp_message(const uint8_t *data, size_t len,
                                bool is_event_port) {
  if (len < PTP_HEADER_SIZE ||
      debug_muted(xTaskGetTickCount() * portTICK_PERIOD_MS)) {
    return;
  }

  uint8_t msg_type = data[0] & 0x0F;
  uint16_t seq = ((uint16_t)data[30] << 8) | data[31];

  // Keep every offset sample in ONE clock domain.  Before the AirPlay anchor
  // names the expected master, adopt the first source seen and reject the
  // others (a LAN with a HomePod and a Mac has several PTP talkers).  Once
  // the anchor names a master, only that one counts.
  if (msg_type == PTP_MSG_SYNC || msg_type == PTP_MSG_FOLLOW_UP) {
    uint64_t src_clock_id = parse_ptp_clock_id(data);
    uint64_t want =
        ptp.expected_clock_id ? ptp.expected_clock_id : ptp.tracked_clock_id;
    if (want != 0 && src_clock_id != want) {
      ptp.rejected_master_count++;
      return;
    }
    if (ptp.tracked_clock_id == 0) {
      ptp.tracked_clock_id = src_clock_id;
      ESP_LOGI(TAG, "Tracking PTP source %016llx",
               (unsigned long long)src_clock_id);
    }
  }

  switch (msg_type) {
  case PTP_MSG_SYNC:
    if (is_event_port) {
      process_sync(data, len, seq);
    }
    break;

  case PTP_MSG_FOLLOW_UP:
    if (!is_event_port) {
      process_followup(data, len, seq);
    }
    break;

  case PTP_MSG_ANNOUNCE:
    ptp.announce_count++;
    note_announce(data, len);
    break;

  default:
    break;
  }
}

// Create and bind multicast socket
static int create_ptp_socket(uint16_t port) {
  int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (sock < 0) {
    ESP_LOGE(TAG, "Failed to create socket: %d", errno);
    return -1;
  }

  // Allow address reuse
  int opt = 1;
  setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  // Bind to port
  struct sockaddr_in addr = {0};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(port);

  if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
    ESP_LOGE(TAG, "Failed to bind to port %d: %d", port, errno);
    close(sock);
    return -1;
  }

  // Join multicast group
  struct ip_mreq mreq = {0};
  mreq.imr_multiaddr.s_addr = inet_addr(PTP_MULTICAST_ADDR);
  mreq.imr_interface.s_addr = htonl(INADDR_ANY);

  if (setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) <
      0) {
    ESP_LOGE(TAG, "Failed to join multicast group: %d", errno);
    close(sock);
    return -1;
  }

  // Set receive timeout
  struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
  setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  return sock;
}

// Leave and re-join the PTP multicast group on one socket.  The join makes
// lwIP send a fresh IGMP membership report.
static void rejoin_group(int sock) {
  if (sock < 0) {
    return;
  }
  struct ip_mreq mreq = {0};
  mreq.imr_multiaddr.s_addr = inet_addr(PTP_MULTICAST_ADDR);
  mreq.imr_interface.s_addr = htonl(INADDR_ANY);
  setsockopt(sock, IPPROTO_IP, IP_DROP_MEMBERSHIP, &mreq, sizeof(mreq));
  if (setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mreq, sizeof(mreq)) <
      0) {
    ESP_LOGE(TAG, "Re-join of %s failed: %d", PTP_MULTICAST_ADDR, errno);
  }
}

// A session names a PTP clock but nothing arrives on either port: re-join
// the multicast group.  On 2026-09-27, after the WiFi link degraded for half
// an hour, the board received zero PTP messages in every later session
// until it was rebooted (sync_count 0, every anchor fell back to the local
// timeline after a 1.5 s wait): the group membership had been lost.
#define PTP_SILENCE_REJOIN_MS  5000
#define PTP_REJOIN_INTERVAL_MS 10000
void ptp_clock_request_rejoin(void) {
  __atomic_store_n(&ptp.rejoin_requested, true, __ATOMIC_RELEASE);
}

static bool rejoin_due(uint32_t now_ms, bool requested) {
  // Before the first strt there is no expected_clock_id yet. Retry only
  // on a positive play request and never disturb a newly healthy clock.
  if (!requested && !ptp.expected_clock_id)
    return false;
  if (ptp.last_rejoin_ms &&
      now_ms - ptp.last_rejoin_ms < PTP_REJOIN_INTERVAL_MS)
    return false;
  if (requested && (!ptp.last_sync_ms || now_ms - ptp.last_sync_ms >= 3000))
    return true;
  return ptp.expected_clock_id &&
         (!ptp.last_rx_ms || now_ms - ptp.last_rx_ms >= PTP_SILENCE_REJOIN_MS);
}

static void check_ptp_silence(void) {
  bool requested =
      __atomic_exchange_n(&ptp.rejoin_requested, false, __ATOMIC_ACQ_REL);
  if (!requested && ptp.expected_clock_id == 0) {
    return; // no session is waiting for PTP: silence is normal
  }
  uint32_t now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
  if (!ptp.running || !rejoin_due(now_ms, requested))
    return;
  ptp.last_rejoin_ms = now_ms;
  ptp.rejoin_count++;
  ESP_LOGW(TAG, "PTP rejoin #%lu (%s)", (unsigned long)ptp.rejoin_count,
           requested ? "playback waiting for clock" : "no multicast");
  rejoin_group(ptp.event_socket);
  rejoin_group(ptp.general_socket);
}

// PTP task - listens for messages on both ports
static void ptp_task(void *pvParameters) {
  uint8_t buffer[256];

  while (ptp.running) {
    fd_set read_fds;
    FD_ZERO(&read_fds);

    int max_fd = -1;
    if (ptp.event_socket >= 0) {
      FD_SET(ptp.event_socket, &read_fds);
      if (ptp.event_socket > max_fd) {
        max_fd = ptp.event_socket;
      }
    }
    if (ptp.general_socket >= 0) {
      FD_SET(ptp.general_socket, &read_fds);
      if (ptp.general_socket > max_fd) {
        max_fd = ptp.general_socket;
      }
    }

    if (max_fd < 0) {
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
    int ret = select(max_fd + 1, &read_fds, NULL, NULL, &tv);

    if (ret < 0) {
      if (!ptp.running) {
        break; // Sockets closed during shutdown
      }
      if (errno != EINTR) {
        ESP_LOGE(TAG, "select error: %d", errno);
      }
      continue;
    }

    check_ptp_silence();
    if (ret == 0) {
      // Timeout - check if we lost lock due to no messages
    } else {
      // Check event port (SYNC messages)
      if (ptp.event_socket >= 0 && FD_ISSET(ptp.event_socket, &read_fds)) {
        ssize_t len = recv(ptp.event_socket, buffer, sizeof(buffer), 0);
        if (len > 0) {
          ptp.last_rx_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
          process_ptp_message(buffer, (size_t)len, true);
        }
      }

      // Check general port (FOLLOW_UP messages)
      if (ptp.general_socket >= 0 && FD_ISSET(ptp.general_socket, &read_fds)) {
        ssize_t len = recv(ptp.general_socket, buffer, sizeof(buffer), 0);
        if (len > 0) {
          ptp.last_rx_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
          process_ptp_message(buffer, (size_t)len, false);
        }
      }
    }
  }

  // Cleanup
  if (ptp.event_socket >= 0) {
    close(ptp.event_socket);
    ptp.event_socket = -1;
  }
  if (ptp.general_socket >= 0) {
    close(ptp.general_socket);
    ptp.general_socket = -1;
  }

  ptp.task_handle = NULL;
  vTaskDelete(NULL);
}

esp_err_t ptp_clock_init(void) {
  if (ptp.running) {
    return ESP_ERR_INVALID_STATE;
  }

  memset(&ptp, 0, sizeof(ptp));
  ptp.event_socket = -1;
  ptp.general_socket = -1;

  // Create sockets
  ptp.event_socket = create_ptp_socket(PTP_EVENT_PORT);
  if (ptp.event_socket < 0) {
    return ESP_FAIL;
  }

  ptp.general_socket = create_ptp_socket(PTP_GENERAL_PORT);
  if (ptp.general_socket < 0) {
    close(ptp.event_socket);
    ptp.event_socket = -1;
    return ESP_FAIL;
  }

  if (!s_trace) {
    s_trace = heap_caps_calloc(1, sizeof(*s_trace),
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  }

  // Start task
  ptp.running = true;
  BaseType_t ret = task_create_spiram(ptp_task, "ptp_clock", 4096, NULL, 6,
                                      &ptp.task_handle, &ptp.task_mem);
  if (ret != pdPASS) {
    ESP_LOGE(TAG, "Failed to create PTP task");
    close(ptp.event_socket);
    close(ptp.general_socket);
    ptp.event_socket = -1;
    ptp.general_socket = -1;
    ptp.running = false;
    return ESP_FAIL;
  }

  return ESP_OK;
}

void ptp_clock_stop(void) {
  if (!ptp.running) {
    return;
  }

  ptp.running = false;

  // Close sockets to unblock select
  if (ptp.event_socket >= 0) {
    close(ptp.event_socket);
    ptp.event_socket = -1;
  }
  if (ptp.general_socket >= 0) {
    close(ptp.general_socket);
    ptp.general_socket = -1;
  }

  // Wait for task to exit (task sets task_handle = NULL before vTaskDelete)
  for (int i = 0; i < 20 && ptp.task_handle != NULL; i++) {
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  if (ptp.task_handle != NULL) {
    ESP_LOGW(TAG, "PTP task did not exit in time");
  }
  task_free_spiram(&ptp.task_mem);
}

void ptp_clock_clear(void) {
  __atomic_store_n(&ptp.rejoin_requested, false, __ATOMIC_RELEASE);
  portENTER_CRITICAL(&playout_mux);
  forget_left_timescales();
  ptp.locked = false;
  ptp.lock_start_ms = 0;
  ptp.lock_candidate_start_ms = 0;
  ptp.last_sync_ms = 0;
  ptp.last_jump_ms = 0;
  ptp.filtered_offset_ns = 0;
  ptp.sample_count = 0;
  ptp.previous_offset = 0;
  ptp.previous_offset_time_ms = 0;
  ptp.mastership_start_ms = 0;

  ptp.last_sync_seq = 0;
  ptp.last_sync_local_ns = 0;
  ptp.awaiting_followup = false;

  ptp.sync_count = 0;
  ptp.followup_count = 0;
  ptp.rejected_master_count = 0;
  ptp.outlier_count = 0;
  ptp.raw_offset_ns = 0;
  ptp.step_run = 0;
  ptp.fall_seen = 0;
  ptp.coast_sample_ms = 0;
  ptp.lift_ms = 0;

  // Drop the master filter so the next session can lock to whatever master
  // its anchor packet names (which may differ from the previous session).
  ptp.expected_clock_id = 0;
  ptp.tracked_clock_id = 0;
  portEXIT_CRITICAL(&playout_mux);
  ESP_LOGI(TAG, "PTP state cleared");
}

void ptp_clock_notify_resume(uint32_t pause_duration_ms) {
  if (pause_duration_ms < PTP_LONG_PAUSE_THRESHOLD_MS) {
    return; // drift too small to matter
  }
  // Reset the "previous sample" pointer so the very next PTP FOLLOW_UP is
  // accepted unconditionally (the first-sample path in update_offset()).
  // This mirrors what nqptp does on its "B" (begin) signal:
  //   "when the clock goes from inactive to active, NQPTP resets clock
  //    smoothing to the new offset" -- nqptp-shm-structures.h
  //
  // We keep filtered_offset_ns so that audio_timing can continue to use the
  // last-known offset until the first new sample arrives (~125 ms away).
  // We also reset mastership_start_ms so the STARTUP_DURATION_MS aggressive-
  // positive window kicks in again for a faster upward catch-up.
  ptp.previous_offset_time_ms = 0;
  ptp.mastership_start_ms = 0;
  ESP_LOGI(TAG,
           "notify_resume: pause=%lu ms, resetting PTP smoothing "
           "(est. drift %.1f ms @ 50ppm)",
           (unsigned long)pause_duration_ms,
           (float)pause_duration_ms * 50.0f / 1000000.0f);
}

static bool locked_at(uint32_t now_ms) {
  if (ptp.locked && ptp.last_sync_ms > 0) {
    if ((now_ms - ptp.last_sync_ms) > LOCK_TIMEOUT_MS) {
      ptp.locked = false;
      ptp.coast_sample_ms = ptp.last_sync_ms;
      ptp.lock_start_ms = 0;
      ptp.lock_candidate_start_ms = 0;
    }
  }

  return ptp.locked;
}

bool ptp_clock_is_locked(void) {
  portENTER_CRITICAL(&playout_mux);
  bool locked = locked_at(xTaskGetTickCount() * portTICK_PERIOD_MS);
  portEXIT_CRITICAL(&playout_mux);
  return locked;
}

void ptp_clock_set_holdover(bool enabled) {
  portENTER_CRITICAL(&playout_mux);
  holdover_enabled = enabled;
  portEXIT_CRITICAL(&playout_mux);
}

void ptp_clock_set_fast_start(bool enabled) {
  portENTER_CRITICAL(&playout_mux);
  fast_start_enabled = enabled;
  portEXIT_CRITICAL(&playout_mux);
}

bool ptp_clock_get_fast_start(void) {
  portENTER_CRITICAL(&playout_mux);
  bool enabled = fast_start_enabled;
  portEXIT_CRITICAL(&playout_mux);
  return enabled;
}

bool ptp_clock_get_holdover(void) {
  portENTER_CRITICAL(&playout_mux);
  bool enabled = holdover_enabled;
  portEXIT_CRITICAL(&playout_mux);
  return enabled;
}

void ptp_clock_set_settle(bool enabled) {
  portENTER_CRITICAL(&playout_mux);
  settle_enabled = enabled;
  portEXIT_CRITICAL(&playout_mux);
}

bool ptp_clock_get_settle(void) {
  portENTER_CRITICAL(&playout_mux);
  bool enabled = settle_enabled;
  portEXIT_CRITICAL(&playout_mux);
  return enabled;
}

uint64_t ptp_clock_get_time_ns(void) {
  const int64_t offset = ptp_clock_get_offset_ns();
  return (uint64_t)(get_local_time_ns() + offset);
}

// 64 bits are two reads on the S3.
int64_t ptp_clock_get_offset_ns(void) {
  portENTER_CRITICAL(&playout_mux);
  const int64_t offset = ptp.filtered_offset_ns;
  portEXIT_CRITICAL(&playout_mux);
  return offset;
}

// Read the offset and its relation together on the 32-bit S3.
static bool translate(uint64_t timeline_id, int64_t *offset) {
  if (timeline_id) {
    for (int i = 0; i < 4; i++) {
      if (ptp.left[i].gm == timeline_id) {
        *offset += ptp.left[i].rel_ns;
        return true;
      }
    }
  }
  return false;
}

int64_t ptp_clock_get_offset_for_ns(uint64_t timeline_id) {
  portENTER_CRITICAL(&playout_mux);
  int64_t offset = ptp.filtered_offset_ns;
  translate(timeline_id, &offset);
  portEXIT_CRITICAL(&playout_mux);
  return offset;
}

static bool provisional_at(uint32_t now_ms) {
  if (!fast_start_enabled || ptp.prov_samples < PROVISIONAL_SAMPLES ||
      !ptp.previous_offset_time_ms ||
      now_ms - ptp.previous_offset_time_ms > PROVISIONAL_AGE_MS) {
    return false;
  }
  int64_t lo = ptp.prov_window[0], hi = lo;
  for (int i = 1; i < PROVISIONAL_SAMPLES; i++) {
    lo = ptp.prov_window[i] < lo ? ptp.prov_window[i] : lo;
    hi = ptp.prov_window[i] > hi ? ptp.prov_window[i] : hi;
  }
  return hi - lo <= PROVISIONAL_SPREAD_NS &&
         ptp.filtered_offset_ns >= lo - PROVISIONAL_SPREAD_NS &&
         ptp.filtered_offset_ns <= hi + PROVISIONAL_SPREAD_NS;
}

// Locked, else holdover on the grandmaster just left, else a provisional
// offset of the new one. Callers say which bridges they may use.
static ptp_playout_t playout(uint64_t timeline_id, bool holdover_ok,
                             bool provisional_ok, bool coast_ok,
                             int64_t *offset_ns) {
  ptp_playout_t result = PTP_UNAVAILABLE;
  int64_t offset = 0;
  portENTER_CRITICAL(&playout_mux);
  const uint32_t now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
  if (locked_at(now_ms)) {
    offset = ptp.filtered_offset_ns;
    translate(timeline_id, &offset);
    result = PTP_LOCKED;
  } else if (holdover_ok && ptp.relate_pending && ptp.holdover_sample_ms &&
             now_ms - ptp.holdover_sample_ms < HOLDOVER_LIMIT_MS) {
    // Until relate_timescales(), left[] still refers to the previous GM.
    // On rejoin the anchor can already name the incoming GM via left[].
    int64_t held = ptp.relate_from_offset_ns;
    if (timeline_id == ptp.relate_from_gm || translate(timeline_id, &held)) {
      offset = held;
      result = PTP_HOLDOVER;
    }
  } else if (coast_ok && holdover_enabled && ptp.coast_sample_ms &&
             now_ms - ptp.coast_sample_ms < COAST_LIMIT_MS) {
    // Same clock, just silent, and then until it locks again.
    offset = ptp.filtered_offset_ns;
    translate(timeline_id, &offset);
    result = PTP_HOLDOVER;
  }
  if (result == PTP_UNAVAILABLE && provisional_ok && provisional_at(now_ms)) {
    // The filter already follows the new grandmaster. Before the relation
    // exists only an anchor in its own timescale can use it.
    offset = ptp.filtered_offset_ns;
    if (!ptp.relate_pending) {
      translate(timeline_id, &offset);
      result = PTP_PROVISIONAL;
    } else if (timeline_id == 0 || timeline_id == ptp.relate_to_gm) {
      result = PTP_PROVISIONAL;
    }
  }
  portEXIT_CRITICAL(&playout_mux);
  *offset_ns = result == PTP_UNAVAILABLE ? 0 : offset;
  return result;
}

ptp_playout_t ptp_clock_playout(uint64_t timeline_id, bool continuing,
                                int64_t *offset_ns) {
  return playout(timeline_id, continuing, continuing, continuing, offset_ns);
}

ptp_playout_t ptp_clock_start_playout(uint64_t timeline_id,
                                      int64_t *offset_ns) {
  bool fast;
  portENTER_CRITICAL(&playout_mux);
  fast = fast_start_enabled;
  portEXIT_CRITICAL(&playout_mux);
  return playout(timeline_id, fast, fast, false, offset_ns);
}

void ptp_clock_set_master_clock_id(uint64_t clock_id) {
  if (clock_id == ptp.expected_clock_id) {
    return;
  }

  // The usual case: PTP locked to the phone's clock BEFORE the anchor named
  // it.  If the anchor names the clock we have been tracking, pin it and
  // KEEP the samples and the lock.  v0.2.0 reset the filter here every
  // time, so the very first anchor of every session was scheduled against
  // offset=0 — a hundreds-of-thousands-of-seconds error that the late-frame
  // drain then "corrected" by throwing audio away.
  // No sample is needed: an Announce naming a new grandmaster empties the
  // filter, and an anchor in that same millisecond (18 Dec, group started
  // while playing) must not also drop the relation to the old timescale.
  if (clock_id != 0 && clock_id == ptp.tracked_clock_id) {
    ptp.expected_clock_id = clock_id;
    ESP_LOGI(TAG,
             "PTP master pinned to tracked source %016llx (locked=%d, "
             "samples=%lu)",
             (unsigned long long)clock_id, ptp.locked,
             (unsigned long)ptp.sample_count);
    return;
  }

  // The anchor names a grandmaster whose time reaches us relayed by the
  // source we already track: same timeline, keep the samples and the lock.
  if (clock_id != 0 && ptp.tracked_clock_id != 0 &&
      announced_gm(ptp.tracked_clock_id) == clock_id) {
    ptp.expected_clock_id = ptp.tracked_clock_id;
    ESP_LOGI(TAG,
             "PTP timeline %016llx is relayed by tracked source %016llx: "
             "keeping it (locked=%d, samples=%lu)",
             (unsigned long long)clock_id,
             (unsigned long long)ptp.tracked_clock_id, ptp.locked,
             (unsigned long)ptp.sample_count);
    return;
  }

  // Another talker relays it: follow that one.
  uint64_t relay = clock_id ? source_relaying(clock_id) : 0;
  uint64_t source = relay ? relay : clock_id;

  ESP_LOGI(TAG,
           "PTP master clock_id %s: %016llx via source %016llx (was tracking "
           "%016llx)",
           clock_id ? "set" : "cleared", (unsigned long long)clock_id,
           (unsigned long long)source,
           (unsigned long long)ptp.tracked_clock_id);
  // Drop accumulated samples / lock state — they came from a different
  // master.
  portENTER_CRITICAL(&playout_mux);
  ptp.expected_clock_id = source;
  ptp.tracked_clock_id = source;
  forget_left_timescales();
  reset_filter();
  portEXIT_CRITICAL(&playout_mux);
}

uint64_t ptp_clock_get_master_clock_id(void) {
  return ptp.expected_clock_id;
}

bool ptp_clock_is_locked_to(uint64_t clock_id) {
  return clock_id != 0 && ptp_clock_is_locked() &&
         (ptp.tracked_clock_id == clock_id ||
          announced_gm(ptp.tracked_clock_id) == clock_id);
}

uint64_t ptp_clock_get_tracked_clock_id(void) {
  return ptp.tracked_clock_id;
}

void ptp_clock_get_stats(ptp_stats_t *stats) {
  stats->sync_count = ptp.sync_count;
  stats->followup_count = ptp.followup_count;
  // last_offset_ns previously reported previous_offset, which is itself a
  // smoothed value — so it could never reveal filter divergence.  Report the
  // genuinely raw sample instead.
  stats->last_offset_ns = ptp.raw_offset_ns;
  stats->filtered_offset_ns = ptp.filtered_offset_ns;
  stats->outlier_count = ptp.outlier_count;
  stats->step_count = ptp.step_count;
  stats->rejoin_count = ptp.rejoin_count;
  uint32_t tick_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
  stats->last_sample_age_ms =
      ptp.sample_count ? tick_ms - ptp.last_sync_ms : UINT32_MAX;
  stats->last_jump_age_ms =
      ptp.last_jump_ms ? tick_ms - ptp.last_jump_ms : UINT32_MAX;
  stats->last_sync_age_ms =
      ptp.sync_count > 0
          ? (uint32_t)((get_local_time_ns() - ptp.last_sync_local_ns) /
                       1000000LL)
          : UINT32_MAX;

  if (ptp.locked && ptp.lock_start_ms > 0) {
    uint32_t now_ms = xTaskGetTickCount() * portTICK_PERIOD_MS;
    stats->lock_time_ms = now_ms - ptp.lock_start_ms;
  } else {
    stats->lock_time_ms = 0;
  }
}
