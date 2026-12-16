// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "fakes_timeline.h"
#include <netinet/in.h>
#include <stdio.h>
#include <inttypes.h>

typedef void *TaskHandle_t;
#define ESP_LOGE(tag, ...)  ((void)(tag))
#define esp_log_timestamp() ((uint32_t)(fake_now_us / 1000))
#undef xSemaphoreTake
int take_or_render(SemaphoreHandle_t sem, TickType_t ticks);
#define xSemaphoreTake(sem, ticks) take_or_render(sem, ticks)
