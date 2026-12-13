// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <stdio.h>
#include <string.h>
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

int main(void) {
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
