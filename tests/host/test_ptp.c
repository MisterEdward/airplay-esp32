// Host test for the PTP offset filter (main/network/ptp_clock.c), compiled
// against minimal fakes.  Covers the master-timescale step: follow a real
// step, never a congested link.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int64_t fake_now_us = 1000000;

#include "../../main/network/ptp_clock.c"

#define TRUE_OFFSET 154003110392833LL // ns, as measured on the board

static void reset(void) {
  memset(&ptp, 0, sizeof(ptp));
  fake_now_us = 1000000;
}

// Feed n Sync samples at 8 Hz, offset = base - delay, delay from fn.
static void feed(int n, int64_t base, int64_t (*delay)(int)) {
  for (int i = 0; i < n; i++) {
    fake_now_us += 125000;
    update_offset(base - delay(i));
  }
}

static int64_t wifi_delay(int i) {
  return 2000000LL + (i * 7919 % 5) * 1000000LL;
}
static int64_t congested(int i) {
  // 200-900 ms queueing, varying sample to sample like the PS5 evening.
  return 200000000LL + (int64_t)((i * 104729) % 700) * 1000000LL;
}
static int64_t congested_steady(int i) {
  // A sustained 600 ms queue that agrees with itself to 10 ms.
  return 600000000LL + (int64_t)(i % 10) * 1000000LL;
}

static void put_id(uint8_t *p, uint64_t id) {
  for (int i = 7; i >= 0; i--) {
    p[i] = (uint8_t)id;
    id >>= 8;
  }
}

// Minimal Announce from `source` naming `gm` as grandmaster.
static void announce(uint64_t source, uint64_t gm) {
  uint8_t msg[64] = {0};
  msg[0] = PTP_MSG_ANNOUNCE;
  put_id(&msg[20], source);
  put_id(&msg[PTP_HEADER_SIZE + 19], gm);
  process_ptp_message(msg, sizeof(msg), false);
}

#define PHONE 0xa8817e25f4d60008ULL
#define NEWGM 0xcc6146fffefc2f15ULL
#define MAC   0x3c06307f6ae40008ULL

static void start_group(bool enabled) {
  reset();
  ptp_clock_set_holdover(enabled);
  ptp.tracked_clock_id = PHONE;
  announce(PHONE, MAC);
  feed(40, TRUE_OFFSET, wifi_delay);
  ptp_clock_set_master_clock_id(MAC);
  assert(ptp.locked);
}

static int64_t tight(int i) {
  return 2000000LL + (i % 2) * 500000LL;
}
static int64_t loose(int i) {
  return 2000000LL + (i % 2) * 15000000LL;
}

