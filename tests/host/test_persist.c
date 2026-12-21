// The shared NVS task: registration, retry after a failed start, and polling.
#include <assert.h>
#include <setjmp.h>
#include <stdio.h>
#include <stddef.h>

typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(m)        ((void)(m), assert(!locked), locked = 1)
#define portEXIT_CRITICAL(m)         ((void)(m), assert(locked), locked = 0)
#define pdPASS                       1
#define pdMS_TO_TICKS(n)             (n)
#define ESP_LOGE(tag, ...)           ((void)(tag), errors++)
static int locked, errors, tasks, fail, sleeps, runs[5];
static jmp_buf done;
static int make(void (*fn)(void *)) {
  (void)fn;
  tasks += !fail;
  return !fail;
}
#define xTaskCreate(fn, name, stack, arg, prio, handle) make(fn)
static void vTaskDelay(int ticks) {
  assert(ticks == 2000 && !locked);
  if (sleeps++ == 3)
    longjmp(done, 1);
}
#include "../../main/persist.c"

#define CHECK(n)               \
  static void check##n(void) { \
    assert(!locked);           \
    runs[n]++;                 \
  }
CHECK(0)
CHECK(1) CHECK(2) CHECK(3) CHECK(4)

    int main(void) {
  fail = 1;
  assert(!persist_register(check0) && errors == 1 && !tasks);
  fail = 0;
  assert(persist_register(check0) && tasks == 1);
  assert(persist_register(check0) && persist_register(check1));
  assert(persist_register(check2) && persist_register(check3));
  assert(!persist_register(check4) && errors == 2);
  assert(persist_register(check3) && tasks == 1);
  if (!setjmp(done))
    persist_task(NULL);
  assert(runs[0] == 3 && runs[1] == 3 && runs[2] == 3 && runs[3] == 3);
  assert(!runs[4]);
  puts("PASS: one persist task, each check once per poll");
}
