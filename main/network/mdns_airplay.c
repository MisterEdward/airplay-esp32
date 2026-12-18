#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "mdns.h"
#include <stdio.h>
#include <string.h>

#include "airplay_profile.h"
#include "hap.h"
#include "hap_pairings.h"
#include "mdns_airplay.h"
#include "rtsp_handlers.h"
#include "wifi.h"
#include "settings.h"

static const char *TAG = "mdns_airplay";

// Longest single DNS label (RFC 1035). The mDNS component caps names at
// MDNS_NAME_MAX_LEN, which is never smaller than this.
#define MDNS_HOSTNAME_MAX_LEN 63

// Feature flags are defined in rtsp_handlers.h (shared with /info handler)

// Protocol version
#ifdef CONFIG_AIRPLAY_FORCE_V1
#define AIRPLAY_PROTOCOL_VERSION "1"
#else
#define AIRPLAY_PROTOCOL_VERSION "2"
#endif
#define AIRPLAY_SOURCE_VERSION AIRPLAY_STOCK_SOURCE_VERSION

#ifndef CONFIG_AIRPLAY_FORCE_V1
static esp_err_t publish_raop(void);

static const char *access_flags(hap_access_t access) {
  return hap_access_flags(access) == 0x404 ? "0x404" : "0x4";
}
static const char *access_level(hap_access_t access) {
  return !access.enabled || !access.level ? "0" : access.level == 1 ? "1" : "2";
}
#endif

esp_err_t mdns_airplay_publish_access(void) {
#ifdef CONFIG_AIRPLAY_FORCE_V1
  return ESP_ERR_NOT_SUPPORTED;
#else
  hap_access_t access = hap_access_get();
  const char *flags = access_flags(access);
  esp_err_t err = mdns_service_txt_item_set("_airplay", "_tcp", "acl",
                                            access_level(access));
  if (err == ESP_OK)
    err = mdns_service_txt_item_set("_airplay", "_tcp", "flags", flags);
  if (err == ESP_OK)
    err = publish_raop();
  ESP_LOGI(TAG, "Home acl=%s flags=%s sf=%s -> %s", access_level(access), flags,
           flags, esp_err_to_name(err));
  return err;
#endif
}

// Metadata types advertised in the "md" txt record:
//   0 = text (track title/artist/album), 1 = artwork (cover art images),
//   2 = progress.
// When artwork is disabled, drop "1" so senders do not transmit cover art
// (which can stall the audio pipeline and cause drop-outs on realtime
// streams) while still sending text and progress metadata.
#ifdef CONFIG_ENABLE_AIRPLAY_ARTWORK
#define AIRPLAY_METADATA_TYPES "0,1,2"
#else
#define AIRPLAY_METADATA_TYPES "0,2"
#endif

// Model identifier - AudioAccessory for speaker appearance
// AppleTV3,2 = Apple TV, AudioAccessory5,1 = HomePod mini (speaker)
#define AIRPLAY_MODEL "AudioAccessory5,1"
// Home app identity (seek_mode?home=0|1|2).  0: HomePod mini model and a
// zero pi, which the Home app does not list.  1: own model and a pi derived
// from the MAC; the Home app lists it under Add Accessory.  2 (default): the
// HomePod mini model with the same pi; once added, Home shows the HomePod
// icon and Siri still plays on it (18 Dec 2026).  To add the speaker to
// Home again, switch to 1 first.
#define AIRPLAY_HOME_MODEL "Fable1,1"
#define AIRPLAY_ZERO_PI    "00000000-0000-0000-0000-000000000000"
static volatile int s_home_ident = 2;
static char s_pairing_id[37] = AIRPLAY_ZERO_PI;

const char *mdns_airplay_model(void) {
  return s_home_ident == 1 ? AIRPLAY_HOME_MODEL : AIRPLAY_MODEL;
}

const char *mdns_airplay_pairing_id(void) {
  return s_home_ident ? s_pairing_id : AIRPLAY_ZERO_PI;
}

int mdns_airplay_get_home_ident(void) {
  return s_home_ident;
}

#define AIRPLAY_STOCK_FEATURES \
  (((uint64_t)AIRPLAY_FEATURES_HI << 32) | AIRPLAY_FEATURES_LO)

// Written by the web server task, read by the RTSP task.
#ifdef CONFIG_AIRPLAY_FORCE_V1
static volatile int s_probe_mode = AIRPLAY_PROFILE_STOCK;
#else
// Receiver-chosen anchor (strt over MDC, APAP media): starts ~175 ms and
// seeks ~140 ms faster than the stock profile.  apap=0 goes back to stock.
static volatile int s_probe_mode = AIRPLAY_PROFILE_RCA;
#endif

