#pragma once
#include <stdbool.h>
#include <stdint.h>

// One low-priority task for every deferred NVS write. A flash write needs an
// internal stack and more of it than the timer or button tasks have.
// Each check runs about every 2 s. It decides by itself whether something is
// dirty and whether the output is quiet, and must not wait for either.
// Registering the same check again is harmless. False: nothing will be saved.
bool persist_register(void (*check)(void));

// How long to wait before saving: `delay_ms` after a change, doubling with
// every failed save in a row, to about half an hour from 2 s. Flash that keeps
// failing must not be worn out by retries.
static inline uint32_t persist_retry_ms(uint32_t delay_ms, uint8_t fails) {
  return delay_ms << (fails < 10 ? fails : 10);
}
