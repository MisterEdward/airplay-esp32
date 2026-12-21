// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <stdint.h>

int64_t fake_now_us = 1000000;
typedef int portMUX_TYPE;
typedef void *SemaphoreHandle_t;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p)        ((void)(p))
#define portEXIT_CRITICAL(p)         ((void)(p))
#define esp_log_timestamp()          ((uint32_t)(fake_now_us / 1000))
#include "../../main/audio/audio_trace.c"

void ptp_clock_get_stats(ptp_stats_t *s) {
  *s = (ptp_stats_t){.last_sample_age_ms = 100, .last_jump_age_ms = UINT32_MAX};
}

static audio_engine_v2_t e;
static int16_t pcm[706];

static void render(bool scheduled, size_t concealed) {
  e.scheduler.state = scheduled ? AUDIO_SCHED_PLAYING : AUDIO_SCHED_PREROLL;
  audio_trace_render(&e, 1, fake_now_us * 1000, fake_now_us * 1000, true, true,
                     8, pcm, 353, concealed);
}

static void phase_setup(uint32_t from, uint32_t step) {
  audio_trace_setup(77, 800000, true);
  audio_trace_epoch(1);
  audio_trace_drain();
  e.scheduler.epoch = 1;
  e.scheduler.cursor_rtp = from - step - 192U * 1024;
  render(true, 0);
  audio_trace_packet();
  audio_trace_track_boundary(77, from);
  audio_trace_pcm(1, from - step);
  fake_now_us += 4458000;
  e.scheduler.cursor_rtp = from - step + 1024;
}

static void check_phase_gap(unsigned missing, const char *cause) {
  audio_dropout_t entry;
  bool ongoing;
  uint32_t id = trace.gap.count + 1;
  e.scheduler.cursor_rtp += missing;
  render(missing != 0, missing);
  assert(audio_trace_dropout(id, &entry, &ongoing) && ongoing);
  assert(!strcmp(entry.cause, cause));
  fake_now_us += 8000;
  e.scheduler.cursor_rtp += 353;
  render(true, 0);
  assert(audio_trace_dropout(id, &entry, &ongoing) && !ongoing);
  assert(!strcmp(entry.cause, cause) && entry.duration_ms == 8);
}

static void test_track_phase(void) {
  // Two earlier boundaries and the 16 -> I Decided transition on c0bdfdb.
  const uint32_t cases[][3] = {{2183922324U, 222, 81},
                               {2212080174U, 922, 271},
                               {4191360637U, 778, 205},
                               {0, 222, 0}}; // RTP wrap and an exact block end
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    uint32_t from = cases[i][0];
    phase_setup(from, cases[i][1]);
    audio_trace_track_boundary(77, from); // duplicate
    audio_trace_track_blocked(1, from);
    if (i == 1)
      audio_trace_pcm(1, from); // producer woke before the render trace
    check_phase_gap(cases[i][2], "track_phase");
    check_phase_gap(5, "tcp"); // one-shot evidence
  }

  phase_setup(10000, 778);
  audio_trace_track_boundary(77, 20000); // superseded before decode
  audio_trace_track_blocked(1, 10000);
  check_phase_gap(205, "phase_wait"); // blocked, no matching track boundary
  phase_setup(10000, (uint32_t)-4664);
  audio_trace_track_blocked(1, 10000);
  audio_trace_pcm(1, 10000); // reader woke just before the trace
  check_phase_gap(0, "phase_wait");
  phase_setup(10000, 778);
  audio_trace_track_blocked(2, 10000); // stale worker
  check_phase_gap(205, "tcp");
  phase_setup(10000, 1024);
  audio_trace_track_blocked(1, 10000); // same phase
  check_phase_gap(205, "tcp");
  phase_setup(10000, 778);
  audio_trace_track_blocked(1, 10000);
  e.scheduler.cursor_rtp -= 4096;
  check_phase_gap(205, "tcp"); // an unrelated earlier hole
  phase_setup(10000, 778);
  audio_trace_track_blocked(1, 10000);
  e.scheduler.cursor_rtp += 1;
  render(true, 0); // clean transition
  check_phase_gap(205, "tcp");
  phase_setup(10000, 778);
  audio_trace_track_blocked(1, 10000);
  audio_trace_epoch(1); // immediate flush invalidates the evidence
  render(true, 0);
  check_phase_gap(205, "tcp");
}