int mdns_airplay_probe_mode(void) {
  return s_probe_mode;
}

// ftor=<hex> (volatile): extra feature bits ORed into every advertised
// features value (TXT features/ft, /info). For the Windows experiment: bit
// 23 (RSA authentication) so a legacy-only sender picks RSA, not FairPlay.
static volatile uint64_t s_feature_or;
// ftclr=<hex> (volatile): feature bits removed after the OR (bit 14
// FairPlay, to test RSA-only authentication for Windows).
static volatile uint64_t s_feature_clr;

void mdns_airplay_get_profile(airplay_profile_t *profile) {
  if (airplay_profile_build(s_probe_mode, AIRPLAY_STOCK_FEATURES, profile)) {
    airplay_profile_build(AIRPLAY_PROFILE_STOCK, AIRPLAY_STOCK_FEATURES,
                          profile);
  }
  profile->features |= s_feature_or;
  profile->features &= ~s_feature_clr;
}

uint64_t mdns_airplay_get_feature_or(void) {
  return s_feature_or;
}

const char *mdns_airplay_source_version(void) {
  airplay_profile_t profile;
  mdns_airplay_get_profile(&profile);
  return profile.srcvers;
}

#ifndef CONFIG_AIRPLAY_FORCE_V1
// raop=1 (volatile): advertise _raop._tcp like a classic AirPlay 1 receiver.
// Apple Music for Windows opens one OPTIONS and then reports the speaker
// "not compatible with this version of AMPLibraryAgent" while the RAOP
// record carries the AirPlay 2 fields (ft, pk, vv, et=3,5). _airplay._tcp,
// which iOS and macOS use for AirPlay 2, is unchanged.
static volatile bool s_raop_classic = true;
static char s_pk_str[65];

// raophost=1 (volatile): publish _raop._tcp under a second, delegated host
// name on the same IP. Apple Music for Windows rejects every service of a
// host that also advertises _airplay._tcp, while Apple devices merge the
// two records by device ID.
static volatile bool s_raop_host;
static char s_raop_hostname[MDNS_HOSTNAME_MAX_LEN + 1];
static char s_raop_instance[80];

static esp_err_t set_raop_txt(mdns_txt_item_t *txt, size_t n) {
  if (s_raop_host) {
    return mdns_service_txt_set_for_host(s_raop_instance, "_raop", "_tcp",
                                         s_raop_hostname, txt, (uint8_t)n);
  }
  return mdns_service_txt_set("_raop", "_tcp", txt, (uint8_t)n);
}

static esp_err_t publish_raop(void) {
  if (s_raop_classic) {
    mdns_txt_item_t txt[] = {
        {"am", mdns_airplay_model()},
        {"tp", "UDP"},
        {"sm", "false"},
        {"sv", "false"},
        {"ek", "1"},
        {"et", "0,1"},
        {"md", AIRPLAY_METADATA_TYPES},
        {"cn", "0,1"},
        {"ch", "2"},
        {"ss", "16"},
        {"sr", "44100"},
        {"vn", "3"},
        {"txtvers", "1"},
    };
    return set_raop_txt(txt, sizeof(txt) / sizeof(txt[0]));
  }
  airplay_profile_t profile;
  mdns_airplay_get_profile(&profile);
  char features_str[32];
  airplay_profile_features_str(profile.features, features_str,
                               sizeof(features_str));
  mdns_txt_item_t txt[] = {
      {"am", mdns_airplay_model()},
      {"cn", "0,1,2,3"},
      {"da", "true"},
      {"ek", "1"},
      {"et", "0,1,3,5"},
      {"ft", features_str},
      {"md", AIRPLAY_METADATA_TYPES},
      {"pk", s_pk_str},
      {"sf", access_flags(hap_access_get())},
      {"tp", "UDP"},
      {"vn", "65537"},
      {"vs", profile.srcvers},
      {"vv", AIRPLAY_PROTOCOL_VERSION},
  };
  return set_raop_txt(txt, sizeof(txt) / sizeof(txt[0]));
}

