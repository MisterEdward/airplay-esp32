// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
typedef unsigned UBaseType_t;
typedef uint64_t configRUN_TIME_COUNTER_TYPE;
typedef struct {
  unsigned xHandle, xTaskNumber;
  uint64_t ulRunTimeCounter;
} TaskStatus_t;
#include "task_cpu.h"

int main(void) {
  TaskStatus_t old[] = {{1, 7, 123}, {2, 8, UINT64_C(5000000000)}};
  TaskStatus_t task = {2, 8, UINT64_C(5000250000)};
  assert(task_cpu_percent(&task, old, 2, 1000000) == 25.0);
  task = (TaskStatus_t){2, 9, 50000}; // new task, reused handle
  assert(task_cpu_percent(&task, old, 2, 1000000) == 5.0);
  task = (TaskStatus_t){3, 7, 1000}; // same number, different handle
  assert(task_cpu_percent(&task, old, 2, 10000) == 10.0);
  assert(task_cpu_percent(old, old, 2, 10000) == 0.0);
  puts("Task CPU tests passed");
}
