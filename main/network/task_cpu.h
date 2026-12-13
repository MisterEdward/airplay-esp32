// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Requires FreeRTOS task types. The caller filters out the first snapshot
// and zero-length intervals. A deleted task's name pointer can be stale.
static inline double task_cpu_percent(const TaskStatus_t *task,
                                      const TaskStatus_t *previous,
                                      UBaseType_t count,
                                      configRUN_TIME_COUNTER_TYPE interval) {
  configRUN_TIME_COUNTER_TYPE delta = task->ulRunTimeCounter;
  for (UBaseType_t i = 0; i < count; ++i) {
    // A new task can reuse a handle but has a different task number.
    if (previous[i].xHandle == task->xHandle &&
        previous[i].xTaskNumber == task->xTaskNumber) {
      delta -= previous[i].ulRunTimeCounter;
      break;
    }
  }
  // One busy core is 100%. On S3, idle tasks included, expect about 200%.
  return 100.0 * (double)delta / (double)interval;
}