static void test_start_stall(void) {
  audio_dropout_t entry;
  bool ongoing;
  audio_trace_status_t status;
  audio_trace_epoch(1);
  audio_trace_drain();
  e.playing = true;
  e.scheduler.epoch = e.start_watchdog_epoch = 1;
  e.scheduler.state = AUDIO_SCHED_PREROLL;
  e.start_watchdog_armed = true;
  int64_t start = fake_now_us;
  e.start_watchdog_anchor_us = start;
  fake_now_us += AUDIO_START_STALL_US;
  uint32_t first = trace.gap.count + 1;
  e.clock_map.valid = false;
  audio_trace_start_stall(&e, fake_now_us, 192);
  e.clock_map.valid = true;
  e.playing = false;
  audio_trace_start_stall(&e, fake_now_us, 192);
  e.playing = true;
  e.scheduler.state = AUDIO_SCHED_PAUSED;
  audio_trace_start_stall(&e, fake_now_us, 192);
  e.scheduler.state = AUDIO_SCHED_PREROLL;
  e.start_watchdog_epoch = 2;
  audio_trace_start_stall(&e, fake_now_us, 192);
  e.start_watchdog_epoch = 1;
  audio_trace_start_stall(&e, fake_now_us - 1, 1);
  assert(!audio_trace_dropout(first, &entry, &ongoing));
  assert(!count);
  audio_trace_start_stall(&e, fake_now_us, 1);
  assert(count == 1 && events[head].kind == DRY && events[head].blocks == 1);
  assert(audio_trace_dropout(first, &entry, &ongoing) && ongoing);
  assert(entry.start_ms == start / 1000 && entry.duration_ms == 3000);
  assert(!strcmp(entry.cause, "start_stall"));
  fake_now_us += 10000000;
  audio_trace_start_stall(&e, fake_now_us, 76);
  render(false, 0);
  assert(count == 1 && !trace.gap.acquired);
  audio_trace_status(&status);
  assert(status.dropouts == first && !strcmp(status.cause, "start_stall"));
  int64_t elapsed = status.dropout_ms;
  render(true, 0);
  assert(audio_trace_dropout(first, &entry, &ongoing) && !ongoing);
  assert(entry.duration_ms == 13000);
  audio_trace_status(&status);
  assert(!status.cause && status.dropout_ms == elapsed);
  audio_trace_epoch(1);
  e.scheduler.state = AUDIO_SCHED_PREROLL;
  e.start_watchdog_anchor_us = fake_now_us;
  fake_now_us += 4000000;
  audio_trace_start_stall(&e, fake_now_us, 76);
  audio_trace_pause();
  assert(audio_trace_dropout(first + 1, &entry, &ongoing) && !ongoing);
  assert(entry.duration_ms == 4000);
}

static void test_clock_watchdog(void) {
  audio_dropout_t entry;
  bool active;
  audio_trace_setup(87, fake_now_us, true);
  audio_trace_epoch(1);
  e.scheduler.epoch = 1;
  e.scheduler.wait_reason = AUDIO_SCHED_WAIT_NONE;
  e.playing = true;
  uint32_t id = trace.gap.count + 1;
  assert(!audio_trace_clock_wait(88, 0, true, 0));
  assert(!audio_trace_clock_wait(0, 2, true, 0));
  assert(!trace.waiting_us);
  audio_trace_packet();
  assert(!audio_trace_clock_wait(87, 0, true, 0));
  fake_now_us += AUDIO_START_STALL_US - 1;
  assert(!audio_trace_clock_wait(87, 0, true, 0));
  assert(!audio_trace_dropout(id, &entry, &active));
  fake_now_us++;
  assert(audio_trace_clock_wait(87, 0, true, 21));
  assert(audio_trace_dropout(id, &entry, &active) && active);
  assert(entry.sid == 87 && entry.epoch == 1 && entry.tcp &&
         entry.blocks == 21);
  assert(entry.packet_ms == 3000 && entry.decode_ms == -1 &&
         entry.ptp_ms == 100);
  assert(!strcmp(entry.cause, "ptp_wait") && entry.attempts == 1);
  audio_trace_packet();
  for (int i = 0; i < 3; i++) {
    fake_now_us += 9999999;
    assert(!audio_trace_clock_wait(0, 1, true, 31));
    fake_now_us++;
    assert(audio_trace_clock_wait(0, 1, true, 31) == (i < 2));
  }
  audio_trace_clock_ready();
  memset(pcm, 0, sizeof(pcm));
  render(true, 0); // silent recording is media
  assert(audio_trace_dropout(id, &entry, &active) && !active);
  assert(entry.resumed && entry.attempts == 3 && entry.ptp_retry);
  assert(entry.duration_ms == 33000 && entry.packet_ms == 3000);
  assert(!audio_trace_clock_wait(0, 1, true, 4));
  assert(audio_trace_dropout(++id, &entry, &active) && active);
  fake_now_us += 45000;
  audio_trace_pause();
  assert(audio_trace_dropout(id, &entry, &active) && !active);
  assert(!entry.resumed && entry.duration_ms == 45 && !entry.attempts);
  audio_trace_setup(88, fake_now_us, false);
  assert(!audio_trace_clock_wait(0, 1, false, 1));
  fake_now_us += AUDIO_START_STALL_US;
  assert(audio_trace_clock_wait(0, 1, false, 1));
  audio_trace_epoch(2);
  assert(audio_trace_dropout(id + 1, &entry, &active) && !active);
  assert(!entry.tcp && !entry.resumed && !entry.ptp_retry &&
         entry.attempts == 1);
  assert(!strcmp(entry.cause, "ntp_wait"));
}

