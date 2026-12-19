// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>
#ifdef ESP_PLATFORM
#include "sdkconfig.h"
#endif

// Keep the signed 16-bit input scale throughout the floating point path.
#ifdef CONFIG_FABLE_HIFI
typedef float render_sample_t;
typedef int32_t wire_sample_t;
#else
typedef int16_t render_sample_t;
typedef int16_t wire_sample_t;
#endif
