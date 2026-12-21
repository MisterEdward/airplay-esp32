#pragma once
#include "esp_err.h"
#include <stddef.h>
#include <stdint.h>
#define OTA_SIZE_UNKNOWN 0xffffffff
typedef struct {
  uint32_t size;
} esp_partition_t;
typedef int esp_ota_handle_t;
const esp_partition_t *esp_ota_get_next_update_partition(const void *from);
esp_err_t esp_ota_begin(const esp_partition_t *p, size_t n, int *handle);
esp_err_t esp_ota_write(int handle, const void *data, size_t n);
esp_err_t esp_ota_end(int handle);
esp_err_t esp_ota_abort(int handle);
esp_err_t esp_ota_set_boot_partition(const esp_partition_t *p);