esp_err_t mdns_airplay_set_raop_host(bool on) {
  if (on == s_raop_host) {
    return ESP_OK;
  }
  esp_err_t err;
  if (on) {
    esp_netif_ip_info_t ip;
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!netif || esp_netif_get_ip_info(netif, &ip) != ESP_OK) {
      return ESP_ERR_INVALID_STATE;
    }
    mdns_ip_addr_t addr = {0};
    addr.addr.type = ESP_IPADDR_TYPE_V4;
    addr.addr.u_addr.ip4.addr = ip.ip.addr;
    err = mdns_delegate_hostname_add(s_raop_hostname, &addr);
    if (err == ESP_OK) {
      (void)mdns_service_remove("_raop", "_tcp");
      err = mdns_service_add_for_host(s_raop_instance, "_raop", "_tcp",
                                      s_raop_hostname, 7000, NULL, 0);
    }
  } else {
    (void)mdns_service_remove_for_host(s_raop_instance, "_raop", "_tcp",
                                       s_raop_hostname);
    (void)mdns_delegate_hostname_remove(s_raop_hostname);
    err = mdns_service_add(s_raop_instance, "_raop", "_tcp", 7000, NULL, 0);
  }
  s_raop_host = on;
  if (err == ESP_OK) {
    err = publish_raop();
  }
  ESP_LOGW(TAG, "RAOP on host %s.local: %s -> %s", s_raop_hostname,
           on ? "separate" : "main", esp_err_to_name(err));
  return err;
}

bool mdns_airplay_get_raop_host(void) {
  return s_raop_host;
}

esp_err_t mdns_airplay_set_raop_classic(bool on) {
  s_raop_classic = on;
  esp_err_t err = mdns_airplay_set_probe(s_probe_mode);
  ESP_LOGW(TAG, "RAOP record %s -> %s", on ? "classic" : "AirPlay 2",
           esp_err_to_name(err));
  return err;
}

bool mdns_airplay_get_raop_classic(void) {
  return s_raop_classic;
}

// raopid=1 (volatile): name the RAOP service after a device ID that differs
// from _airplay._tcp's deviceid (last MAC bit flipped), so a sender that
// joins the two records by ID sees a separate AirPlay 1 receiver.
static volatile bool s_raop_alt_id;
static char s_raop_device_name[65];

void mdns_airplay_raop_mac(uint8_t mac[6]) {
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  if (s_raop_alt_id) {
    mac[5] ^= 0x01;
  }
}

esp_err_t mdns_airplay_set_raop_alt_id(bool on) {
  s_raop_alt_id = on;
  uint8_t mac[6];
  mdns_airplay_raop_mac(mac);
  char name[80];
  snprintf(name, sizeof(name), "%02X%02X%02X%02X%02X%02X@%s", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5], s_raop_device_name);
  esp_err_t err = mdns_service_instance_name_set("_raop", "_tcp", name);
  ESP_LOGW(TAG, "RAOP instance %s -> %s", name, esp_err_to_name(err));
  return err;
}

bool mdns_airplay_get_raop_alt_id(void) {
  return s_raop_alt_id;
}
#endif

static esp_err_t publish_profile(int mode) {
  airplay_profile_t profile;
  if (airplay_profile_build(mode, AIRPLAY_STOCK_FEATURES, &profile)) {
    return ESP_ERR_INVALID_ARG;
  }
  profile.features |= s_feature_or;
  profile.features &= ~s_feature_clr;
  char features_str[32];
  char fex[32];
  // Windows reads the legacy features field. Modern clients also read
  // fex and /info, which continue to describe the full AirPlay 2 service.
  uint64_t legacy = profile.features;
#ifndef CONFIG_AIRPLAY_FORCE_V1
  if (s_raop_classic)
    legacy &= ~(1ULL << 9);
#endif
  airplay_profile_features_str(legacy, features_str, sizeof(features_str));
  size_t fex_len = airplay_profile_fex(&profile, fex, sizeof(fex));
  esp_err_t err =
      mdns_service_txt_item_set("_airplay", "_tcp", "features", features_str);
  if (err == ESP_OK) {
    err = mdns_service_txt_item_set("_airplay", "_tcp", "srcvers",
                                    profile.srcvers);
  }
  if (err == ESP_OK) {
    s_probe_mode = mode; // publish_raop() reads the profile
    err = publish_raop();
  }
  if (err == ESP_OK) {
    if (fex_len > 0) {
      err = mdns_service_txt_item_set("_airplay", "_tcp", "fex", fex);
    } else {
      // Absent on the stock profile; a missing key is not an error.
      (void)mdns_service_txt_item_remove("_airplay", "_tcp", "fex");
    }
  }
  ESP_LOGW(TAG, "probe profile %d: features=%s fex=%s srcvers=%s -> %s", mode,
           features_str, fex_len ? fex : "-", profile.srcvers,
           esp_err_to_name(err));
  return err;
}

