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

// The upload handler itself, with a failing or good upload.
enum { HTTPD_400_BAD_REQUEST = 400, HTTPD_500_INTERNAL_SERVER_ERROR = 500 };
enum { RESTART_OTA = 1 };
typedef struct {
  int content_len;
} httpd_req_t;
static int upload, reboots, status, stops_seen;
#define ESP_LOGI(tag, ...)              ((void)0)
#define ota_size_fits(n)                ((n) < 1000)
#define httpd_resp_send_err(r, code, m) ((void)(m), status = (code))
#define httpd_resp_sendstr(r, m)        (status = 200)
#define crash_log_note_restart(a, b, c) ((void)0)
#define wifi_shutdown_for_restart()     ((void)0)
#define esp_restart()                   (reboots++)
#define esp_err_to_name(e)              "error"
static int ota_start_from_http(httpd_req_t *r) {
  (void)r;
  assert(!rtsp_server_is_running());
  return upload;
}
static void rtsp_server_stop(void) {
  stops_seen++;
  server_running = server_task_active = false;
}
#include "ota_handler.inc"

static void update(int result, int failing, bool was_up, int want_reboots) {
  upload = result;
  fail = failing;
  server_running = server_task_active = was_up;
  starting = false;
  delay = 30, stopping = refuse = reboots = status = stops_seen = 0;
  httpd_req_t req = {.content_len = 500};
  ota_update_handler(&req);
  assert(stops_seen == 1 && reboots == want_reboots);
  assert(status == (result ? 500 : 200));
  if (result && was_up && !want_reboots)
    assert(rtsp_server_is_running());
}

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
  update(ESP_FAIL, 0, true, 0);
  update(ESP_FAIL, 2, true, 0);
  update(ESP_FAIL, 1000, true, 1); // deaf otherwise
  update(ESP_FAIL, 0, false, 0);
  update(ESP_OK, 0, true, 1);
  httpd_req_t bad = {.content_len = 5000};
  stops_seen = 0;
  assert(ota_update_handler(&bad) == ESP_FAIL && status == 400 && !stops_seen);
  puts("RTSP start: the caller hears whether the port is open");
  return 0;
}
