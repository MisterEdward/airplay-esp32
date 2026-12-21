#include <string.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/event_groups.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_attr.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs_flash.h"

#include "crash_log.h"
#include "wifi.h"
#include "wifi_retry.h"
#include "settings.h"

static const char *TAG = "wifi";

// Event group to signal WiFi connection
static EventGroupHandle_t s_wifi_event_group;
#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

// lwIP DHCP hostnames are limited to 31 characters plus the trailing NUL.
#define DHCP_HOSTNAME_MAX_LEN 31

static int s_retry_num = 0;
static esp_netif_t *s_sta_netif = NULL;
static esp_netif_t *s_ap_netif = NULL;
static bool s_wifi_initialized = false;
static bool s_sta_connected = false;
static bool s_has_credentials;
#if CONFIG_WIFI_PREFER_5GHZ
static bool s_bssid_set;
#endif
static esp_timer_handle_t s_retry_timer = NULL;
static volatile bool s_shutting_down = false;

// Without an IP for this long, restart.  On 2026-09-26 the board twice
// failed to rejoin after an OTA reboot (17+ min of retries) while a power
// cycle joined within seconds.
#define WIFI_WATCHDOG_S 180
static esp_timer_handle_t s_watchdog_timer = NULL;
static int64_t s_down_since_us; // start of the current outage; 0 = connected
// Survives esp_restart() (not a power cycle): set right before a watchdog
// restart so the next boot, if it fails again, escalates to a deep sleep,
// which powers the radio down like the power cycle that worked.
#define WATCHDOG_MAGIC    0x57444f47u
#define RADIO_SLEEP_MAGIC 0x5744534cu
static RTC_NOINIT_ATTR uint32_t s_watchdog_restarts;

#if CONFIG_WIFI_PREFER_5GHZ
static void wifi_select_best_ap(const char *ssid);
static void scan_and_connect_task(void *arg);
#endif

void wifi_set_hostname(const char *device_name) {
  if (!s_sta_netif || !device_name) {
    return;
  }
  char hostname[DHCP_HOSTNAME_MAX_LEN + 1];
  settings_device_name_to_hostname(device_name, hostname, sizeof(hostname));
  esp_err_t err = esp_netif_set_hostname(s_sta_netif, hostname);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to set hostname '%s': %s", hostname,
             esp_err_to_name(err));
  } else {
    ESP_LOGI(TAG, "Hostname set to: %s", hostname);
  }
}

static void connect_station(void) {
  if (s_shutting_down || !s_has_credentials || s_sta_connected)
    return;
  esp_err_t err = esp_wifi_connect();
  if (err != ESP_OK) {
    // A refused start need not produce a DISCONNECTED event.
    ESP_LOGW(TAG, "STA connect refused: %s", esp_err_to_name(err));
    esp_timer_start_once(s_retry_timer, WIFI_RETRY_INTERVAL_S * 1000000ULL);
  }
}

static void retry_timer_callback(void *arg) {
  connect_station();
}

void wifi_shutdown_for_restart(void) {
  if (!s_wifi_initialized) {
    return;
  }
  s_shutting_down = true;
  esp_timer_stop(s_retry_timer);
  if (s_watchdog_timer) {
    esp_timer_stop(s_watchdog_timer);
  }
  if (s_sta_connected) {
    // Deauthenticate now, so the AP does not hold our old association into
    // the next boot's attempts.
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(100));
  }
  esp_wifi_stop();
}

static void watchdog_callback(void *arg) {
  if (s_sta_connected || s_down_since_us == 0 ||
      !settings_has_wifi_credentials()) {
    return;
  }
  int64_t down_s = (esp_timer_get_time() - s_down_since_us) / 1000000LL;
  if (down_s < WIFI_WATCHDOG_S) {
    return;
  }
  bool again = s_watchdog_restarts == WATCHDOG_MAGIC;
  ESP_LOGW(TAG, "No WiFi for %lld s (%d attempts): %s", (long long)down_s,
           s_retry_num,
           again ? "deep sleep 1 s (radio power-down)" : "restart");
  crash_log_note_restart(again ? RESTART_WIFI_SLEEP : RESTART_WIFI_WATCHDOG,
                         (uint32_t)down_s, (uint32_t)s_retry_num);
  wifi_shutdown_for_restart();
  if (again) {
    s_watchdog_restarts = RADIO_SLEEP_MAGIC;
    esp_sleep_enable_timer_wakeup(1000000);
    esp_deep_sleep_start();
  }
  s_watchdog_restarts = WATCHDOG_MAGIC;
  esp_restart();
}

