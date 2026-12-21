// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdbool.h>

// Four immediate retries cover transient loss. Afterwards the driver
// still needs time for a scan on top of this delay.
#define WIFI_FIRST_DELAYED_RETRY 5U
#define WIFI_RETRY_INTERVAL_S    3U

static inline unsigned wifi_retry_delay_s(unsigned attempt) {
  return attempt < WIFI_FIRST_DELAYED_RETRY ? 0U : WIFI_RETRY_INTERVAL_S;
}

// The watchdog restarts the board after 180 s. Offer provisioning on
// that recovery boot, including after the radio power-down fallback.
static inline bool wifi_setup_needed(bool credentials, bool recovery_boot) {
  return !credentials || recovery_boot;
}