// Fast start: an armed start may use holdover or a provisional offset.
static void test_fast_start(void) {
  const int64_t mac_off = 93969323769704LL, phone_off = 47793187134900LL;
  int64_t offset;
  // A fresh session: three agreeing samples, before the full lock.
  reset();
  memset(ptp.announced, 0, sizeof(ptp.announced));
  ptp.tracked_clock_id = PHONE;
  announce(PHONE, PHONE);
  assert(ptp_clock_get_fast_start()); // on by default
  ptp_clock_set_fast_start(false);
  feed(2, phone_off, tight);
  assert(!ptp.locked);
  assert(ptp_clock_start_playout(PHONE, &offset) == PTP_UNAVAILABLE);
  feed(1, phone_off, tight);
  assert(!ptp.locked);
  assert(ptp_clock_start_playout(PHONE, &offset) == PTP_UNAVAILABLE); // off
  ptp_clock_set_fast_start(true);
  assert(ptp_clock_start_playout(PHONE, &offset) == PTP_PROVISIONAL);
  assert(offset == ptp.filtered_offset_ns);
  assert(llabs(offset - (phone_off - 2000000LL)) < 1000000LL);
  assert(ptp_clock_playout(PHONE, false, &offset) == PTP_UNAVAILABLE);
  assert(ptp_clock_playout(PHONE, true, &offset) == PTP_PROVISIONAL);
  fake_now_us += 600000; // stale
  assert(ptp_clock_start_playout(PHONE, &offset) == PTP_UNAVAILABLE);
  // The first sample after a reset 35 ms off: the latest three decide.
  reset();
  memset(ptp.announced, 0, sizeof(ptp.announced));
  ptp.tracked_clock_id = PHONE;
  announce(PHONE, PHONE);
  feed(1, phone_off - 35000000LL, tight);
  feed(2, phone_off, tight);
  assert(ptp_clock_start_playout(PHONE, &offset) == PTP_UNAVAILABLE);
  feed(1, phone_off, tight);
  assert(!ptp.locked);
  assert(ptp_clock_start_playout(PHONE, &offset) == PTP_PROVISIONAL);
  assert(llabs(offset - (phone_off - 2000000LL)) < 10000000LL);
  // Samples that disagree by 15 ms are not trusted before the lock.
  reset();
  memset(ptp.announced, 0, sizeof(ptp.announced));
  ptp.tracked_clock_id = PHONE;
  announce(PHONE, PHONE);
  feed(3, phone_off, loose);
  assert(!ptp.locked);
  assert(ptp_clock_start_playout(PHONE, &offset) == PTP_UNAVAILABLE);
  // Group start: locked on the phone, then the MacBook becomes grandmaster.
  reset();
  memset(ptp.announced, 0, sizeof(ptp.announced));
  ptp.tracked_clock_id = PHONE;
  announce(PHONE, PHONE);
  feed(40, phone_off, tight);
  assert(ptp.locked);
  const int64_t phone_locked = ptp.filtered_offset_ns;
  announce(PHONE, MAC);
  assert(!ptp.locked && ptp.relate_pending);
  // An anchor in the phone's timescale starts at once on holdover.
  assert(ptp_clock_start_playout(PHONE, &offset) == PTP_HOLDOVER);
  assert(offset == phone_locked);
  // One in the MacBook's timescale waits for three agreeing samples.
  assert(ptp_clock_start_playout(MAC, &offset) == PTP_UNAVAILABLE);
  feed(3, mac_off, tight);
  assert(!ptp.locked);
  assert(ptp_clock_start_playout(MAC, &offset) == PTP_PROVISIONAL);
  assert(llabs(offset - (mac_off - 2000000LL)) < 1000000LL);
  assert(ptp_clock_start_playout(PHONE, &offset) == PTP_HOLDOVER);
  // The full lock relates both, as before.
  feed(40, mac_off, tight);
  assert(ptp.locked);
  assert(ptp_clock_start_playout(MAC, &offset) == PTP_LOCKED);
  assert(ptp_clock_start_playout(PHONE, &offset) == PTP_LOCKED);
  assert(llabs(offset - phone_locked) < 10000000LL);
  ptp_clock_set_fast_start(true);
  printf("fast start: provisional after 3 agreeing samples, holdover for "
         "the old timescale\n");
}

