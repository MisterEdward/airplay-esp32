#include "esp_log.h"
#include "esp_mac.h"
#include "mdns.h"
#include <pthread.h>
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
static volatile bool s_raop_classic = true;
static char pk_str[65];
#define STATUS_SUPPORTS_RELAY (1U << 11)
static bool s_relay;
#ifndef CONFIG_AIRPLAY_FORCE_V1
// RTSP, Home access updates and the web profile switches all publish the
// same record. Serialize the state change and the complete TXT replacement.
static pthread_mutex_t s_publish_lock = PTHREAD_MUTEX_INITIALIZER;
static char s_device_id[18];
static char s_psi[37];
static char s_group[64];
static bool s_group_leader;
#endif

bool mdns_airplay_get_raop_classic(void) {
  return s_raop_classic;
}

// Only signal that a known controller can use the existing authenticated
// verify path. The actual Home access policy and guest setup stay unchanged.
static bool prefer_verify;
bool mdns_fast_verify(void) {
  return __atomic_load_n(&prefer_verify, __ATOMIC_ACQUIRE);
}
static unsigned published_flags(hap_access_t a) {
  if (mdns_fast_verify() && mdns_airplay_get_home_ident() &&
      hap_pairings_count())
    return 0x404;
  return hap_access_flags(a);
}
bool mdns_airplay_relay_offered(void) {
  return __atomic_load_n(&s_relay, __ATOMIC_ACQUIRE);
}
unsigned mdns_status_flags(void) {
  return published_flags(hap_access_get()) |
         (mdns_airplay_relay_offered() ? STATUS_SUPPORTS_RELAY : 0);
}
esp_err_t mdns_set_fast_verify(bool enable) {
  bool previous = mdns_fast_verify();
  if (enable && (!mdns_airplay_get_home_ident() || !hap_pairings_count()))
    return ESP_ERR_INVALID_STATE;
  __atomic_store_n(&prefer_verify, enable, __ATOMIC_RELEASE);
  esp_err_t err = mdns_airplay_publish_access();
  if (err != ESP_OK) {
    __atomic_store_n(&prefer_verify, previous, __ATOMIC_RELEASE);
    mdns_airplay_publish_access();
  }
  return err;
}

#ifndef CONFIG_AIRPLAY_FORCE_V1
static const char *access_level(hap_access_t access) {
  return !access.enabled || !access.level ? "0" : access.level == 1 ? "1" : "2";
}
#endif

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

void mdns_airplay_get_profile(airplay_profile_t *profile) {
  if (airplay_profile_build(s_probe_mode, AIRPLAY_STOCK_FEATURES, profile)) {
    airplay_profile_build(AIRPLAY_PROFILE_STOCK, AIRPLAY_STOCK_FEATURES,
                          profile);
  }
}

const char *mdns_airplay_source_version(void) {
  airplay_profile_t profile;
  mdns_airplay_get_profile(&profile);
  return profile.srcvers;
}

// A name registers the service at boot. Later changes replace the whole
// record so no AP2-only keys survive a switch to the classic format.
static esp_err_t raop_txt_set(const char *name, mdns_txt_item_t *txt,
                              size_t count) {
  if (name)
    return mdns_service_add(name, "_raop", "_tcp", 7000, txt, count);
  return mdns_service_txt_set("_raop", "_tcp", txt, count);
}

static esp_err_t publish_raop(const char *name,
                              const airplay_profile_t *profile, bool classic) {
#ifndef CONFIG_AIRPLAY_FORCE_V1
  if (!classic) {
    char flags[16];
    snprintf(flags, sizeof(flags), "0x%X", mdns_status_flags());
    char features_str[32];
    airplay_profile_features_str(profile->features, features_str,
                                 sizeof(features_str));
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
        {"sf", flags},                  // Status flags
        {"tp", "UDP"},                  // Transport protocol
        {"vn", "65537"},                // Version number
        {"vs", profile->srcvers},
        {"vv", AIRPLAY_PROTOCOL_VERSION},
    };
    return raop_txt_set(name, raop_txt, sizeof(raop_txt) / sizeof(raop_txt[0]));
  }
