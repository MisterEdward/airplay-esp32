#pragma once
#include <stdlib.h>
#define MALLOC_CAP_SPIRAM   1
#define MALLOC_CAP_INTERNAL 2
#define MALLOC_CAP_8BIT     4
#define heap_caps_calloc_prefer(n, size, num, ...) calloc(n, size)
#define heap_caps_calloc(n, size, ...) calloc(n, size)
