#pragma once
#include <stdint.h>
#define ESP_IMAGE_HEADER_MAGIC 0xE9
#define ESP_IMAGE_MAX_SEGMENTS 16
typedef struct {
  uint8_t magic, segment_count, rest[21], hash_appended;
} esp_image_header_t;
