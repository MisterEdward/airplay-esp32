#pragma once

#include <stdint.h>

#include "airplay_profile.h"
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
 * Mode 0 is the stock profile; probe modes are described in airplay_profile.h.
 * Updates the "features"/"ft" TXT keys and "fex" live and makes /info report
 * the same features.  While a probe mode is set, the RTSP layer logs a
 * sanitized tree of every binary-plist request body.
 */
esp_err_t mdns_airplay_set_probe(int mode);

/* Advertised model and pairing identity (TXT, /info).  Off: HomePod mini
 * model and a zero pi, as before.  On: a non-Apple model and a pi derived
 * from the MAC, for the Home app experiment.  Volatile. */
const char *mdns_airplay_model(void);
const char *mdns_airplay_pairing_id(void);
esp_err_t mdns_airplay_set_home_ident(bool on);
bool mdns_airplay_get_home_ident(void);
int mdns_airplay_probe_mode(void);
void mdns_airplay_get_profile(airplay_profile_t *profile);
const char *mdns_airplay_source_version(void);