esp_err_t mdns_airplay_set_feature_clr(uint64_t bits) {
  s_feature_clr = bits;
  return mdns_airplay_set_probe(s_probe_mode);
}

esp_err_t mdns_airplay_set_feature_or(uint64_t bits) {
  s_feature_or = bits;
  return mdns_airplay_set_probe(s_probe_mode);
}

esp_err_t mdns_airplay_set_probe(int mode) {
#ifdef CONFIG_AIRPLAY_FORCE_V1
  (void)mode;
  return ESP_ERR_NOT_SUPPORTED;
#else
  if (mode < 0 || mode >= AIRPLAY_PROFILE_COUNT) {
    return ESP_ERR_INVALID_ARG;
  }
  esp_err_t err = publish_profile(mode);
  if (err != ESP_OK) {
    // Never leave a half-published profile behind.
    (void)publish_profile(AIRPLAY_PROFILE_STOCK);
    s_probe_mode = AIRPLAY_PROFILE_STOCK;
    return err;
  }
  s_probe_mode = mode;
  return ESP_OK;
#endif
}

esp_err_t mdns_airplay_set_home_ident(int on) {
#ifdef CONFIG_AIRPLAY_FORCE_V1
  (void)on;
  return ESP_ERR_NOT_SUPPORTED;
#else
  s_home_ident = on;
  esp_err_t err = mdns_service_txt_item_set("_airplay", "_tcp", "model",
                                            mdns_airplay_model());
  if (err == ESP_OK) {
    err = mdns_service_txt_item_set("_airplay", "_tcp", "pi",
                                    mdns_airplay_pairing_id());
  }
  if (err == ESP_OK) {
    err = publish_raop();
  }
  ESP_LOGW(TAG, "home identity %d: model=%s pi=%s -> %s", on,
           mdns_airplay_model(), mdns_airplay_pairing_id(),
           esp_err_to_name(err));
  return err;
#endif
}

void mdns_airplay_init(void) {
  char mac_str[18];
  char device_id[18];
  char features_str[32];
  char service_name[80];
  char pk_str[65]; // 32 bytes = 64 hex chars + null
  char device_name[65];
  char hostname[MDNS_HOSTNAME_MAX_LEN + 1];

  // Get device name from settings. This is the user-facing name and stays
  // UTF-8 for the service instance names below; only the hostname is
  // restricted to ASCII.
  settings_get_device_name(device_name, sizeof(device_name));
  settings_device_name_to_hostname(device_name, hostname, sizeof(hostname));

  // Get MAC address
  wifi_get_mac_str(mac_str, sizeof(mac_str));
  strncpy(device_id, mac_str, sizeof(device_id));

  // Get real Ed25519 public key from HAP module
  const uint8_t *pk = hap_get_public_key();
  for (int i = 0; i < 32; i++) {
    snprintf(pk_str + (size_t)i * 2, 3, "%02x", pk[i]);
#ifndef CONFIG_AIRPLAY_FORCE_V1
    snprintf(s_pk_str + (size_t)i * 2, 3, "%02x", pk[i]);
#endif
  }

  // Format features as "hi,lo" hex string
  snprintf(features_str, sizeof(features_str), "0x%X,0x%X", AIRPLAY_FEATURES_LO,
           AIRPLAY_FEATURES_HI);

  // Create service name for RAOP: <mac>@<name>
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(s_pairing_id, sizeof(s_pairing_id),
           "f4b1e000-0000-4000-8000-%02x%02x%02x%02x%02x%02x", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5]);
  snprintf(service_name, sizeof(service_name), "%02X%02X%02X%02X%02X%02X@%s",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], device_name);
#ifndef CONFIG_AIRPLAY_FORCE_V1
  strlcpy(s_raop_device_name, device_name, sizeof(s_raop_device_name));
  strlcpy(s_raop_instance, service_name, sizeof(s_raop_instance));
#endif

  // Initialize mDNS
  ESP_ERROR_CHECK(mdns_init());

  // Set hostname. A bad name must not panic the device, so this is logged
  // like the service registrations below rather than ESP_ERROR_CHECK'd.
  esp_err_t err_host = mdns_hostname_set(hostname);
#ifndef CONFIG_AIRPLAY_FORCE_V1
  snprintf(s_raop_hostname, sizeof(s_raop_hostname), "%.*s-raop",
           (int)(MDNS_HOSTNAME_MAX_LEN - 5), hostname);
#endif
  if (err_host != ESP_OK) {
    ESP_LOGE(TAG, "Failed to set mDNS hostname '%s': %s", hostname,
             esp_err_to_name(err_host));
  } else {
    ESP_LOGI(TAG, "mDNS hostname: %s.local (device name: %s)", hostname,
             device_name);
  }

