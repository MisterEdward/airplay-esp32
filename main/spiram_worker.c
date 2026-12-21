#include "spiram_worker.h"

#include "esp_heap_caps.h"
#include "freertos/idf_additions.h"
#include "sdkconfig.h"

#if defined(CONFIG_FABLE_HIFI) && defined(CONFIG_SPIRAM)
#define PSRAM_STACKS 1
#else
#define PSRAM_STACKS 0
#endif

bool spiram_task_create(TaskFunction_t fn, const char *name, uint32_t depth,
                        void *arg, UBaseType_t prio, TaskHandle_t *handle) {
#if PSRAM_STACKS
  return xTaskCreateWithCaps(fn, name, depth, arg, prio, handle,
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
#else
  return xTaskCreate(fn, name, depth, arg, prio, handle) == pdPASS;
#endif
}

static void worker_task(void *arg) {
  spiram_worker_t *w = arg;
#if PSRAM_STACKS
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    w->fn(w->arg);
  }
#else
  w->fn(w->arg);
  vTaskDelete(NULL);
#endif
}

bool spiram_worker_run(spiram_worker_t *w, TaskFunction_t fn, const char *name,
                       uint32_t depth, void *arg, UBaseType_t prio) {
  w->fn = fn;
  w->arg = arg;
#if PSRAM_STACKS
  if (!w->task &&
      !spiram_task_create(worker_task, name, depth, w, prio, &w->task)) {
    w->task = NULL;
    return false;
  }
  xTaskNotifyGive(w->task);
  return true;
#else
  return spiram_task_create(worker_task, name, depth, w, prio, &w->task);
#endif
}
