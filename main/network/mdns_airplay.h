#pragma once

#include <stdint.h>
#include <stdbool.h>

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

/* Volatile profile. The legacy TXT field can differ from fex and /info. */
esp_err_t mdns_airplay_set_probe(int mode);

/* Volatile, enabled at boot. Disable to restore the full dual-mode TXT. */
esp_err_t mdns_airplay_set_raop_classic(bool on);
bool mdns_airplay_get_raop_classic(void);

/* Advertised model and pairing identity (TXT, /info).  0: HomePod mini
 * model and a zero pi (the Home app hides it).  1: model Fable1,1 and a pi
 * derived from the MAC; Home can add it.  2 (boot default): HomePod mini
 * model with the real pi (HomePod icon once added).  Volatile. */
const char *mdns_airplay_model(void);
const char *mdns_airplay_pairing_id(void);
esp_err_t mdns_airplay_set_home_ident(int mode);
int mdns_airplay_get_home_ident(void);
bool mdns_fast_verify(void);
unsigned mdns_status_flags(void);
esp_err_t mdns_set_fast_verify(bool enable);
int mdns_airplay_probe_mode(void);
void mdns_airplay_get_profile(airplay_profile_t *profile);
const char *mdns_airplay_source_version(void);

esp_err_t mdns_airplay_publish_access(void);

// Called at initial sender SETUP and cleared on disconnect or replacement.
bool mdns_airplay_relay_offered(void);
bool mdns_airplay_relay_ids(char group[64], char output[37]);
void mdns_airplay_set_relay(bool offered, const char *group, bool has_leader);
