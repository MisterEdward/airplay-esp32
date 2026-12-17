#pragma once

#include <stdint.h>

#include "esp_err.h"

/**
 * Initialize mDNS and advertise AirPlay 2 services
 *
 * This publishes:
 * - _airplay._tcp service (AirPlay 2)
 * - _raop._tcp service (Remote Audio Output Protocol)
 *
 * With all required TXT records for iOS to recognize the device
 */
void mdns_airplay_init(void);

/**
 * APAP/MDC discovery probe (volatile, default off, reset by any reboot).
 * Mode 0 is the stock profile; 1 and 2 are described in airplay_profile.h.
 * Updates the "features"/"ft" TXT keys and "fex" live and makes /info report
 * the same features.  While a probe mode is set, the RTSP layer logs a
 * sanitized tree of every binary-plist request body.
 */
esp_err_t mdns_airplay_set_probe(int mode);
int mdns_airplay_probe_mode(void);
uint64_t mdns_airplay_features(void);
const char *mdns_airplay_source_version(void);
