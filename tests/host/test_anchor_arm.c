// SPDX-License-Identifier: GPL-3.0-or-later
// A pending anchor while the clock becomes usable. The render task may run at
// every point where the control task calls out; the anchor must end up either
// still pending or in the map, and never an old one over a new one.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

typedef int SemaphoreHandle_t;
enum { pdTRUE = 1, portMAX_DELAY = -1, PTP_UNAVAILABLE = 0 };
typedef struct {
  bool map;
  uint32_t rtp;
} engine_t;
static struct {
  bool engine_v2_anchor_pending, engine_v2_anchor_uses_ptp;
  bool engine_v2_anchor_local;
  uint32_t engine_v2_anchor_rtp;
  uint64_t engine_v2_anchor_network_ns, engine_v2_anchor_clock_id;
  int64_t engine_v2_playout_offset_ns;
  int stream, buffered_stream;
  engine_t engine_v2;
} receiver;
static SemaphoreHandle_t anchor_mutex;

// The render task preempts at call number `at`, once the clock is usable.
static int calls, at, taken;
static bool usable, in_render;
static void render_arm_anchor(void);
static void preempt(void) {
  if (in_render || ++calls != at)
    return;
  in_render = true;
  usable = true;
  render_arm_anchor();
  in_render = false;
}
static int xSemaphoreTake(SemaphoreHandle_t s, int wait) {
  (void)s;
  preempt();
  if (taken) {
    assert(wait == 0); // a control task never meets the render task's hold
    return 0;
  }
  taken = 1;
  return pdTRUE;
}
static void xSemaphoreGive(SemaphoreHandle_t s) {
  (void)s;
  assert(taken);
  taken = 0;
  preempt();
}
static bool ntp_clock_is_locked(void) {
  return false;
}
static bool ptp_clock_is_locked(void) {
  const bool now = usable;
  preempt();
  return now;
}
static int ptp_clock_start_playout(uint64_t id, int64_t *offset) {
  (void)id;
  *offset = 0;
  preempt();
  return PTP_UNAVAILABLE;
}
static int64_t esp_timer_get_time(void) {
  preempt();
  return 0;
}
static bool audio_engine_v2_set_anchor(engine_t *e, uint32_t rtp, uint64_t ns,
                                       int64_t offset) {
  (void)ns, (void)offset;
  preempt();
  *e = (engine_t){.map = true, .rtp = rtp};
  return true;
}
static void audio_engine_v2_allow_late_start(engine_t *e) {
  (void)e;
}
static void audio_engine_v2_wait_for_anchor(engine_t *e, int64_t now) {
  (void)now;
  preempt();
  e->map = false;
}
#include "anchor.inc"

int main(void) {
  int reached = 0;
  for (at = 1; at < 40; at++) {
    calls = 0;
    usable = false;
    receiver.engine_v2 = (engine_t){.map = true, .rtp = 1};
    receiver.engine_v2_anchor_pending = false;
    for (uint32_t rtp = 2; rtp <= 3; rtp++) {
      publish_anchor(&(anchor_request_t){.rtp = rtp, .clock_id = 7});
      const engine_t *e = &receiver.engine_v2;
      assert(!taken);
      assert(receiver.engine_v2_anchor_pending
                 ? receiver.engine_v2_anchor_rtp == rtp && !e->map
                 : e->map && e->rtp == rtp);
    }
    reached += calls >= at;
    usable = in_render = true; // the next block
    render_arm_anchor();
    in_render = false;
    assert(receiver.engine_v2.map && receiver.engine_v2.rtp == 3);
  }
  assert(reached > 8 && reached < 39);
  printf("pending anchor: %d preemption points, none loses it\n", reached);
  return 0;
}
