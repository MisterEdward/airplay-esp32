// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
int64_t fake_now_us;
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p)        ((void)(p))
#define portEXIT_CRITICAL(p)         ((void)(p))
#include "../../main/network/crash_log.c"

static esp_reset_reason_t reason;

esp_reset_reason_t esp_reset_reason(void) {
  return reason;
}

static crash_log_stats_t boot(esp_reset_reason_t r) {
  reason = r;
  crash_log_forget_previous();
  assert(crash_log_init() == ESP_OK);
  crash_log_stats_t s;
  crash_log_get_stats(&s);
  return s;
}

static void test_history(void) {
  crash_history_t h;
  boot(ESP_RST_POWERON);
  fake_now_us = 1000000;
  crash_log_wifi_disconnect(200, 1);
  fake_now_us = 9000000;
  crash_log_wifi_disconnect(200, 2);
  crash_log_wifi_disconnect(205, 3);
  crash_log_wifi_disconnect(205, 1);
  fake_now_us = 190000000;
  crash_log_note_restart(RESTART_WIFI_WATCHDOG, 181, 1);
  for (int i = 0; i < 30000; i++) {
    crash_log_write("test line\n", 10);
  }
  boot(ESP_RST_SW);
  crash_log_get_history(&h);
  assert(h.boots[0].boot == 2 && h.boots[0].reason == ESP_RST_SW);
  assert(h.boots[0].source == RESTART_WIFI_WATCHDOG);
  assert(h.boots[0].previous_uptime_s == 190 && h.boots[0].down_s == 181);
  assert(h.boots[0].attempts == 1 && h.boots[1].reason == ESP_RST_POWERON);
  assert(h.wifi[2].first_s == 1 && h.wifi[2].last_s == 9 &&
         h.wifi[2].count == 2 && h.wifi[2].reason == 200);
  assert(h.wifi[1].attempts == 3 && h.wifi[0].attempts == 1);
  assert(h.wifi[0].boot == 1 && h.wifi[0].reason == 205);
  boot(ESP_RST_SW);
  crash_log_get_history(&h);
  assert(h.boots[0].source == RESTART_UNKNOWN);
  assert(h.boots[1].source == RESTART_WIFI_WATCHDOG);
  crash_log_note_restart(RESTART_WIFI_SLEEP, 188, 12);
  boot(ESP_RST_DEEPSLEEP);
  crash_log_get_history(&h);
  assert(h.boots[0].source == RESTART_WIFI_SLEEP);
  crash_log_note_restart(RESTART_OTA, 0, 0);
  boot(ESP_RST_PANIC);
  crash_log_get_history(&h);
  assert(h.boots[0].source == RESTART_UNKNOWN);
  for (int i = 0; i < 20; i++) {
    crash_log_wifi_disconnect(202, 1);
    crash_log_note_restart(RESTART_WEB, 0, 0);
    boot(ESP_RST_SW);
  }
  crash_log_get_history(&h);
  assert(h.boots[0].boot == 25 && h.boots[7].boot == 18);
  assert(h.wifi[0].boot == 24 && h.wifi[15].boot == 9);
  assert(!strcmp(crash_log_source_name(h.boots[0].source), "web_restart"));
  assert(!strcmp(crash_log_source_name(255), "unknown"));
  s_ring.history_magic = 0;
  assert(boot(ESP_RST_SW).boots == 26);
  crash_log_get_history(&h);
  assert(!h.boots[1].boot && !h.wifi[0].boot);
  crash_log_note_restart(RESTART_OTA, 0, 0);
  boot(ESP_RST_POWERON);
  crash_log_get_history(&h);
  assert(h.boots[0].boot == 1 && !h.boots[0].source && !h.boots[1].boot);
  crash_log_forget_previous();
}

int main(void) {
  test_history();
  size_t len;
  crash_log_stats_t s = boot(ESP_RST_POWERON);
  assert(s.boots == 1 && s.by_reason[ESP_RST_POWERON] == 1);
  assert(!crash_log_previous(&len) && !len);
  crash_log_write("last line\n", 10);
  s = boot(ESP_RST_SW);
  assert(s.boots == 2 && s.by_reason[ESP_RST_SW] == 1 && !s.abnormal);
  assert(strcmp(crash_log_previous(&len), "last line\n") == 0 && len == 10);
  s = boot(ESP_RST_PANIC);
  assert(!crash_log_previous(&len) && !len);
  assert(s.abnormal == 1 && !s.since_abnormal &&
         s.last_abnormal == ESP_RST_PANIC);
  char bytes[CRASH_LOG_BYTES + 50];
  memset(bytes, 'x', sizeof(bytes));
  crash_log_write(bytes, sizeof(bytes));
  crash_log_write("\nkeep\n", 6);
  s = boot(ESP_RST_BROWNOUT);
  assert(s.abnormal == 2 && s.by_reason[ESP_RST_BROWNOUT] == 1);
  assert(strcmp(crash_log_previous(&len), "keep\n") == 0 && len == 5);
  s = boot(ESP_RST_SW);
  assert(s.since_abnormal == 1 && s.last_abnormal == ESP_RST_BROWNOUT);
  assert(!strcmp(crash_log_reason_name(s.last_abnormal), "brownout"));
  assert(!strcmp(crash_log_reason_name(ESP_RST_SW), "software"));
  crash_log_write("stale", 5);
  s = boot(ESP_RST_POWERON);
  assert(s.boots == 1 && !s.abnormal && !crash_log_previous(&len));
  s_ring.head = CRASH_LOG_BYTES + 1;
  s = boot(ESP_RST_TASK_WDT);
  assert(s.boots == 1 && s.abnormal == 1 && !crash_log_previous(&len));
  puts("Retained log tests passed");
}
