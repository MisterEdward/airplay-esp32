#pragma once
#include <stdbool.h>

// One low-priority task for every deferred NVS write. A flash write needs an
// internal stack and more of it than the timer or button tasks have.
// Each check runs about every 2 s. It decides by itself whether something is
// dirty and whether the output is quiet, and must not wait for either.
// Registering the same check again is harmless. False: nothing will be saved.
bool persist_register(void (*check)(void));
