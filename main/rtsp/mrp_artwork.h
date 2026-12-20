// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stddef.h>
#include <stdint.h>

// Both buffers belong to the controller. Return zero to use the original.
size_t mrp_artwork_preview(uint8_t *jpeg, size_t len, uint8_t *out, size_t cap);
