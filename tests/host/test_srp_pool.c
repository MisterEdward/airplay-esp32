// Exercise the real pool with numbered placeholders for independent sets.
#include "srp.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef void *TaskHandle_t;
typedef void *SemaphoreHandle_t;
#define pdTRUE           1
#define pdPASS           1
#define portMAX_DELAY    1000000
#define pdMS_TO_TICKS(n) (n)
#define xTaskCreate(fn, name, size, arg, prio, handle) \
  ((void)(fn), *(handle) = &locked, pdPASS)
#define xSemaphoreCreateMutex() (&locked)
#define xSemaphoreTake(m, t)    ((void)(m), assert(!locked), locked = true)
#define xSemaphoreGive(m)       ((void)(m), assert(locked), locked = false)
#define xTaskNotifyGive(t)      ((void)(t))
#define ulTaskNotifyTake(clear, ticks) ((void)(ticks), 0)

static bool locked, flush_during_fill, fail;
static int serial;

#include "../../main/hap/srp_pool.c"

esp_err_t srp_start(srp_session_t *s, const char *u, const char *p) {
  assert(!locked && !strcmp(u, POOL_USER) && !strcmp(p, POOL_PASS));
  s->state = ++serial;
  if (flush_during_fill)
    srp_pool_flush();
  return fail ? ESP_FAIL : ESP_OK;
}

static void check_clear(const void *p, size_t n) {
  const unsigned char *b = p;
  for (size_t i = 0; i < n; ++i)
    assert(b[i] == 0);
}

int main(void) {
  srp_session_t out;
  assert(!srp_pool_take(&out, POOL_USER, POOL_PASS));
  srp_pool_start();
  while (refill_one()) {
  }
  assert(serial == SRP_POOL_DEPTH && !refill_one());
  assert(!srp_pool_take(&out, POOL_USER, "other"));
  assert(!srp_pool_take(&out, "other", POOL_PASS));
  assert(srp_pool_take(&out, POOL_USER, POOL_PASS) && out.state == 1);
  check_clear(&s_spare[0], sizeof(s_spare[0]));
  assert(!refill_one());
  for (int i = 2; i <= SRP_POOL_DEPTH + 1; ++i) {
    assert(srp_pool_take(&out, POOL_USER, POOL_PASS));
    assert(out.state == i);
  }
  assert(!srp_pool_take(&out, POOL_USER, POOL_PASS));
  check_clear(s_spare, SRP_POOL_DEPTH * sizeof(*s_spare));
  fail = true;
  assert(!refill_one());
  check_clear(&s_work, sizeof(s_work));
  fail = false;
  flush_during_fill = true;
  assert(!refill_one());
  assert(!srp_pool_take(&out, POOL_USER, POOL_PASS));
  flush_during_fill = false;
  while (refill_one()) {
  }
  srp_pool_flush();
  assert(!srp_pool_take(&out, POOL_USER, POOL_PASS));
  check_clear(s_spare, SRP_POOL_DEPTH * sizeof(*s_spare));
  check_clear(&s_work, sizeof(s_work));
  assert(!locked);
  printf("PASS: single-use pairing pool depth %d\n", SRP_POOL_DEPTH);
}
