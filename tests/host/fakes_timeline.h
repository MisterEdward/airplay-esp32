// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>

// Exercise the production ring, replacing only the ESP and RTOS interfaces.
typedef void *SemaphoreHandle_t;
typedef int portMUX_TYPE;
typedef int esp_err_t;
typedef uint32_t TickType_t;
#define ESP_OK                       0
#define ESP_ERR_INVALID_ARG          1
#define ESP_ERR_NO_MEM               2
#define ESP_LOGW(tag, ...)           ((void)(tag))
#define ESP_LOGI(tag, ...) ((void)(tag), (void)sizeof(printf(__VA_ARGS__)))
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(lock)     ((void)(lock))
#define portEXIT_CRITICAL(lock)      ((void)(lock))
#define pdMS_TO_TICKS(t)             (t)
#define pdTRUE                       1
#define vTaskDelay(t)                ((void)(t))
#define vSemaphoreDelete(sem)        ((void)(sem))
#define xSemaphoreCreateBinary()     ((void *)1)
#define xSemaphoreGive(sem)          ((void)(sem))
#define xSemaphoreTake(sem, ticks)   ((void)(sem), (void)(ticks), 1)