static void test_holdover(void) {
  int64_t offset;
  assert(ptp_clock_get_holdover()); // on by default
  for (int enabled = 0; enabled <= 1; ++enabled) {
    start_group(enabled);
    const int64_t old = ptp.filtered_offset_ns;
    // An announcement from the other port is not a switch.
    announce(MAC, MAC);
    assert(ptp_clock_playout(MAC, true, &offset) == PTP_LOCKED &&
           offset == old);
    announce(PHONE, PHONE);
    assert(ptp_clock_playout(MAC, false, &offset) == PTP_UNAVAILABLE);
    assert(ptp_clock_playout(PHONE, true, &offset) == PTP_UNAVAILABLE);
    assert(ptp_clock_playout(NEWGM, true, &offset) == PTP_UNAVAILABLE);
    const int64_t phone = TRUE_OFFSET - 46390670856334LL;
    // Do not mistake the first few samples of the new GM for lock.
    for (int i = 0; i < 6; ++i) {
      assert(!ptp_clock_is_locked());
      assert(ptp_clock_playout(MAC, true, &offset) ==
             (enabled ? PTP_HOLDOVER : PTP_UNAVAILABLE));
      assert(offset == (enabled ? old : 0));
      feed(1, phone, wifi_delay);
    }
    assert(ptp_clock_playout(MAC, true, &offset) == PTP_LOCKED &&
           offset == old);
    feed(24, phone, wifi_delay);
    // Rejoining with a Mac anchor needs the translation already in left[].
    int64_t translated = ptp_clock_get_offset_for_ns(MAC);
    announce(PHONE, MAC);
    assert(ptp_clock_playout(MAC, true, &offset) ==
           (enabled ? PTP_HOLDOVER : PTP_UNAVAILABLE));
    assert(offset == (enabled ? translated : 0));
    feed(6, TRUE_OFFSET, wifi_delay);
    assert(ptp_clock_playout(MAC, true, &offset) == PTP_LOCKED);
    assert(offset == ptp.filtered_offset_ns);
    // An ordinary Wi-Fi timeout goes on with the last offset, then recovers.
    fake_now_us += 5100000;
    assert(ptp_clock_playout(MAC, true, &offset) ==
           (enabled ? PTP_HOLDOVER : PTP_UNAVAILABLE));
    feed(4, TRUE_OFFSET, wifi_delay);
    assert(ptp_clock_playout(MAC, true, &offset) == PTP_LOCKED);
  }

  start_group(true);
  feed(5, TRUE_OFFSET, congested_steady); // recent packets, stale estimate
  announce(PHONE, PHONE);
  assert(ptp_clock_playout(MAC, true, &offset) == PTP_UNAVAILABLE);
  start_group(true);
  announce(PHONE, PHONE);
  fake_now_us += 1250000;
  assert(ptp_clock_playout(MAC, true, &offset) == PTP_UNAVAILABLE);
  feed(7, TRUE_OFFSET - 46390670856334LL, wifi_delay);
  assert(ptp_clock_playout(MAC, true, &offset) == PTP_LOCKED);

  start_group(true);
  announce(PHONE, PHONE);
  ptp_clock_clear();
  assert(ptp_clock_playout(MAC, true, &offset) == PTP_UNAVAILABLE);
  start_group(true);
  announce(PHONE, PHONE);
  ptp_clock_set_master_clock_id(NEWGM);
  assert(ptp_clock_playout(MAC, true, &offset) == PTP_UNAVAILABLE);
  start_group(true);
  announce(PHONE, PHONE);
  announce(PHONE, MAC); // another change before lock cancels holdover
  assert(ptp_clock_playout(MAC, true, &offset) == PTP_UNAVAILABLE);
  ptp_clock_set_holdover(true);
}

// The start of a Mac group session, 2026-12-22: {ms, us above the first}.
// The first Sync was 65 ms late.
static const int late_first[][2] = {
    {0, 0},        {59, 64428},   {186, 63842},  {311, 64720},  {438, 61637},
    {563, 62791},  {720, 30727},  {810, 64877},  {943, 57108},  {1061, 64728},
    {1249, 1704},  {1314, 61631}, {1435, 64861}, {1578, 48056}, {1769, -19214},
    {1811, 63625}, {1937, 63030}, {2101, 23725}, {2185, 64629}, {2311, 63254},
    {2444, 60809}, {2625, -677},  {2685, 64597}, {2817, 56763}};

static double behind_ms(int64_t offset) {
  return (offset - ptp.filtered_offset_ns) / 1e6;
}

static void feed_late(int count, int64_t late_ns) {
  for (int i = 0; i < count; i++) {
    fake_now_us += 125000;
    update_offset(TRUE_OFFSET - late_ns);
  }
}