static void test_playout_log(void) {
  audio_playout_log_t log = {0};
  for (int64_t sec = 1; sec <= 31; sec++)
    assert(audio_playout_log_due(&log, sec * 1000000, 0, 0, 0, false));
  assert(!audio_playout_log_due(&log, 40000000, 999, 0, 0, false));
  assert(audio_playout_log_due(&log, 41000000, 999, 0, 0, false));
  assert(audio_playout_log_due(&log, 42000000, 1000, 0, 0, false));
  assert(audio_playout_log_due(&log, 43000000, 0, 1, 0, false));
  assert(audio_playout_log_due(&log, 44000000, 0, 0, 0, true));
  assert(audio_playout_log_due(&log, 45000000, 0, 0, 0, false));
  assert(audio_playout_log_due(&log, 78000000, 0, 0, 1, false));
  assert(audio_playout_log_due(&log, 79000000, 0, 0, 1, false));
}

static void test_stream_diagnostics(void) {
  audio_trace_status_t status;
  int64_t connect = fake_now_us - 67000000;
  for (int pass = 0; pass < 2; pass++) {
    audio_trace_drain();
    audio_trace_setup(98, connect, true);
    audio_trace_epoch(1);
    audio_trace_status(&status);
    assert(status.ready_to_sample_ms == -1 && status.anchor_ms == -1);
    int setup = status.setup_ms;
    fake_now_us += 10000;
    audio_trace_ready();
    fake_now_us += 20000;
    audio_trace_data();
    fake_now_us += 30000;
    audio_trace_anchor();
    fake_now_us += 150000;
    e.timeline.count = 48;
    audio_trace_packet();
    render(true, 0);
    audio_trace_epoch(1);
    audio_trace_anchor();
    audio_trace_status(&status);
    assert(status.startup_ms == setup + 210 &&
           status.ready_to_sample_ms == 200);
    assert(status.ready_ms == setup + 10 && status.data_ms == setup + 30);
    assert(status.anchor_ms == setup + 60 && count == (pass ? 1U : 2U));
  }

  render(true, 0);
  fake_now_us += 500000;
  e.timeline.count = 26;
  render(true, 0);
  fake_now_us += 500000;
  e.timeline.count = 5;
  render(true, 0);
  audio_trace_packet();
  audio_trace_pcm(1, 123);
  fake_now_us += 120000;
  e.timeline.count = 0;
  render(false, 0);
  assert(!strcmp(trace.gap.cause, "tcp"));
  render(true, 0);
  render(false, 0);
  assert(!strcmp(trace.gap.cause, "underrun")); // drain evidence consumed
  audio_trace_setup(99, fake_now_us, false);
  audio_trace_epoch(1);
  audio_trace_packet();
  e.timeline.count = 184;
  render(true, 0);
  render(true, 21);
  assert(!strcmp(trace.gap.cause, "hole"));
  e.timeline.count = 0;
  audio_trace_pause();
}