static void event_handler(void *arg, esp_event_base_t event_base,
                          int32_t event_id, void *event_data) {
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
    if (!s_has_credentials)
      return;
#if CONFIG_WIFI_PREFER_5GHZ
    // Defer scan+connect to a separate task — the blocking scan uses too
    // much stack to run inside the sys_evt event loop (2–4 KB).
    if (xTaskCreate(scan_and_connect_task, "wifi_scan", 4096, NULL, 3, NULL) ==
        pdPASS)
      return;
#endif
    connect_station();
  } else if (event_base == WIFI_EVENT &&
             event_id == WIFI_EVENT_STA_DISCONNECTED) {
    if (s_sta_connected || s_down_since_us == 0) {
      s_down_since_us = esp_timer_get_time();
    }
    s_sta_connected = false;
    if (s_shutting_down || !s_has_credentials) {
      return;
    }
    wifi_event_sta_disconnected_t *disconnected =
        (wifi_event_sta_disconnected_t *)event_data;
    ESP_LOGI(TAG, "Disconnected from AP, reason: %d", disconnected->reason);

    s_retry_num++;
    crash_log_wifi_disconnect(disconnected->reason, (uint32_t)s_retry_num);

    xEventGroupClearBits(s_wifi_event_group, WIFI_CONNECTED_BIT);
    const unsigned delay_s = wifi_retry_delay_s(s_retry_num);
    if (!delay_s) {
      connect_station();
    } else {
      if (s_retry_num == WIFI_FIRST_DELAYED_RETRY)
        xEventGroupSetBits(s_wifi_event_group, WIFI_FAIL_BIT);
      ESP_LOGI(TAG, "Scheduling retry in %u seconds", delay_s);
      esp_timer_start_once(s_retry_timer, delay_s * 1000000ULL);
    }
  } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
    ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
    const int64_t down_us =
        s_down_since_us ? esp_timer_get_time() - s_down_since_us : 0;
    ESP_LOGI(TAG, "Got IP: " IPSTR " after %lld ms, retries=%d",
             IP2STR(&event->ip_info.ip), (long long)(down_us / 1000),
             s_retry_num);
    s_sta_connected = true;
    esp_timer_stop(s_retry_timer);
    xEventGroupClearBits(s_wifi_event_group, WIFI_FAIL_BIT);
    s_retry_num = 0;
    s_down_since_us = 0;
    s_watchdog_restarts = 0;
    xEventGroupSetBits(s_wifi_event_group, WIFI_CONNECTED_BIT);

    // Disable AP mode when STA connects
    wifi_mode_t mode;
    if (esp_wifi_get_mode(&mode) == ESP_OK && mode == WIFI_MODE_APSTA) {
      ESP_LOGI(TAG, "STA connected, disabling AP mode");
      esp_wifi_set_mode(WIFI_MODE_STA);
    }
  } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_AP_START) {
    ESP_LOGI(TAG, "AP started");
  }
}

#if CONFIG_WIFI_PREFER_5GHZ
// Keep the explicit band preference on dual-band builds.
// One-shot task: scan for best AP then connect — runs outside the event loop
// to avoid overflowing the sys_evt stack.
static void scan_and_connect_task(void *arg) {
  wifi_config_t cfg;
  if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK &&
      strlen((char *)cfg.sta.ssid) > 0) {
    wifi_select_best_ap((char *)cfg.sta.ssid);
  }
  connect_station();
  vTaskDelete(NULL);
}