#ifndef CONFIG_AIRPLAY_FORCE_V1
  // ========================================
  // _airplay._tcp service (port 7000)
  // Only registered for AirPlay 2 mode
  // ========================================
  if (s_raop_classic)
    airplay_profile_features_str(AIRPLAY_STOCK_FEATURES & ~(1ULL << 9),
                                 features_str, sizeof(features_str));
  hap_access_t access = hap_access_get();
  mdns_txt_item_t airplay_txt[] = {
      {"deviceid", device_id},
      {"features", features_str},
      {"flags", access_flags(access)},
      {"model", mdns_airplay_model()},
      {"pk", pk_str},
      {"pi", mdns_airplay_pairing_id()}, // Pairing identity UUID
      {"srcvers", AIRPLAY_SOURCE_VERSION},
      {"vv", AIRPLAY_PROTOCOL_VERSION},
      {"acl", access_level(access)},
  };

  esp_err_t err =
      mdns_service_add(device_name, "_airplay", "_tcp", 7000, airplay_txt,
                       sizeof(airplay_txt) / sizeof(airplay_txt[0]));
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to add _airplay._tcp service: %s",
             esp_err_to_name(err));
  }
#endif

  // ========================================
  // _raop._tcp service (port 7000)
  // RAOP = Remote Audio Output Protocol
  // Service name format: <MAC>@<DeviceName>
  // ========================================
#ifdef CONFIG_AIRPLAY_FORCE_V1
  // AirPlay v1 (classic RAOP): match squeezelite-esp32 txt record format.
  // No features, no pk, no HAP pairing — just classic RAOP fields.
  mdns_txt_item_t raop_txt[] = {
      {"am", mdns_airplay_model()},
      {"tp", "UDP"},                  // Transport protocol
      {"sm", "false"},                // Sharing mode
      {"sv", "false"},                // Server version (unused)
      {"ek", "1"},                    // Encryption key available
      {"et", "0,1"},                  // Encryption types: none, RSA
      {"md", AIRPLAY_METADATA_TYPES}, // Metadata types
      {"cn", "0,1"},                  // Audio codecs: PCM, ALAC
      {"ch", "2"},                    // Channels
      {"ss", "16"},                   // Sample size (bits)
      {"sr", "44100"},                // Sample rate
      {"vn", "3"},                    // Version number
      {"txtvers", "1"},               // TXT record version
  };
#else
  // Dual-mode: include et=1 (RSA) so RAOP-only clients (TuneBlade, AirMusic,
  // shairtunes2, etc.) accept the advertisement, while keeping et=3,5 for
  // AirPlay 2 FairPlay/MFi-SAP. ek=1 advertises that an RSA-encrypted key
  // can be supplied via SDP rsaaeskey: at ANNOUNCE time.
  mdns_txt_item_t raop_txt[] = {
      {"am", mdns_airplay_model()},
      {"cn", "0,1,2,3"},              // Audio codecs: PCM, ALAC, AAC, AAC-ELD
      {"da", "true"},                 // Digest auth
      {"ek", "1"},                    // Encryption key available (RSA)
      {"et", "0,1,3,5"},              // Encryption types
      {"ft", features_str},           // Features (same as airplay)
      {"md", AIRPLAY_METADATA_TYPES}, // Metadata types
      {"pk", pk_str},                 // Public key
      {"sf", access_flags(access)},   // Status flags
      {"tp", "UDP"},                  // Transport protocol
      {"vn", "65537"},                // Version number
      {"vs", AIRPLAY_SOURCE_VERSION},
      {"vv", AIRPLAY_PROTOCOL_VERSION},
  };
#endif

  esp_err_t err_raop =
      mdns_service_add(service_name, "_raop", "_tcp", 7000, raop_txt,
                       sizeof(raop_txt) / sizeof(raop_txt[0]));
  if (err_raop != ESP_OK) {
    ESP_LOGE(TAG, "Failed to add _raop._tcp service: %s",
             esp_err_to_name(err_raop));
  }
#ifndef CONFIG_AIRPLAY_FORCE_V1
  // The TXT records above are the stock ones; apply the default profile.
  if (s_probe_mode != AIRPLAY_PROFILE_STOCK &&
      mdns_airplay_set_probe(s_probe_mode) != ESP_OK) {
    ESP_LOGE(TAG, "default profile %d not published, stock instead",
             s_probe_mode);
  }
#endif
}