#else
  (void)profile;
  (void)classic;
#endif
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
  return raop_txt_set(name, raop_txt, sizeof(raop_txt) / sizeof(raop_txt[0]));
}

#ifndef CONFIG_AIRPLAY_FORCE_V1
static esp_err_t publish_airplay(const char *name,
                                 const airplay_profile_t *profile) {
  hap_access_t access = hap_access_get();
  char features[32], fex[32], flags[16];
  airplay_profile_features_str(
      airplay_txt_features(profile->features, s_raop_classic), features,
      sizeof(features));
  bool extended = airplay_profile_fex(profile, fex, sizeof(fex)) > 0;
  bool relay = mdns_airplay_relay_offered();
  snprintf(flags, sizeof(flags), "0x%X",
           published_flags(access) | (relay ? STATUS_SUPPORTS_RELAY : 0));
  const char *pi = mdns_airplay_pairing_id();
  mdns_txt_item_t txt[] = {
      {"deviceid", s_device_id},
      {"features", features},
      {"flags", flags},
      {"model", mdns_airplay_model()},
      {"pk", pk_str},
      {"pi", pi},
      {"psi", s_psi},
      {"protovers", "1.1"},
      {"srcvers", profile->srcvers},
      {"vv", AIRPLAY_PROTOCOL_VERSION},
      {"acl", access_level(access)},
      {"gid", s_group[0] ? s_group : pi},
      {"gcgl", s_group_leader ? "1" : "0"},
      {0},
      {0}, // optional isGroupLeader and fex
  };
  size_t n = sizeof(txt) / sizeof(txt[0]) - 2;
  if (relay)
    txt[n++] = (mdns_txt_item_t){"isGroupLeader", "0"};
  if (extended)
    txt[n++] = (mdns_txt_item_t){"fex", fex};
  if (name)
    return mdns_service_add(name, "_airplay", "_tcp", 7000, txt, n);
  return mdns_service_txt_set("_airplay", "_tcp", txt, n);
}

// Caller holds s_publish_lock. Classic RAOP only depends on the model.
static esp_err_t refresh(bool model_changed) {
  airplay_profile_t profile;
  mdns_airplay_get_profile(&profile);
  esp_err_t err = publish_airplay(NULL, &profile);
  if (err == ESP_OK && (model_changed || !s_raop_classic))
    err = publish_raop(NULL, &profile, s_raop_classic);
  if (err != ESP_OK)
    ESP_LOGW(TAG, "TXT update failed: %s", esp_err_to_name(err));
  return err;
}
#endif

esp_err_t mdns_airplay_publish_access(void) {
#ifdef CONFIG_AIRPLAY_FORCE_V1
  return ESP_ERR_NOT_SUPPORTED;
#else
  pthread_mutex_lock(&s_publish_lock);
  esp_err_t err = refresh(false);
  pthread_mutex_unlock(&s_publish_lock);
  return err;
#endif
}

bool mdns_airplay_relay_ids(char group[64], char output[37]) {
#ifndef CONFIG_AIRPLAY_FORCE_V1
  pthread_mutex_lock(&s_publish_lock);
  bool ok = s_relay && s_group[0] && s_psi[0];
  strlcpy(group, s_group, 64);
  strlcpy(output, s_psi, 37);
  pthread_mutex_unlock(&s_publish_lock);
  return ok;
#else
  return false;
#endif
}

void mdns_airplay_set_relay(bool offered, const char *group, bool has_leader) {
#ifndef CONFIG_AIRPLAY_FORCE_V1
  pthread_mutex_lock(&s_publish_lock);
  const char *gid = offered && group ? group : "";
  bool leader = offered && has_leader;
  if (offered != mdns_airplay_relay_offered() ||
      strcmp(s_group, gid) || leader != s_group_leader) {
    strlcpy(s_group, gid, sizeof(s_group));
    s_group_leader = leader;
    __atomic_store_n(&s_relay, offered, __ATOMIC_RELEASE);
    refresh(false);
  }
  pthread_mutex_unlock(&s_publish_lock);
#endif
}