// Scan for the best AP matching our SSID and set its BSSID in the STA config
static void wifi_select_best_ap(const char *ssid) {
  wifi_scan_config_t scan_config = {
      .ssid = (uint8_t *)ssid,
      .bssid = NULL,
      .channel = 0,
      .show_hidden = false,
      .scan_type = WIFI_SCAN_TYPE_ACTIVE,
      .scan_time = {.active = {.min = 0,
                               .max = 0}}, // 0, 0 needed for BT co-exist
  };

  esp_err_t err = esp_wifi_scan_start(&scan_config, true);
  if (err != ESP_OK) {
    ESP_LOGW(TAG, "Best-AP scan failed: %s", esp_err_to_name(err));
    return;
  }

  uint16_t ap_count = 0;
  esp_wifi_scan_get_ap_num(&ap_count);
  if (ap_count == 0) {
    ESP_LOGW(TAG, "Best-AP scan: no APs found for SSID %s", ssid);
    esp_wifi_scan_get_ap_records(&ap_count, NULL);
    return;
  }

  wifi_ap_record_t *ap_list = malloc(sizeof(wifi_ap_record_t) * ap_count);
  if (!ap_list) {
    esp_wifi_scan_get_ap_records(&ap_count, NULL);
    return;
  }

  esp_wifi_scan_get_ap_records(&ap_count, ap_list);

  // Find AP with strongest signal
  int best_idx = 0;
  for (int i = 1; i < ap_count; i++) {
    if (ap_list[i].rssi > ap_list[best_idx].rssi) {
      best_idx = i;
    }
  }

  // Prefer the 5 GHz band when the same SSID is present on both bands.
  // 5 GHz APs use channels above 14; 2.4 GHz uses channels 1-14. Pick the
  // strongest AP in each band, then favour 5 GHz unless it is too weak and a
  // 2.4 GHz AP is available (in which case 2.4 GHz is the more reliable link).
  int best_5g = -1;
  int best_24 = -1;
  for (int i = 0; i < ap_count; i++) {
    if (ap_list[i].primary > 14) {
      if (best_5g < 0 || ap_list[i].rssi > ap_list[best_5g].rssi) {
        best_5g = i;
      }
    } else {
      if (best_24 < 0 || ap_list[i].rssi > ap_list[best_24].rssi) {
        best_24 = i;
      }
    }
  }
  if (best_5g >= 0 && (best_24 < 0 || ap_list[best_5g].rssi >=
                                          CONFIG_WIFI_PREFER_5GHZ_MIN_RSSI)) {
    best_idx = best_5g;
    ESP_LOGI(TAG, "Preferring 5 GHz AP (rssi=%d, ch=%d)", ap_list[best_5g].rssi,
             ap_list[best_5g].primary);
  } else if (best_5g >= 0) {
    ESP_LOGI(TAG, "5 GHz AP too weak (rssi=%d < %d), falling back to 2.4 GHz",
             ap_list[best_5g].rssi, CONFIG_WIFI_PREFER_5GHZ_MIN_RSSI);
    best_idx = best_24;
  }

  ESP_LOGI(TAG, "Found %d APs for SSID '%s', best: " MACSTR " (rssi=%d, ch=%d)",
           ap_count, ssid, MAC2STR(ap_list[best_idx].bssid),
           ap_list[best_idx].rssi, ap_list[best_idx].primary);

  for (int i = 0; i < ap_count; i++) {
    if (i != best_idx) {
      ESP_LOGI(TAG, "  Other AP: " MACSTR " (rssi=%d, ch=%d)",
               MAC2STR(ap_list[i].bssid), ap_list[i].rssi, ap_list[i].primary);
    }
  }

  // Set BSSID in the STA config to lock to the best AP
  wifi_config_t sta_cfg;
  esp_wifi_get_config(WIFI_IF_STA, &sta_cfg);
  memcpy(sta_cfg.sta.bssid, ap_list[best_idx].bssid, 6);
  sta_cfg.sta.bssid_set = true;
  esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
  s_bssid_set = true;

  free(ap_list);
}
#endif

