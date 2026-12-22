// SPDX-License-Identifier: GPL-3.0-or-later
// Starting the RTSP server reports whether the port is open, and AirPlay comes
// back after a failed update or asks for a reboot.
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

typedef int esp_err_t, spiram_worker_t;
enum { ESP_OK = 0, ESP_FAIL = -1, ESP_ERR_NO_MEM = 0x101 };
enum { ESP_ERR_INVALID_STATE = 0x103, ESP_ERR_TIMEOUT = 0x107 };
enum { SERVER_STACK_SIZE = 4096, LISTEN_TIMEOUT_MS = 2000 };
#define pdMS_TO_TICKS(ms)  (ms)
#define ESP_LOGW(tag, ...) ((void)0)
#define ESP_LOGE(tag, ...) ((void)0)
static volatile bool server_task_active, server_running;
static void server_task(void *arg) {
  (void)arg;
}
static void mrp_local_init(void) {
}
static bool rtsp_relay_init(void) {
  return true;
}

// The worker opens the port `delay` ms after its start; the first `fail`
// starts end without it. `stopping` ms are left of the previous server.
static int now_ms, delay, fail, refuse, stopping, started_ms, starts;
static bool starting;
static bool spiram_worker_run(spiram_worker_t *w, void (*fn)(void *),
                              const char *name, int depth, void *arg,
                              int prio) {
  (void)w, (void)fn, (void)name, (void)depth, (void)arg, (void)prio;
  if (refuse && refuse--)
    return false;
  starts++;
  starting = true;
  started_ms = now_ms;
  return true;
}
static void vTaskDelay(int ms) {
  now_ms += ms;
  if (stopping && now_ms >= stopping) {
    stopping = 0;
    server_task_active = false;
  }
  if (starting && now_ms - started_ms >= delay) {
    starting = false;
    if (fail && fail--)
      server_task_active = false;
    else
      server_running = true;
  }
}
#include "start.inc"

static void reset(int d, int f, int r, int s) {
  now_ms = starts = 0;
  starting = server_running = false;
  delay = d, fail = f, refuse = r, stopping = s;
  server_task_active = s > 0;
}

int main(void) {
  reset(30, 0, 0, 0);
  assert(rtsp_server_start() == ESP_OK && rtsp_server_is_running());
  assert(rtsp_server_start() == ESP_ERR_INVALID_STATE); // already up
  reset(30, 1, 0, 0);
  assert(rtsp_server_start() == ESP_FAIL && !rtsp_server_is_running());
  reset(5000, 0, 0, 0);
  assert(rtsp_server_start() == ESP_ERR_TIMEOUT && now_ms < 2100);

  // After a failed update: a brief shortage, a refused worker, a late stop,
  // a slow port, and one that never opens.
  reset(30, 2, 0, 0);
  assert(resume_airplay() && rtsp_server_is_running() && starts == 3);
  reset(30, 0, 1, 0);
  assert(resume_airplay() && starts == 1);
  reset(30, 0, 0, 3000);
  assert(resume_airplay() && starts == 1);
  reset(4000, 0, 0, 0);
  assert(resume_airplay() && starts == 1);
  reset(30, 1000, 0, 0);
  assert(!resume_airplay() && starts == 5 && now_ms < 6000);
  puts("RTSP start: the caller hears whether the port is open");
  return 0;
}
