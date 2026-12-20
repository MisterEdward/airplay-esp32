// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Limit decode work to the square JPEG sizes observed from Mac Music.
// DMAP sends 512 px and the Now Playing profile sends 600 px.
static inline bool mrp_preview_size(unsigned width, unsigned height) {
  return width == height && (width == 512 || width == 600);
}

// Both buffers belong to the controller. Return zero to use the original.
size_t mrp_artwork_preview(uint8_t *jpeg, size_t len, uint8_t *out, size_t cap);