static void test_settle(void) {
  const int n = sizeof(late_first) / sizeof(late_first[0]);
  const int64_t best = TRUE_OFFSET + 65379000LL;
  for (int on = 0; on < 2; on++) {
    reset();
    ptp_clock_set_settle(on);
    for (int i = 0; i < n; i++) {
      fake_now_us = 1000000 + late_first[i][0] * 1000LL;
      update_offset(TRUE_OFFSET + late_first[i][1] * 1000LL);
      if (i == 5) // five good samples: the old filter rejected them all
        assert(on ? behind_ms(best) < 2 : behind_ms(best) > 60);
      if (on && ptp.locked)
        assert(behind_ms(best) < 2);
    }
    assert(ptp.locked);
  }
  // Two seconds of a 40 ms queue settle the filter. Two good samples fix it.
  reset();
  feed_late(16, 40000000LL);
  assert(ptp.locked && ptp.settled && behind_ms(TRUE_OFFSET) > 39);
  feed_late(2, 0);
  assert(behind_ms(TRUE_OFFSET) < 1);
  // One sample that is early by mistake must not move a settled filter much,
  // nor be adopted from far away at all.
  feed_late(16, 0);
  int64_t before = ptp.filtered_offset_ns;
  feed_late(1, -30000000LL);
  assert(ptp.filtered_offset_ns - before < 2000000LL);
  feed_late(16, 0);
  before = ptp.filtered_offset_ns;
  feed_late(1, -200000000LL);
  assert(ptp.filtered_offset_ns == before);
  // An old candidate does not pair with a new one.
  fake_now_us += 2500000;
  feed_late(1, -200000000LL);
  assert(ptp.filtered_offset_ns == before);
  // Late samples still count for next to nothing.
  feed_late(8, 45000000LL);
  assert(before - ptp.filtered_offset_ns < 100000LL);
  puts("late first Sync: corrected by the next two, before the lock");
}

static int64_t few_late(int i) {
  return 2000000LL + (i % 5 == 0 ? 60000000LL : (i % 3) * 1000000LL);
}

// A step back of 50 ms to 1 s: every sample is "late" from then on.
static void test_step_back(void) {
  for (int64_t step = 60000000LL; step <= 900000000LL; step += 120000000LL) {
    reset();
    feed(40, TRUE_OFFSET, tight);
    assert(ptp.locked && ptp.step_count == 0);
    feed(476, TRUE_OFFSET - step, few_late); // 59.5 s: not yet
    assert(ptp.step_count == 0);
    feed(16, TRUE_OFFSET - step, few_late);
    assert(ptp.step_count == 1 && ptp.locked);
    assert(llabs(ptp.filtered_offset_ns - (TRUE_OFFSET - step - 2000000LL)) <
           5000000LL);
  }
  // Ten minutes behind a queue that varies: stay.
  reset();
  feed(40, TRUE_OFFSET, tight);
  const int64_t before = ptp.filtered_offset_ns;
  feed(4800, TRUE_OFFSET, congested);
  assert(ptp.step_count == 0 && ptp.filtered_offset_ns == before);
  assert(ptp.locked); // rejected samples still show that the master is there
  printf("step back of 60 to 900 ms followed after 60 s, a queue is not\n");
}

// Sync stops while music plays (sid 44): go on with the last offset.
static void test_coast(void) {
  int64_t offset;
  start_group(true);
  const int64_t held = ptp_clock_get_offset_for_ns(MAC);
  fake_now_us += 4900000;
  assert(ptp_clock_playout(MAC, true, &offset) == PTP_LOCKED);
  fake_now_us += 200000; // over the 5 s timeout
  assert(ptp_clock_playout(MAC, true, &offset) == PTP_HOLDOVER);
  assert(offset == held && !ptp_clock_is_locked());
  assert(ptp_clock_playout(MAC, false, &offset) == PTP_UNAVAILABLE);
  assert(ptp_clock_start_playout(MAC, &offset) == PTP_UNAVAILABLE);
  fake_now_us += 24800000; // 29.9 s
  assert(ptp_clock_playout(MAC, true, &offset) == PTP_HOLDOVER);
  fake_now_us += 200000;
  assert(ptp_clock_playout(MAC, true, &offset) == PTP_UNAVAILABLE);

  // Sync returns after 10 s: no gap up to the new lock, which ends it.
  start_group(true);
  fake_now_us += 10000000;
  assert(ptp_clock_playout(MAC, true, &offset) == PTP_HOLDOVER);
  for (int i = 0; i < 8; i++) {
    feed(1, TRUE_OFFSET, wifi_delay);
    const ptp_playout_t now = ptp_clock_playout(MAC, true, &offset);
    assert(now == PTP_HOLDOVER || now == PTP_LOCKED);
    assert(llabs(offset - held) < 5000000LL);
  }
  assert(ptp.locked && ptp.coast_sample_ms == 0);

  // Off, after a clear, and after a grandmaster change there is no coasting.
  start_group(false);
  fake_now_us += 6000000;
  assert(ptp_clock_playout(MAC, true, &offset) == PTP_UNAVAILABLE);
  start_group(true);
  fake_now_us += 6000000;
  assert(ptp_clock_playout(MAC, true, &offset) == PTP_HOLDOVER);
  announce(PHONE, PHONE);
  assert(ptp_clock_playout(PHONE, true, &offset) == PTP_UNAVAILABLE);
  start_group(true);
  fake_now_us += 6000000;
  assert(ptp_clock_playout(MAC, true, &offset) == PTP_HOLDOVER);
  ptp_clock_clear();
  assert(ptp_clock_playout(MAC, true, &offset) == PTP_UNAVAILABLE);
  printf("Sync lost: playback goes on for 30 s\n");
}