static void wifi_init_base(void) {
  if (s_wifi_initialized) {
    return;
  }

  s_wifi_event_group = xEventGroupCreate();

  esp_err_t ret = esp_netif_init();
  if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
    ESP_ERROR_CHECK(ret);
  }

  // Create event loop if it doesn't exist
  ret = esp_event_loop_create_default();
  if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
    ESP_ERROR_CHECK(ret);
  }

  esp_event_handler_instance_t instance_any_id;
  esp_event_handler_instance_t instance_got_ip;
  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, &instance_any_id));
  ESP_ERROR_CHECK(esp_event_handler_instance_register(
      IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, NULL, &instance_got_ip));

  wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
  ESP_ERROR_CHECK(esp_wifi_init(&cfg));
  // settings.c owns credentials. Do not persist transient radio state.
  ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));
  ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

  // Create one-shot retry timer (no background task needed)
  const esp_timer_create_args_t timer_args = {
      .callback = retry_timer_callback,
      .name = "wifi_retry",
  };
  ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_retry_timer));

  const esp_timer_create_args_t wd_args = {
      .callback = watchdog_callback,
      .name = "wifi_wd",
  };
  ESP_ERROR_CHECK(esp_timer_create(&wd_args, &s_watchdog_timer));
  s_down_since_us = esp_timer_get_time();
  esp_timer_start_periodic(s_watchdog_timer, 10 * 1000000LL);

  s_wifi_initialized = true;
}

void wifi_init_apsta(const char *ap_ssid, const char *ap_password) {
  wifi_init_base();

  if (!s_sta_netif) {
    s_sta_netif = esp_netif_create_default_wifi_sta();
    char dev_name[65];
    settings_get_device_name(dev_name, sizeof(dev_name));
    wifi_set_hostname(dev_name);
  }

  // Configure STA
  char ssid[33] = {0};
  char password[65] = {0};
  s_has_credentials = false;

  if (settings_get_wifi_ssid(ssid, sizeof(ssid)) == ESP_OK &&
      settings_get_wifi_password(password, sizeof(password)) == ESP_OK &&
      strlen(ssid) > 0) {
    s_has_credentials = true;
  }

  wifi_config_t config = {0};
  strlcpy((char *)config.sta.ssid, ssid, sizeof(config.sta.ssid));
  strlcpy((char *)config.sta.password, password, sizeof(config.sta.password));
  config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;

#if !CONFIG_WIFI_PREFER_5GHZ
  // Let each connect scan the entire SSID, including on mesh failover.
  config.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
  config.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
#if CONFIG_ESP_WIFI_11KV_SUPPORT
  config.sta.rm_enabled = true;
  config.sta.btm_enabled = true;
#endif
#endif

  const bool recovering = s_watchdog_restarts == WATCHDOG_MAGIC ||
                          s_watchdog_restarts == RADIO_SLEEP_MAGIC;
  const bool setup = wifi_setup_needed(s_has_credentials, recovering);
  ESP_LOGI(TAG, "STA scan=%s, setup AP=%s",
           config.sta.scan_method == WIFI_ALL_CHANNEL_SCAN ? "all" : "fast",
           setup ? "on" : "off");
  if (setup && !s_ap_netif)
    s_ap_netif = esp_netif_create_default_wifi_ap();
  s_retry_num = 0;
  ESP_ERROR_CHECK(esp_wifi_set_mode(setup ? WIFI_MODE_APSTA : WIFI_MODE_STA));
  ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &config));
  if (setup) {
    // Reuse the station config storage after the driver has copied it.
    memset(&config, 0, sizeof(config));
    const char *default_ssid = ap_ssid ? ap_ssid : CONFIG_DEFAULT_AP_SSID;
    const char *default_password =
        ap_password ? ap_password : CONFIG_DEFAULT_AP_PASSWORD;

    strncpy((char *)config.ap.ssid, default_ssid, sizeof(config.ap.ssid) - 1);
    config.ap.ssid_len = strlen(default_ssid);
    config.ap.channel = 1;
    config.ap.max_connection = 4;

    if (strlen(default_password) == 0) {
      config.ap.authmode = WIFI_AUTH_OPEN;
    } else {
      strncpy((char *)config.ap.password, default_password,
              sizeof(config.ap.password) - 1);
      config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    }

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &config));
    ESP_LOGI(TAG, "Setup AP enabled: %s", default_ssid);
  }
  ESP_ERROR_CHECK(esp_wifi_start());
  if (s_has_credentials) {
    ESP_LOGI(TAG, "Connecting to WiFi: %s", ssid);
  }
}

