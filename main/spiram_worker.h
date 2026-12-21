#pragma once
#include <stdbool.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// Tasks with their stack in PSRAM on Fable, 29 KB of internal RAM in all.
// Other boards keep internal stacks. Flash operations disable the cache, so
// such a task must never use NVS, SPIFFS, OTA or esp_partition, not even to
// read, nor call esp_restart(). Audio, PTP and USB tasks stay internal for
// their latency.

// A task that never ends.
bool spiram_task_create(TaskFunction_t fn, const char *name, uint32_t depth,
                        void *arg, UBaseType_t prio, TaskHandle_t *handle);

// Repeated sessions, one at a time. fn returns when its session is over and
// must not delete the task. The PSRAM stack is kept for the next session, so
// a later start cannot fail and nothing has to free the stack of a running
// task. The caller makes sure that the previous fn is done with its state.
typedef struct {
  TaskHandle_t task;
  TaskFunction_t fn;
  void *arg;
} spiram_worker_t;

bool spiram_worker_run(spiram_worker_t *w, TaskFunction_t fn, const char *name,
                       uint32_t depth, void *arg, UBaseType_t prio);