static void test_debug_mute(void) {
  reset();
  memset(ptp.announced, 0, sizeof(ptp.announced));
  ptp_clock_debug_mute(1000);
  announce(PHONE, MAC);
  assert(ptp.announce_count == 0);
  fake_now_us += 1001000;
  announce(PHONE, MAC);
  assert(ptp.announce_count == 1);
  ptp_clock_debug_mute(0); // the other tests turn the clock back
}

// The clock goes silent for longer than the lock lasts, and only then does
// the group get a new grandmaster 10 s away from the old one.
static void test_change_after_silence(void) {
  const int64_t away = 10000000000LL;
  for (int silent_ms = 4000; silent_ms <= 40000; silent_ms += 2000) {
    for (int polled = 0; polled < 2; polled++) {
      int64_t offset;
      start_group(true);
      const int64_t old = ptp.filtered_offset_ns;
      fake_now_us += silent_ms * 1000LL;
      if (polled) // the render task asks every 8 ms, but be sure either way
        (void)ptp_clock_playout(MAC, true, &offset);
      announce(PHONE, PHONE);
      bool locked = false;
      for (int i = 0; i < 24; i++) {
        feed(1, TRUE_OFFSET + away, wifi_delay);
        const ptp_playout_t how = ptp_clock_playout(MAC, true, &offset);
        assert(how == PTP_UNAVAILABLE || llabs(offset - old) < 5000000LL);
        locked |= how == PTP_LOCKED;
      }
      assert(locked);
    }
  }
  puts("grandmaster change after a silence: old anchors stay in place");
}

// Rejected samples say nothing about the offset a start would use.
static void test_rejected_is_not_fresh(void) {
  int64_t offset;
  start_group(true);
  fake_now_us += 6000000;
  assert(ptp_clock_start_playout(MAC, &offset) == PTP_UNAVAILABLE);
  update_offset(TRUE_OFFSET - 600000000LL);
  assert(ptp_clock_start_playout(MAC, &offset) == PTP_UNAVAILABLE);
  feed(3, TRUE_OFFSET, wifi_delay);
  assert(ptp_clock_start_playout(MAC, &offset) != PTP_UNAVAILABLE);
}

