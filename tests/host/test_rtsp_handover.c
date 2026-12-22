// SPDX-License-Identifier: GPL-3.0-or-later
// Replacing a session whose task is stuck. Virtual time: every delay runs the
// scripted old tasks up to that moment. The audio path must be stopped exactly
// once per old session, and never after its successor has it.
#include <assert.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

typedef int SemaphoreHandle_t, TaskHandle_t;
enum { portMAX_DELAY = -1, SHUT_RDWR = 2, RTSP_MAX_CLIENTS = 4 };
#define HANDOVER_WAIT_MS   2500
#define HANDOVER_CLEAN_MS  5000
#define pdMS_TO_TICKS(ms)  (ms)
#define ESP_LOGI(tag, ...) ((void)0)
#define ESP_LOGW(tag, ...) ((void)0)
#define ESP_LOGE(tag, ...) ((void)0)
typedef struct {
  uint32_t sid;
} rtsp_conn_t;

static int now_ms, owner = -1, stops, late_stops, lock_until;
static bool locked;
static SemaphoreHandle_t s_slot_mutex;
static void vTaskDelay(int ms);
static void xSemaphoreTake(SemaphoreHandle_t s, int wait) {
  (void)s, (void)wait;
  assert(!locked);
  locked = true;
}
static void xSemaphoreGive(SemaphoreHandle_t s) {
  (void)s;
  assert(locked);
  locked = false;
}
static SemaphoreHandle_t rtsp_command_lock(void) {
  return 1;
}
static void xSemaphoreTakeRecursive(SemaphoreHandle_t s, int wait) {
  (void)s, (void)wait;
  assert(!locked); // the slot mutex is never held across the command lock
  while (now_ms < lock_until)
    vTaskDelay(10);
}
static void xSemaphoreGiveRecursive(SemaphoreHandle_t s) {
  (void)s;
}
static void stop_session_audio(uint32_t sid) {
  (void)sid;
  stops++;
  late_stops += owner >= 0;
}
#include "handover.inc"

static client_slot_t clients[RTSP_MAX_CLIENTS];
#include "handover_fn.inc"

// Each old task reaches its cleanup at `at`, which takes `cost` ms.
static struct {
  int at, cost;
  bool begun, mine, done;
} old[RTSP_MAX_CLIENTS];
static int drop_at; // when the successor itself is replaced

static void run_old(void) {
  for (int i = 0; i < 2; i++) {
    client_slot_t *c = &clients[i];
    if (!c->task || !c->is_old)
      continue;
    if (!old[i].begun && now_ms >= old[i].at) {
      old[i].begun = true;
      old[i].mine = begin_audio_cleanup(c);
      if (old[i].mine)
        stop_session_audio(1);
    }
    if (old[i].begun && !old[i].done && now_ms >= old[i].at + old[i].cost) {
      old[i].done = true;
      if (old[i].mine)
        c->hold = AUDIO_RELEASED;
    }
  }
}
static void vTaskDelay(int ms) {
  assert(!locked);
  now_ms += ms;
  run_old();
  if (drop_at && now_ms >= drop_at)
    clients[2].should_stop = true;
}

static bool take(int a, int a_cost, int b, int drop, int lock) {
  static rtsp_conn_t conn;
  memset(clients, 0, sizeof(clients));
  memset(old, 0, sizeof(old));
  now_ms = stops = late_stops = 0;
  owner = -1;
  drop_at = drop;
  lock_until = lock;
  for (int i = 0; i < 3; i++)
    clients[i] = (client_slot_t){
        .task = 1, .claimed = true, .is_old = i < (b ? 2 : 1), .conn = &conn};
  old[0].at = a, old[0].cost = a_cost, old[1].at = b;
  if (!take_over_audio(&clients[2]))
    return false;
  owner = 2;
  const int held = now_ms;
  drop_at = 0;
  while (now_ms < 60000)
    vTaskDelay(20);
  now_ms = held;
  return true;
}

int main(void) {
  // Released in time, just before, at and after the limit, and much later.
  const int at[] = {0, 100, 2480, 2500, 2520, 2540, 9000, 50000};
  for (unsigned i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
    assert(take(at[i], 0, 0, 0, 0));
    assert(stops == 1 && late_stops == 0 && now_ms <= 2520);
  }
  // Already cleaning up at the limit: wait for it, never do it twice.
  assert(take(2400, 1000, 0, 0, 0) && stops == 1 && late_stops == 0);
  assert(now_ms >= 3400 && now_ms < 3500);
  // A cleanup that hangs: give the connection up, not the audio.
  assert(!take(2400, 40000, 0, 0, 0) && now_ms < 7600);
  // A, B and C in a row, both old ones stuck.
  assert(take(9000, 0, 12000, 0, 0) && stops == 2 && late_stops == 0);
  // The successor is replaced while it waits.
  assert(!take(9000, 0, 0, 1000, 0) && stops == 0 && now_ms <= 1020);
  // The old one is in a request that may start audio: stop only after it.
  assert(take(9000, 0, 0, 0, 4000) && now_ms >= 4000 && stops == 1);
  assert(late_stops == 0);
  puts("session hand-over: one stop per old session, none after the successor");
  return 0;
}