esp_err_t mdns_airplay_set_raop_classic(bool on) {
#ifdef CONFIG_AIRPLAY_FORCE_V1
  return on ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
#else
  pthread_mutex_lock(&s_publish_lock);
  esp_err_t err = ESP_OK;
  if (on != s_raop_classic) {
    s_raop_classic = on;
    err = refresh(true);
    if (err != ESP_OK) {
      s_raop_classic = !on;
      refresh(true);
    }
  }
  pthread_mutex_unlock(&s_publish_lock);
  return err;
#endif
}

esp_err_t mdns_airplay_set_probe(int mode) {
#ifdef CONFIG_AIRPLAY_FORCE_V1
  (void)mode;
  return ESP_ERR_NOT_SUPPORTED;
#else
  if (mode < 0 || mode >= AIRPLAY_PROFILE_COUNT)
    return ESP_ERR_INVALID_ARG;
  pthread_mutex_lock(&s_publish_lock);
  s_probe_mode = mode;
  esp_err_t err = refresh(false);
  if (err != ESP_OK) {
    s_probe_mode = AIRPLAY_PROFILE_STOCK;
    refresh(false);
  }
  pthread_mutex_unlock(&s_publish_lock);
  return err;
#endif
}

esp_err_t mdns_airplay_set_home_ident(int mode) {
#ifdef CONFIG_AIRPLAY_FORCE_V1
  (void)mode;
  return ESP_ERR_NOT_SUPPORTED;
#else
  if (mode < 0 || mode > 2)
    return ESP_ERR_INVALID_ARG;
  pthread_mutex_lock(&s_publish_lock);
  int previous = s_home_ident;
  s_home_ident = mode;
  esp_err_t err = refresh(true);
  if (err != ESP_OK) {
    s_home_ident = previous;
    refresh(true);
  }
  pthread_mutex_unlock(&s_publish_lock);
  return err;
#endif
}

void mdns_airplay_init(void) {
  char service_name[80];
  char device_name[65];
  char hostname[MDNS_HOSTNAME_MAX_LEN + 1];

  // Get device name from settings. This is the user-facing name and stays
  // UTF-8 for the service instance names below; only the hostname is
  // restricted to ASCII.
  settings_get_device_name(device_name, sizeof(device_name));
  settings_device_name_to_hostname(device_name, hostname, sizeof(hostname));

  // Get real Ed25519 public key from HAP module
  const uint8_t *pk = hap_get_public_key();
  for (int i = 0; i < 32; i++) {
    snprintf(pk_str + (size_t)i * 2, 3, "%02x", pk[i]);
  }

  airplay_profile_t profile;
  mdns_airplay_get_profile(&profile);

  // Create service name for RAOP: <mac>@<name>
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(s_pairing_id, sizeof(s_pairing_id),
           "f4b1e000-0000-4000-8000-%02x%02x%02x%02x%02x%02x", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5]);
  snprintf(service_name, sizeof(service_name), "%02X%02X%02X%02X%02X%02X@%s",
           mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], device_name);

  // Initialize mDNS
  ESP_ERROR_CHECK(mdns_init());

  // Set hostname. A bad name must not panic the device, so this is logged
  // like the service registrations below rather than ESP_ERROR_CHECK'd.
  esp_err_t err_host = mdns_hostname_set(hostname);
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
  wifi_get_mac_str(s_device_id, sizeof(s_device_id));
  // Shairport Sync 55cd3832: Home matches psi case-sensitively. Keep a
  // separate MAC-derived UUID even when home=0 hides the pairing identity.
  snprintf(s_psi, sizeof(s_psi),
           "F4B1E001-0000-4000-8000-%02X%02X%02X%02X%02X%02X", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5]);
  esp_err_t err = publish_airplay(device_name, &profile);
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
  esp_err_t err_raop = publish_raop(service_name, &profile, s_raop_classic);
  if (err_raop != ESP_OK) {
    ESP_LOGE(TAG, "Failed to add _raop._tcp service: %s",
             esp_err_to_name(err_raop));
  }
}