int main(void) {
  test_debug_mute();
  reset();
  assert(!rejoin_due(10000, false));
  assert(rejoin_due(10000, true)); // no master yet, but strt is waiting
  ptp.last_sync_ms = 9000;
  assert(!rejoin_due(10000, true));
  ptp.last_rejoin_ms = 10000;
  assert(!rejoin_due(19999, true));
  assert(rejoin_due(20000, true));
  ptp.expected_clock_id = 1;
  ptp.last_rx_ms = 19999;
  assert(!rejoin_due(20000, false));
  assert(rejoin_due(25000, false));
  reset();
  // 1. Lock, then an 11.37 s step (the 2026-09-23 incident): followed.
  reset();
  ptp_stats_t stats;
  ptp_clock_get_stats(&stats);
  assert(stats.last_sample_age_ms == UINT32_MAX);
  feed(40, TRUE_OFFSET, wifi_delay);
  ptp_clock_get_stats(&stats);
  assert(stats.last_sample_age_ms == 0 && stats.last_jump_age_ms == UINT32_MAX);
  assert(ptp.locked);
  int64_t stepped = TRUE_OFFSET - 11371810000LL;
  feed(20, stepped, wifi_delay);
  assert(ptp.step_count == 1);
  fake_now_us += 75000;
  ptp_clock_get_stats(&stats);
  assert(stats.last_sample_age_ms == 75 && stats.last_jump_age_ms < 1500);
  int64_t err = ptp.filtered_offset_ns - (stepped - 2000000LL);
  assert(llabs(err) < 10000000LL);
  assert(ptp.locked);
  printf("step followed: residual %lld us\n", (long long)(err / 1000));

  // 2. Varying congestion (hundreds of ms): rejected, never followed.
  reset();
  feed(40, TRUE_OFFSET, wifi_delay);
  int64_t before = ptp.filtered_offset_ns;
  feed(200, TRUE_OFFSET, congested);
  assert(ptp.step_count == 0);
  assert(llabs(ptp.filtered_offset_ns - before) < 5000000LL);

  // 3. Even a steady 600 ms queue is under the 1 s floor: not followed.
  reset();
  feed(40, TRUE_OFFSET, wifi_delay);
  feed(200, TRUE_OFFSET, congested_steady);
  assert(ptp.step_count == 0);

  // 4. A short burst of a stepped timescale (under 1.5 s) is not enough.
  reset();
  feed(40, TRUE_OFFSET, wifi_delay);
  feed(8, stepped, wifi_delay);
  feed(10, TRUE_OFFSET, wifi_delay);
  assert(ptp.step_count == 0);

  // 5. The phone relays a new grandmaster's time and the anchor names that
  //    grandmaster (2026-09-23, after an airplane-mode reset): keep the lock
  //    on the phone instead of waiting for Sync from a clock that sends none.
  reset();
  memset(ptp.announced, 0, sizeof(ptp.announced));
  ptp.tracked_clock_id = PHONE;
  announce(PHONE, PHONE);
  feed(40, TRUE_OFFSET, wifi_delay);
  assert(ptp.locked);
  announce(PHONE, NEWGM); // phone now relays NEWGM: filter restarts
  assert(!ptp.locked && ptp.sample_count == 0);
  int64_t relayed = TRUE_OFFSET - 156750245000000LL;
  feed(40, relayed, wifi_delay);
  assert(ptp.locked);
  assert(ptp.step_count == 0); // re-locked on the announce, no step needed
  ptp_clock_set_master_clock_id(NEWGM);
  assert(ptp.tracked_clock_id == PHONE && ptp.expected_clock_id == PHONE);
  assert(ptp_clock_is_locked_to(NEWGM));
  assert(llabs(ptp.filtered_offset_ns - (relayed - 2000000LL)) < 10000000LL);

  // 6. The anchor names a grandmaster relayed by ANOTHER talker: switch to
  //    that talker rather than to a clock that never sends Sync.
  reset();
  memset(ptp.announced, 0, sizeof(ptp.announced));
  ptp.tracked_clock_id = PHONE;
  announce(PHONE, PHONE);
  announce(MAC, NEWGM);
  feed(40, TRUE_OFFSET, wifi_delay);
  ptp_clock_set_master_clock_id(NEWGM);
  assert(ptp.tracked_clock_id == MAC && ptp.expected_clock_id == MAC);

  // 7. Plain case unchanged: the anchor names the tracked source itself.
  reset();
  memset(ptp.announced, 0, sizeof(ptp.announced));
  ptp.tracked_clock_id = PHONE;
  announce(PHONE, PHONE);
  feed(40, TRUE_OFFSET, wifi_delay);
  ptp_clock_set_master_clock_id(PHONE);
  assert(ptp_clock_is_locked_to(PHONE) && ptp.sample_count > 0);

  // 8. The MacBook leaves an iPhone group (2026-12-18): the phone stops
  //    relaying the MacBook's timescale and becomes grandmaster itself, and
  //    the sender sends no new anchor.  The anchor still names the MacBook;
  //    its offset must stay continuous through the switch, and become native
  //    again when the MacBook returns.
  reset();
  memset(ptp.announced, 0, sizeof(ptp.announced));
  ptp.tracked_clock_id = PHONE;
  announce(PHONE, MAC);
  const int64_t mac_off = 93969323769704LL, phone_off = 47793187134900LL;
  feed(40, mac_off, wifi_delay);
  assert(ptp.locked);
  ptp_clock_set_master_clock_id(MAC); // anchor names the MacBook
  int64_t before_mac = ptp_clock_get_offset_for_ns(MAC);
  assert(before_mac == ptp.filtered_offset_ns); // native: unchanged
  announce(PHONE, PHONE);                       // MacBook left
  assert(!ptp.locked);
  feed(40, phone_off, wifi_delay);
  assert(ptp.locked);
  int64_t after_mac = ptp_clock_get_offset_for_ns(MAC);
  assert(llabs(after_mac - before_mac) < 10000000LL); // continuous, < 10 ms
  assert(ptp_clock_get_offset_for_ns(PHONE) == ptp.filtered_offset_ns);
  assert(ptp_clock_get_offset_for_ns(0) == ptp.filtered_offset_ns);
  printf("grandmaster left: MacBook anchor kept, residual %lld us\n",
         (long long)((after_mac - before_mac) / 1000));
  announce(PHONE, MAC); // MacBook rejoined
  feed(40, mac_off, wifi_delay);
  assert(ptp.locked);
  assert(ptp_clock_get_offset_for_ns(MAC) == ptp.filtered_offset_ns);
  assert(llabs(ptp_clock_get_offset_for_ns(PHONE) - (phone_off - 2000000LL)) <
         10000000LL); // the phone's timescale is now the one left behind
  // A session clear forgets every relation.
  ptp_clock_clear();
  assert(ptp_clock_get_offset_for_ns(PHONE) == ptp.filtered_offset_ns);
  // A change while unlocked relates nothing (no trustworthy old offset).
  reset();
  memset(ptp.announced, 0, sizeof(ptp.announced));
  ptp.tracked_clock_id = PHONE;
  announce(PHONE, MAC);
  feed(3, mac_off, wifi_delay);
  assert(!ptp.locked);
  announce(PHONE, PHONE);
  feed(40, phone_off, wifi_delay);
  assert(ptp_clock_get_offset_for_ns(MAC) == ptp.filtered_offset_ns);

  // The anchor naming the phone arrives in the same millisecond as the
  // Announce that makes the MacBook grandmaster, before any new sample
  // (18 Dec, run 2: the relation was dropped and playback stalled 20 s).
  reset();
  memset(ptp.announced, 0, sizeof(ptp.announced));
  ptp.tracked_clock_id = PHONE;
  announce(PHONE, PHONE);
  feed(40, phone_off, wifi_delay);
  assert(ptp.locked);
  const int64_t phone_locked = ptp.filtered_offset_ns;
  announce(PHONE, MAC); // MacBook joins and becomes grandmaster
  assert(!ptp.locked && ptp.sample_count == 0 && ptp.relate_pending);
  ptp_clock_set_master_clock_id(PHONE); // srat names the phone timescale
  assert(ptp.relate_pending && ptp.expected_clock_id == PHONE);
  feed(40, mac_off, wifi_delay);
  assert(ptp.locked);
  assert(llabs(ptp_clock_get_offset_for_ns(PHONE) - phone_locked) <
         10000000LL); // the phone anchor still maps to the phone timescale
  printf(
      "anchor at the grandmaster change: phone timescale kept, %lld us\n",
      (long long)((ptp_clock_get_offset_for_ns(PHONE) - phone_locked) / 1000));

  test_settle();
  test_holdover();
  test_fast_start();
  test_step_back();
  test_coast();
  printf("host ptp tests passed\n");
  test_change_after_silence();
  test_rejected_is_not_fresh();
  return 0;
}