int main(void) {
  audio_dropout_t entry;
  bool ongoing;
  assert(!audio_trace_dropout(0, &entry, &ongoing));
  assert(!audio_trace_dropout(1, &entry, &ongoing));
  assert(audio_trace_init() && audio_trace_init());
  e.playing = true;
  e.scheduler.epoch = 1;
  e.timeline.frame_samples = 1024;
  e.format.sample_rate = 44100;
  e.format.channels = 2;
  audio_trace_setup(77, 800000, true);
  audio_trace_epoch(1);
  audio_trace_ready();
  audio_trace_data();
  audio_trace_seek(900000);
  render(false, 0);
  assert(!count);
  audio_trace_packet();
  audio_trace_pcm(1, UINT32_MAX - 1023);
  audio_trace_pcm(1, 0);
  audio_trace_pcm(2, 123); // stale worker
  audio_trace_anchor();
  assert(audio_clock_map_set(&e.clock_map, 44100, 50, 999984000, 0));
  e.scheduler.cursor_rtp = 50 + 353;
  render(true, 0);
  assert(count == 2 && events[0].kind == ACQUIRE && events[0].err == 16);
  assert(events[1].kind == SESSION && events[1].ms == 200);
  fake_now_us += 8000;
  pcm[90] = 4;
  render(true, 0);
  assert(count == 3 && events[2].kind == SEEK && events[2].ms == 109);
  assert(events[2].dropped == 1 && events[2].trimmed == 50);
  pcm[90] = 0;
  render(true, 0); // silent recording
  fake_now_us += 3000000;
  render(true, 20);
  assert(count == 4 && events[3].kind == DRY);
  assert(!strcmp(events[3].cause, "tcp"));
  render(false, 0); // empty -> preroll is still the same gap
  fake_now_us += 2100000;
  audio_trace_status_t status;
  audio_trace_status(&status);
  assert(status.dropouts == 1 && status.dropout_ms == 2100);
  assert(audio_trace_dropout(1, &entry, &ongoing) && ongoing);
  assert(entry.start_ms == 4008 && entry.duration_ms == 2100);
  assert(!strcmp(entry.cause, "tcp"));
  render(true, 0);
  assert(count == 6 && events[4].kind == ACQUIRE && events[5].kind == WET);
  assert(events[5].ms == 2100);
  audio_trace_packet();
  render(false, 0);
  assert(!strcmp(events[6].cause, "decoder"));
  fake_now_us += 50000;
  audio_trace_pause();
  render(false, 0);
  audio_trace_epoch(2);
  render(true, 0);
  audio_trace_status(&status);
  assert(count == 8 && events[7].kind == WET && status.dropout_ms == 2150);
  assert(status.dropouts == 2 && !status.cause);
  assert(audio_trace_dropout(1, &entry, &ongoing) && !ongoing);
  assert(entry.start_ms == 4008 && entry.duration_ms == 2100);
  assert(audio_trace_dropout(2, &entry, &ongoing) && !ongoing);
  assert(entry.duration_ms == 50 && !strcmp(entry.cause, "decoder"));
  assert(!strcmp(audio_gap_cause(true, true, 10, 1000, 0, false), "ptp"));
  assert(!strcmp(audio_gap_cause(true, true, 10, 0, 0, true), "ptp_jump"));
  assert(!strcmp(audio_gap_cause(true, true, 10, 0, 0, false), "underrun"));
  audio_trace_drain();
  assert(!count);
  // Pass the 32-bit journal rollover. Wrap the history while deliberately
  // starving the broadcaster to verify that dropped lines do not lose events.
  fake_now_us = (int64_t)UINT32_MAX * 1000;
  event_t ev = {0};
  gap(&ev, fake_now_us, true, true, false);
  for (uint32_t i = 1; i <= AUDIO_DROPOUT_CAPACITY + 1; i++) {
    fake_now_us += 8000;
    gap(&ev, fake_now_us, true, false, false);
    fake_now_us += i * 1000;
    gap(&ev, fake_now_us, true, true, false);
  }
  assert(lost && !audio_trace_dropout(3, &entry, &ongoing));
  for (uint32_t id = 4; id <= AUDIO_DROPOUT_CAPACITY + 3; id++) {
    assert(audio_trace_dropout(id, &entry, &ongoing) && !ongoing);
    assert(entry.start_ms > UINT32_MAX && entry.duration_ms == id - 2);
    assert(!strcmp(entry.cause, "tcp"));
  }
  gap(&ev, fake_now_us + 8000, true, false, false);
  assert(!audio_trace_dropout(4, &entry, &ongoing));
  assert(audio_trace_dropout(AUDIO_DROPOUT_CAPACITY + 4, &entry, &ongoing));
  assert(ongoing && entry.duration_ms == 0);
  test_start_stall();
  test_track_phase();
  test_clock_watchdog();
  test_playout_log();
  test_stream_diagnostics();
  puts("Engine v2 event tests passed");
}