bool wifi_wait_connected(uint32_t timeout_ms) {
  if (!s_wifi_event_group) {
    return false;
  }

  TickType_t timeout_ticks =
      timeout_ms > 0 ? pdMS_TO_TICKS(timeout_ms) : portMAX_DELAY;
  EventBits_t bits = xEventGroupWaitBits(s_wifi_event_group,
                                         WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                         pdFALSE, pdFALSE, timeout_ticks);

  if (bits & WIFI_CONNECTED_BIT) {
    return true;
  }
  if (bits & WIFI_FAIL_BIT) {
    ESP_LOGE(TAG, "Failed to connect to WiFi");
  }
  return false;
}

void wifi_get_mac_str(char *mac_str, size_t len) {
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(mac_str, len, "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1],
           mac[2], mac[3], mac[4], mac[5]);
}

bool wifi_is_connected(void) {
  return s_sta_connected;
}

esp_err_t wifi_get_ip_str(char *ip_str, size_t len) {
  if (!s_sta_netif || !ip_str || len == 0) {
    return ESP_ERR_INVALID_ARG;
  }

  esp_netif_ip_info_t ip_info;
  esp_err_t err = esp_netif_get_ip_info(s_sta_netif, &ip_info);
  if (err == ESP_OK) {
    snprintf(ip_str, len, IPSTR, IP2STR(&ip_info.ip));
  }
  return err;
}

esp_err_t wifi_scan(wifi_ap_record_t **ap_list, uint16_t *ap_count) {
  if (!ap_list || !ap_count) {
    return ESP_ERR_INVALID_ARG;
  }

  // A connected station can scan as it is. Dropping the link here cut the
  // music, lost the reply and made the scan fail against the reconnect.
  if (!s_sta_connected) {
    esp_timer_stop(s_retry_timer);
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(100));

#if CONFIG_WIFI_PREFER_5GHZ
    // Clear BSSID lock so next connect can use a fresh scan result
    if (s_bssid_set) {
      wifi_config_t sta_cfg;
      if (esp_wifi_get_config(WIFI_IF_STA, &sta_cfg) == ESP_OK) {
        memset(sta_cfg.sta.bssid, 0, sizeof(sta_cfg.sta.bssid));
        sta_cfg.sta.bssid_set = false;
        esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
      }
      s_bssid_set = false;
    }
#endif
  }

  wifi_scan_config_t scan_config = {
      .ssid = NULL,
      .bssid = NULL,
      .channel = 0,
      .show_hidden = true,
  };

  esp_err_t err = esp_wifi_scan_start(&scan_config, true);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "WiFi scan failed: %s", esp_err_to_name(err));
    return err;
  }

  uint16_t number = 0;
  err = esp_wifi_scan_get_ap_num(&number);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to get AP count: %s", esp_err_to_name(err));
    return err;
  }

  if (number == 0) {
    *ap_list = NULL;
    *ap_count = 0;
    return ESP_OK;
  }

  wifi_ap_record_t *aps = malloc(sizeof(wifi_ap_record_t) * number);
  if (!aps) {
    return ESP_ERR_NO_MEM;
  }

  err = esp_wifi_scan_get_ap_records(&number, aps);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to get AP records: %s", esp_err_to_name(err));
    free(aps);
    return err;
  }

  *ap_list = aps;
  *ap_count = number;
  return ESP_OK;
}

void wifi_stop(void) {
  if (s_wifi_initialized) {
    s_has_credentials = false;
    esp_timer_stop(s_retry_timer);
    // WiFi off on purpose (Ethernet took over): nothing for the watchdog.
    if (s_watchdog_timer) {
      esp_timer_stop(s_watchdog_timer);
      esp_timer_delete(s_watchdog_timer);
      s_watchdog_timer = NULL;
    }
    esp_wifi_stop();
    esp_wifi_deinit();
    s_wifi_initialized = false;
    s_sta_connected = false;
    s_retry_num = 0;
    if (s_wifi_event_group) {
      xEventGroupClearBits(s_wifi_event_group,
                           WIFI_CONNECTED_BIT | WIFI_FAIL_BIT);
    }
  }
}
