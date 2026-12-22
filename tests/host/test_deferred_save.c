// SPDX-License-Identifier: GPL-3.0-or-later
// A setting whose write fails is written later, not forgotten, and not over
// and over.
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "persist.h"

typedef int esp_err_t;
typedef uint32_t TickType_t;
enum { ESP_OK, portMAX_DELAY = -1 };
#define pdMS_TO_TICKS(ms)       (ms)
#define CHANNEL_SAVE_DELAY_MS   2000
#define PERSIST_DELAY_MS        2000
#define xSemaphoreTake(m, wait) ((void)0)
#define xSemaphoreGive(m)       ((void)0)
#define ESP_LOGI(tag, ...)      ((void)0)
static uint32_t now, writes;
static int fail;
static bool quiet = true;
static uint8_t saved;
#define xTaskGetTickCount() now
static bool output_quiet(void) {
  return quiet;
}

static bool g_channel_mode_dirty, s_dirty;
static uint8_t g_channel_mode, g_channel_fails, s_fails, s_cfg;
static TickType_t g_channel_changed, s_changed;
static esp_err_t write_value(uint8_t v) {
  writes++;
  if (fail && fail--)
    return -1;
  saved = v;
  return ESP_OK;
}
#define channel_mode_write(v) write_value(v)
#define save_locked()         write_value(s_cfg)
#include "save.inc"

static void check(void (*poll)(void), uint8_t *value, bool *dirty,
                  TickType_t *changed) {
  saved = 0;
  *value = 3, *dirty = true, *changed = now;
  fail = 2, writes = 0, quiet = false;
  for (int i = 0; i < 30; i++, now += 2000)
    poll();
  assert(writes == 0); // never while something plays
  quiet = true;
  for (int i = 0; i < 3 && saved == 0; i++, now += 2000)
    poll();
  assert(saved == 0 && *dirty);
  for (int i = 0; i < 10; i++, now += 2000)
    poll();
  assert(saved == 3 && !*dirty && writes == 3);
  // Flash that never takes it: a few tries an hour, and the value stays due.
  *value = 4, *dirty = true, *changed = now;
  fail = 1000000, writes = 0;
  for (int i = 0; i < 6 * 1800; i++, now += 2000)
    poll();
  assert(*dirty && writes > 5 && writes < 25);
  fail = 0;
  *value = 5, *changed = now;
  for (int i = 0; i < 1800; i++, now += 2000)
    poll();
  assert(saved == 5 && !*dirty);
}

int main(void) {
  now = 1000000;
  check(channel_save_check, &g_channel_mode, &g_channel_mode_dirty,
        &g_channel_changed);
  check(persist_check, &s_cfg, &s_dirty, &s_changed);
  puts("deferred saves: a failed write is retried, ever more rarely");
  return 0;
}
