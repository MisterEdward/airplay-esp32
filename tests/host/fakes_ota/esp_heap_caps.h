#pragma once
#include <stdlib.h>
#define MALLOC_CAP_SPIRAM 1
extern int fake_no_psram;
#define heap_caps_malloc(n, caps) (fake_no_psram ? NULL : malloc(n))
#define heap_caps_free            free
