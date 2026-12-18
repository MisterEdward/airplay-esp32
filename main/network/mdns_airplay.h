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
/* ftor=<hex>: extra feature bits ORed into the advertised features
 * (experiment, volatile). */
esp_err_t mdns_airplay_set_feature_or(uint64_t bits);
uint64_t mdns_airplay_get_feature_or(void);
/* ftclr=<hex>: feature bits removed from the advertised features. */
esp_err_t mdns_airplay_set_feature_clr(uint64_t bits);

/* Advertised model and pairing identity (TXT, /info).  0: HomePod mini
 * model and a zero pi (the Home app hides it).  1: model Fable1,1 and a pi
 * derived from the MAC; Home can add it.  2 (boot default): HomePod mini
 * model with the real pi (HomePod icon once added).  Volatile. */
const char *mdns_airplay_model(void);
const char *mdns_airplay_pairing_id(void);
esp_err_t mdns_airplay_set_home_ident(int mode);

/* raop=1: classic AirPlay 1 _raop._tcp record (no ft, pk, vv; et=0,1) for
 * Apple Music on Windows.  _airplay._tcp is unchanged.  Volatile. */
esp_err_t mdns_airplay_set_raop_classic(bool on);
bool mdns_airplay_get_raop_classic(void);

/* raopid=1: RAOP service named after a device ID other than _airplay's
 * deviceid.  mdns_airplay_raop_mac() gives the MAC the RAOP name uses (the
 * one an AirPlay 1 Apple-Response must contain).  Volatile. */
esp_err_t mdns_airplay_set_raop_alt_id(bool on);
bool mdns_airplay_get_raop_alt_id(void);
void mdns_airplay_raop_mac(uint8_t mac[6]);

/* raophost=1: _raop._tcp on a second host name (<host>-raop.local, same IP)
 * so Apple Music for Windows does not see it next to _airplay._tcp.
 * Volatile. */
esp_err_t mdns_airplay_set_raop_host(bool on);
bool mdns_airplay_get_raop_host(void);
int mdns_airplay_get_home_ident(void);
int mdns_airplay_probe_mode(void);
void mdns_airplay_get_profile(airplay_profile_t *profile);
const char *mdns_airplay_source_version(void);

esp_err_t mdns_airplay_publish_access(void);
