#include "web_server.h"

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "audio_engine_v2.h"
#include "mdc_apap.h"
#include "mdns_airplay.h"
#include "rtsp_mdc.h"
#include "esp_http_server.h"
#include "esp_system.h"
#include "esp_random.h"
#include "cJSON.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <dirent.h>

#include "esp_wifi.h"

#include "settings.h"
#include "srp.h"
#include "hap_pairings.h"
#include "led.h"
#include "wifi.h"
#include "ethernet.h"
#include "ota.h"
#include "crash_log.h"
#include "log_stream.h"
#include "device_status.h"
#include "pc_wake.h"
#if CONFIG_USB_AUDIO_SOURCE
#include "usb_audio_source.h"
#endif
#if CONFIG_USB_AUDIO_CAPTURE
#include "usb_audio_capture.h"
#endif
#include "rtsp_server.h"
#include "rtsp_send.h"
#include "rtsp_events.h"
#include "rtsp_remote.h"
#include "mrp_local.h"
#include "rtsp_relay.h"
#include "lwip/sockets.h"
#include "audio_output.h"
#include "audio_receiver.h"
#include "audio_splice.h"
#include "audio_trace.h"
#include "net_loss.h"
#include "ptp_clock.h"
#include "socket_utils.h"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
#include "task_cpu.h"
#endif

#ifdef CONFIG_AUDIO_PEQ
#include "audio_peq_store.h"
#include "listening.h"
#include <math.h>
#endif

#ifdef CONFIG_DAC_TAS58XX
#include "eq_events.h"
#include "dac_tas58xx.h"
#include "dac_tas58xx_eq.h"
#endif

#ifdef CONFIG_DAC_TAS57XX
#include "dac_tas57xx.h"
#endif

/* Sub level-trim (2.1 subwoofer) is exposed by both the TAS57xx and TAS58xx
 * drivers with the same API shape. Map to whichever is configured so the
 * /api/audio/sub endpoints work regardless of DAC. */
#if defined(CONFIG_DAC_TAS57XX)
#define DAC_HAS_SUB_OFFSET       1
#define DAC_SUB_OFFSET_MIN_DB    TAS57XX_SUB_OFFSET_MIN_DB
#define DAC_SUB_OFFSET_MAX_DB    TAS57XX_SUB_OFFSET_MAX_DB
#define dac_get_sub_offset_db()  dac_tas57xx_get_sub_offset_db()
#define dac_set_sub_offset_db(x) dac_tas57xx_set_sub_offset_db(x)
/* The trim only moves devices flagged is_sub, which is index > 0, so a
 * single-amplifier board has nothing for it to act on. */
#define dac_has_sub() (dac_tas57xx_get_device_count() > 1)
#elif defined(CONFIG_DAC_TAS58XX)
#define DAC_HAS_SUB_OFFSET       1
#define DAC_SUB_OFFSET_MIN_DB    TAS58XX_SUB_OFFSET_MIN_DB
#define DAC_SUB_OFFSET_MAX_DB    TAS58XX_SUB_OFFSET_MAX_DB
#define dac_get_sub_offset_db()  dac_tas58xx_get_sub_offset_db()
#define dac_set_sub_offset_db(x) dac_tas58xx_set_sub_offset_db(x)
/* Only dual-DAC boards have a sub, and only while the second amplifier is
 * configured as a bridged mono subwoofer rather than a bi-amp channel. A role
 * chosen but not yet restarted into does not count. */
#define dac_has_sub()                    \
  (dac_tas58xx_get_device_count() > 1 && \
   dac_tas58xx_get_active_dual_mode() == TAS58XX_DUAL_SUB)
#endif

static const char *TAG = "web_server";
static httpd_handle_t s_server = NULL;

#define SPIFFS_CHUNK_SIZE 1024

static esp_err_t serve_spiffs_file(httpd_req_t *req, const char *path,
                                   const char *content_type) {
  FILE *f = fopen(path, "r");
  if (!f) {
    ESP_LOGE(TAG, "Failed to open %s", path);
    httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "File not found");
    return ESP_FAIL;
  }
  httpd_resp_set_type(req, content_type);
  char buf[SPIFFS_CHUNK_SIZE];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
    if (httpd_resp_send_chunk(req, buf, (ssize_t)n) != ESP_OK) {
      fclose(f);
      httpd_resp_send_chunk(req, NULL, 0);
      return ESP_FAIL;
    }
  }
  fclose(f);
  httpd_resp_send_chunk(req, NULL, 0);
  return ESP_OK;
}

// API handlers
static esp_err_t root_handler(httpd_req_t *req) {
  return serve_spiffs_file(req, "/spiffs/www/index.html", "text/html");
}

static esp_err_t favicon_handler(httpd_req_t *req) {
  httpd_resp_set_status(req, "204 No Content");
  httpd_resp_send(req, NULL, 0);
  return ESP_OK;
}

static esp_err_t logs_page_handler(httpd_req_t *req) {
  return serve_spiffs_file(req, "/spiffs/www/logs.html", "text/html");
}

static esp_err_t speedtest_page_handler(httpd_req_t *req) {
  return serve_spiffs_file(req, "/spiffs/www/speedtest.html", "text/html");
}

// Tiny endpoint used by JS for RTT timing. Returns minimal body.
static esp_err_t speedtest_ping_handler(httpd_req_t *req) {
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_send(req, "ok", 2);
  return ESP_OK;
}

// Streams `bytes` octets of filler data so the browser can measure DL speed.
// Capped to avoid pathological requests starving audio.
#define SPEEDTEST_MAX_BYTES ((size_t)16 * 1024 * 1024)
#define SPEEDTEST_CHUNK     2048

static esp_err_t speedtest_download_handler(httpd_req_t *req) {
  size_t bytes = (size_t)1024 * 1024;
  char qbuf[64];
  if (httpd_req_get_url_query_str(req, qbuf, sizeof(qbuf)) == ESP_OK) {
    char val[16];
    if (httpd_query_key_value(qbuf, "bytes", val, sizeof(val)) == ESP_OK) {
      long v = strtol(val, NULL, 10);
      if (v > 0) {
        bytes = (size_t)v;
      }
    }
  }
  if (bytes > SPEEDTEST_MAX_BYTES) {
    bytes = SPEEDTEST_MAX_BYTES;
  }

  // Content is irrelevant but non-zero to thwart any compression along the
  // way. Only a speed test needs it, so it does not hold internal RAM.
  uint8_t *filler = heap_caps_malloc_prefer(
      SPEEDTEST_CHUNK, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
      MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!filler) {
    return httpd_resp_send_500(req);
  }
  for (size_t i = 0; i < SPEEDTEST_CHUNK; i++) {
    filler[i] = (uint8_t)(i * 37);
  }

  httpd_resp_set_type(req, "application/octet-stream");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");

  size_t remaining = bytes;
  while (remaining > 0) {
    ssize_t n =
        remaining < SPEEDTEST_CHUNK ? (ssize_t)remaining : SPEEDTEST_CHUNK;
    if (httpd_resp_send_chunk(req, (const char *)filler, n) != ESP_OK) {
      free(filler);
      return ESP_FAIL;
    }
    remaining -= (size_t)n;
  }
  free(filler);
  httpd_resp_send_chunk(req, NULL, 0);
  return ESP_OK;
}

// Consumes a POST body and reports how many bytes were received.
static esp_err_t speedtest_upload_handler(httpd_req_t *req) {
  size_t total = req->content_len;
  size_t got = 0;
  uint8_t buf[SPEEDTEST_CHUNK];
  while (got < total) {
    size_t want = total - got;
    if (want > sizeof(buf)) {
      want = sizeof(buf);
    }
    int r = httpd_req_recv(req, (char *)buf, want);
    if (r <= 0) {
      if (r == HTTPD_SOCK_ERR_TIMEOUT) {
        continue;
      }
      return ESP_FAIL;
    }
    got += (size_t)r;
  }
  char reply[64];
  int n = snprintf(reply, sizeof(reply), "received=%u", (unsigned)got);
  httpd_resp_set_type(req, "text/plain");
  httpd_resp_send(req, reply, n);
  return ESP_OK;
}

// Captive portal detection handlers
// These endpoints are requested by various OS to detect captive portals
static esp_err_t captive_portal_redirect(httpd_req_t *req) {
  // Redirect to the configuration page
  httpd_resp_set_status(req, "302 Found");
  httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
  httpd_resp_send(req, NULL, 0);
  return ESP_OK;
}

// Apple devices (iOS/macOS) check these
static esp_err_t captive_apple_handler(httpd_req_t *req) {
  // Apple expects specific response, redirect instead
  return captive_portal_redirect(req);
}

// Android checks this
static esp_err_t captive_android_handler(httpd_req_t *req) {
  // Android expects 204 for no captive portal, anything else triggers portal
  return captive_portal_redirect(req);
}

// Windows checks this
static esp_err_t captive_windows_handler(httpd_req_t *req) {
  return captive_portal_redirect(req);
}

static esp_err_t wifi_scan_handler(httpd_req_t *req) {
  wifi_ap_record_t *ap_list = NULL;
  uint16_t ap_count = 0;

  cJSON *json = cJSON_CreateObject();
  esp_err_t err = wifi_scan(&ap_list, &ap_count);

  if (err == ESP_OK && ap_list) {
    cJSON *networks = cJSON_CreateArray();
    for (uint16_t i = 0; i < ap_count; i++) {
      cJSON *net = cJSON_CreateObject();
      cJSON_AddStringToObject(net, "ssid", (char *)ap_list[i].ssid);
      cJSON_AddNumberToObject(net, "rssi", ap_list[i].rssi);
      cJSON_AddNumberToObject(net, "channel", ap_list[i].primary);
      cJSON_AddItemToArray(networks, net);
    }
    cJSON_AddItemToObject(json, "networks", networks);
    cJSON_AddBoolToObject(json, "success", true);
    free(ap_list);
  } else {
    cJSON_AddBoolToObject(json, "success", false);
    cJSON_AddStringToObject(json, "error", esp_err_to_name(err));
  }

  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);

  return ESP_OK;
}

static esp_err_t wifi_config_handler(httpd_req_t *req) {
  char content[512];
  int ret = httpd_req_recv(req, content, sizeof(content) - 1);
  if (ret <= 0) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  content[ret] = '\0';

  cJSON *json = cJSON_Parse(content);
  if (!json) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  cJSON *ssid_json = cJSON_GetObjectItem(json, "ssid");
  cJSON *password_json = cJSON_GetObjectItem(json, "password");

  cJSON *response = cJSON_CreateObject();
  if (ssid_json && cJSON_IsString(ssid_json)) {
    const char *ssid = cJSON_GetStringValue(ssid_json);
    const char *password = password_json && cJSON_IsString(password_json)
                               ? cJSON_GetStringValue(password_json)
                               : "";

    esp_err_t err = settings_set_wifi_credentials(ssid, password);
    if (err == ESP_OK) {
      cJSON_AddBoolToObject(response, "success", true);
      ESP_LOGI(TAG, "WiFi credentials saved. We are restarting...");
      // Schedule restart
      vTaskDelay(pdMS_TO_TICKS(1000));
      crash_log_note_restart(RESTART_WIFI_CONFIG, 0, 0);
      wifi_shutdown_for_restart();
      esp_restart();
    } else {
      cJSON_AddBoolToObject(response, "success", false);
      cJSON_AddStringToObject(response, "error", esp_err_to_name(err));
    }
  } else {
    cJSON_AddBoolToObject(response, "success", false);
    cJSON_AddStringToObject(response, "error", "Invalid SSID");
  }

  char *json_str = cJSON_Print(response);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  cJSON_Delete(response);

  return ESP_OK;
}

static esp_err_t device_name_handler(httpd_req_t *req) {
  char content[256];
  int ret = httpd_req_recv(req, content, sizeof(content) - 1);
  if (ret <= 0) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  content[ret] = '\0';

  cJSON *json = cJSON_Parse(content);
  if (!json) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  cJSON *name_json = cJSON_GetObjectItem(json, "name");
  cJSON *response = cJSON_CreateObject();

  if (name_json && cJSON_IsString(name_json)) {
    const char *name = cJSON_GetStringValue(name_json);
    esp_err_t err = settings_set_device_name(name);
    if (err == ESP_OK) {
      wifi_set_hostname(name);
      ethernet_set_hostname(name);
      cJSON_AddBoolToObject(response, "success", true);
    } else {
      cJSON_AddBoolToObject(response, "success", false);
      cJSON_AddStringToObject(response, "error", esp_err_to_name(err));
    }
  } else {
    cJSON_AddBoolToObject(response, "success", false);
    cJSON_AddStringToObject(response, "error", "Invalid name");
  }

  char *json_str = cJSON_Print(response);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  cJSON_Delete(response);

  return ESP_OK;
}

static esp_err_t led_brightness_get_handler(httpd_req_t *req) {
  cJSON *json = cJSON_CreateObject();
  cJSON_AddNumberToObject(json, "brightness", led_get_brightness());
  cJSON_AddBoolToObject(json, "success", true);
  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t led_brightness_post_handler(httpd_req_t *req) {
  char content[64];
  int ret = httpd_req_recv(req, content, sizeof(content) - 1);
  if (ret <= 0) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  content[ret] = '\0';

  cJSON *json = cJSON_Parse(content);
  if (!json) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  cJSON *response = cJSON_CreateObject();
  cJSON *val = cJSON_GetObjectItem(json, "brightness");
  if (val && cJSON_IsNumber(val)) {
    int b = (int)val->valuedouble;
    if (b < 0) {
      b = 0;
    }
    if (b > 255) {
      b = 255;
    }
    esp_err_t err = led_set_brightness((uint8_t)b);
    if (err == ESP_OK) {
      cJSON_AddBoolToObject(response, "success", true);
    } else {
      cJSON_AddBoolToObject(response, "success", false);
      cJSON_AddStringToObject(response, "error", esp_err_to_name(err));
    }
  } else {
    cJSON_AddBoolToObject(response, "success", false);
    cJSON_AddStringToObject(response, "error",
                            "Expected {\"brightness\": 0-255}");
  }

  char *json_str = cJSON_Print(response);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  cJSON_Delete(response);
  return ESP_OK;
}

/* Read a whole request body into a NUL-terminated heap buffer. httpd_req_recv()
 * can return a short read, so keep going until the declared length arrives. */
static char *recv_body(httpd_req_t *req, size_t max_len) {
  int len = req->content_len;
  if (len <= 0 || (size_t)len > max_len) {
    return NULL;
  }
  char *buf = malloc((size_t)len + 1);
  if (!buf) {
    return NULL;
  }
  int got = 0;
  while (got < len) {
    int r = httpd_req_recv(req, buf + got, (size_t)(len - got));
    if (r <= 0) {
      free(buf);
      return NULL;
    }
    got += r;
  }
  buf[len] = '\0';
  return buf;
}

/* True for a JSON number that is a whole value inside [lo, hi]. */
static bool json_int_in_range(const cJSON *v, int lo, int hi) {
  return cJSON_IsNumber(v) && v->valuedouble == (double)v->valueint &&
         v->valueint >= lo && v->valueint <= hi;
}

// Optional Mac helper. Reject delayed hints after a skip or a new cover.
static esp_err_t catalog_handler(httpd_req_t *req) {
  char *body = recv_body(req, 1024);
  cJSON *j = body ? cJSON_Parse(body) : NULL;
  free(body);
  const cJSON *seq = cJSON_GetObjectItemCaseSensitive(j, "artwork_seq");
  const cJSON *id = cJSON_GetObjectItemCaseSensitive(j, "store_id");
  const cJSON *lyrics = cJSON_GetObjectItemCaseSensitive(j, "lyrics_available");
  if (!json_int_in_range(seq, 1, INT32_MAX) || !cJSON_IsBool(lyrics) ||
      !cJSON_IsNumber(id) ||
      !(id->valuedouble >= 1 && id->valuedouble <= 9007199254740991.0) ||
      id->valuedouble != (double)(uint64_t)id->valuedouble) {
    cJSON_Delete(j);
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid hint");
  }
  bool ok = device_status_catalog(
      (uint32_t)seq->valueint,
      cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "title")),
      cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "artist")),
      cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "album")),
      (uint64_t)id->valuedouble, cJSON_IsTrue(lyrics));
  cJSON_Delete(j);
  if (!ok)
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "song mismatch");
  return httpd_resp_sendstr(req, "OK");
}

static esp_err_t channel_mode_get_handler(httpd_req_t *req) {
  cJSON *json = cJSON_CreateObject();
  cJSON_AddNumberToObject(json, "mode", audio_output_get_channel_mode());
  cJSON_AddBoolToObject(json, "locked", audio_output_channel_mode_locked());
  cJSON_AddBoolToObject(json, "dsp", audio_output_channel_mode_in_dsp());
  cJSON_AddBoolToObject(json, "success", true);
  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t channel_mode_post_handler(httpd_req_t *req) {
  char *content = recv_body(req, 128);
  if (!content) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  cJSON *json = cJSON_Parse(content);
  free(content);
  if (!json) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  cJSON *response = cJSON_CreateObject();
  cJSON *val = cJSON_GetObjectItem(json, "mode");
  if (json_int_in_range(val, AUDIO_CHANNEL_STEREO, AUDIO_CHANNEL_MONO)) {
    audio_output_set_channel_mode((audio_channel_mode_t)val->valueint);
    cJSON_AddBoolToObject(response, "success", true);
    /* Boards with two amplifiers keep stereo whatever was asked for. */
    cJSON_AddNumberToObject(response, "mode", audio_output_get_channel_mode());
    cJSON_AddBoolToObject(response, "locked",
                          audio_output_channel_mode_locked());
  } else {
    cJSON_AddBoolToObject(response, "success", false);
    cJSON_AddStringToObject(response, "error", "Expected {\"mode\": 0-3}");
  }

  char *json_str = cJSON_Print(response);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  cJSON_Delete(response);
  return ESP_OK;
}

#ifdef DAC_HAS_SUB_OFFSET
#ifdef CONFIG_DAC_TAS58XX
/* The NVS blob layout and the driver's band count are declared independently,
 * so a change to either would silently truncate or overrun the other. */
_Static_assert(SETTINGS_WAY_BANDS == TAS58XX_WAY_BANDS,
               "settings/driver per-way band count mismatch");
_Static_assert(SETTINGS_EQ_BANDS == TAS58XX_EQ_BANDS,
               "settings/driver EQ band count mismatch");

/* Both crossovers expose their EQ as 12-float curves plus the band centres
 * they currently sit on, which move whenever the crossover moves. */
static void way_add_array(cJSON *parent, const char *name,
                          const float vals[TAS58XX_WAY_BANDS], bool whole_hz) {
  cJSON *arr = cJSON_CreateArray();
  for (int i = 0; i < TAS58XX_WAY_BANDS; i++) {
    cJSON_AddItemToArray(
        arr, cJSON_CreateNumber(whole_hz ? (double)(int)(vals[i] + 0.5f)
                                         : (double)vals[i]));
  }
  cJSON_AddItemToObject(parent, name, arr);
}

static bool way_read_array(const cJSON *obj, const char *name,
                           float out[TAS58XX_WAY_BANDS]) {
  const cJSON *arr = cJSON_GetObjectItem(obj, name);
  if (!arr || !cJSON_IsArray(arr) ||
      cJSON_GetArraySize(arr) != TAS58XX_WAY_BANDS) {
    return false;
  }
  for (int i = 0; i < TAS58XX_WAY_BANDS; i++) {
    const cJSON *item = cJSON_GetArrayItem(arr, i);
    if (!cJSON_IsNumber(item)) {
      return false;
    }
    out[i] = (float)item->valuedouble;
  }
  return true;
}

static void sub_eq_add_freqs(cJSON *parent) {
  float f[TAS58XX_WAY_BANDS];
  dac_tas58xx_sub_band_freqs(TAS58XX_WAY_LOW, f);
  way_add_array(parent, "freqs_low", f, true);
  dac_tas58xx_sub_band_freqs(TAS58XX_WAY_HIGH, f);
  way_add_array(parent, "freqs_high", f, true);
}

/* The driver only relayouts and flattens the bands when the corner actually
 * moves, so hand the resulting state back rather than let the client guess. */
static void sub_eq_add_state(cJSON *parent) {
  cJSON_AddBoolToObject(parent, "eq_active", dac_tas58xx_sub_eq_active());
  sub_eq_add_freqs(parent);

  cJSON *gains = cJSON_CreateObject();
  float curve[TAS58XX_WAY_BANDS];
  dac_tas58xx_sub_eq_get_gains(TAS58XX_WAY_LOW, curve);
  way_add_array(gains, "sub", curve, false);
  dac_tas58xx_sub_eq_get_gains(TAS58XX_WAY_HIGH, curve);
  way_add_array(gains, "sat", curve, false);
  cJSON_AddItemToObject(parent, "gains", gains);
}

static esp_err_t sub_eq_persist(void) {
  float saved[2][SETTINGS_WAY_BANDS];
  dac_tas58xx_sub_eq_get_gains(TAS58XX_WAY_LOW, saved[0]);
  dac_tas58xx_sub_eq_get_gains(TAS58XX_WAY_HIGH, saved[1]);
  return settings_set_sub_eq(saved);
}
#endif /* CONFIG_DAC_TAS58XX */

static esp_err_t sub_offset_get_handler(httpd_req_t *req) {
  cJSON *json = cJSON_CreateObject();
  cJSON_AddNumberToObject(json, "offset", dac_get_sub_offset_db());
  cJSON_AddNumberToObject(json, "min", DAC_SUB_OFFSET_MIN_DB);
  cJSON_AddNumberToObject(json, "max", DAC_SUB_OFFSET_MAX_DB);
  cJSON_AddBoolToObject(json, "available", dac_has_sub());
#ifdef CONFIG_DAC_TAS58XX
  cJSON_AddNumberToObject(json, "crossover",
                          dac_tas58xx_get_sub_crossover_hz());
  cJSON_AddNumberToObject(json, "xo_min", TAS58XX_XOVER_MIN_HZ);
  cJSON_AddNumberToObject(json, "xo_max", TAS58XX_XOVER_MAX_HZ);
  cJSON_AddNumberToObject(json, "bands", TAS58XX_WAY_BANDS);
  cJSON_AddNumberToObject(json, "min_db", TAS58XX_EQ_MIN_GAIN_DB);
  cJSON_AddNumberToObject(json, "max_db", TAS58XX_EQ_MAX_GAIN_DB);
  sub_eq_add_state(json);
#endif
  cJSON_AddBoolToObject(json, "success", true);
  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t sub_offset_post_handler(httpd_req_t *req) {
  char *content = recv_body(req, 2048);
  if (!content) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
    return ESP_FAIL;
  }

  cJSON *json = cJSON_Parse(content);
  free(content);
  if (!json) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  cJSON *response = cJSON_CreateObject();
  bool handled = false;
  esp_err_t save_err = ESP_OK;

  cJSON *val = cJSON_GetObjectItem(json, "offset");
  if (val && cJSON_IsNumber(val)) {
    float off = (float)val->valuedouble;
    if (off < DAC_SUB_OFFSET_MIN_DB) {
      off = DAC_SUB_OFFSET_MIN_DB;
    }
    if (off > DAC_SUB_OFFSET_MAX_DB) {
      off = DAC_SUB_OFFSET_MAX_DB;
    }
    dac_set_sub_offset_db(off);
    settings_set_sub_offset(off);
    handled = true;
  }

#ifdef CONFIG_DAC_TAS58XX
  cJSON *xo = cJSON_GetObjectItem(json, "crossover");
  if (xo && cJSON_IsNumber(xo)) {
    float hz = (float)xo->valuedouble;
    dac_tas58xx_set_sub_crossover_hz(hz);
    settings_set_sub_crossover(dac_tas58xx_get_sub_crossover_hz());
    /* Moving the corner relayouts the bands and flattens the curves. */
    save_err = sub_eq_persist();
    handled = true;
  }

  cJSON *gains = cJSON_GetObjectItem(json, "gains");
  if (gains && cJSON_IsObject(gains)) {
    float curve[TAS58XX_WAY_BANDS];
    bool any = false;
    if (way_read_array(gains, "sub", curve)) {
      dac_tas58xx_sub_eq_set_gains(TAS58XX_WAY_LOW, curve);
      any = true;
    }
    if (way_read_array(gains, "sat", curve)) {
      dac_tas58xx_sub_eq_set_gains(TAS58XX_WAY_HIGH, curve);
      any = true;
    }
    if (any) {
      esp_err_t e = sub_eq_persist();
      if (save_err == ESP_OK) {
        save_err = e;
      }
      handled = true;
    }
  }
#endif

  if (handled && save_err != ESP_OK) {
    cJSON_AddBoolToObject(response, "success", false);
    cJSON_AddStringToObject(response, "error", "Applied but could not save");
  } else if (handled) {
    cJSON_AddBoolToObject(response, "success", true);
#ifdef CONFIG_DAC_TAS58XX
    sub_eq_add_state(response);
#endif
  } else {
    cJSON_AddBoolToObject(response, "success", false);
    cJSON_AddStringToObject(response, "error",
                            "Expected {\"offset\": dB} or {\"crossover\": Hz}");
  }

  char *json_str = cJSON_Print(response);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  cJSON_Delete(response);
  return ESP_OK;
}
#endif /* DAC_HAS_SUB_OFFSET */

#ifdef CONFIG_DAC_TAS58XX
/* Second-amplifier role on dual-DAC boards: bridged mono sub or bi-amp. */
static esp_err_t dual_mode_get_handler(httpd_req_t *req) {
  cJSON *json = cJSON_CreateObject();
  cJSON_AddNumberToObject(json, "devices", dac_tas58xx_get_device_count());
  cJSON_AddNumberToObject(json, "mode", dac_tas58xx_get_dual_mode());
  cJSON_AddBoolToObject(json, "restart_required",
                        dac_tas58xx_get_dual_mode() !=
                            dac_tas58xx_get_active_dual_mode());
  cJSON_AddBoolToObject(json, "biamp", TAS58XX_BIAMP_SUPPORTED);
  cJSON_AddBoolToObject(json, "success", true);
  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t dual_mode_post_handler(httpd_req_t *req) {
  char *content = recv_body(req, 128);
  if (!content) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }

  cJSON *json = cJSON_Parse(content);
  free(content);
  if (!json) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  cJSON *response = cJSON_CreateObject();
  cJSON *val = cJSON_GetObjectItem(json, "mode");
  if (!json_int_in_range(val, TAS58XX_DUAL_SUB, TAS58XX_DUAL_BIAMP)) {
    cJSON_AddBoolToObject(response, "success", false);
    cJSON_AddStringToObject(response, "error", "Expected {\"mode\": 0-1}");
  } else if (val->valueint == TAS58XX_DUAL_BIAMP && !TAS58XX_BIAMP_SUPPORTED) {
    cJSON_AddBoolToObject(response, "success", false);
    cJSON_AddStringToObject(response, "error", "Bi-amp is not available");
  } else {
    dac_tas58xx_set_dual_mode((tas58xx_dual_mode_t)val->valueint);
    settings_set_dual_mode((uint8_t)val->valueint);
    cJSON_AddBoolToObject(response, "success", true);
    /* PBTL is a control-port setting that can only be changed while the
     * output stage is idle, so the change lands on the next boot. */
    cJSON_AddBoolToObject(response, "restart_required", true);
  }

  char *json_str = cJSON_Print(response);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  cJSON_Delete(response);
  return ESP_OK;
}

/* Bi-amp: woofer/tweeter crossover plus a 12-band EQ per way per speaker. */
static void biamp_add_gain_array(cJSON *parent, const char *name, int dev,
                                 tas58xx_way_t way) {
  float gains[TAS58XX_WAY_BANDS];
  dac_tas58xx_biamp_get_gains(dev, way, gains);
  way_add_array(parent, name, gains, false);
}

static void biamp_add_freqs(cJSON *parent) {
  float f[TAS58XX_WAY_BANDS];
  dac_tas58xx_biamp_band_freqs(TAS58XX_WAY_LOW, f);
  way_add_array(parent, "freqs_low", f, true);
  dac_tas58xx_biamp_band_freqs(TAS58XX_WAY_HIGH, f);
  way_add_array(parent, "freqs_high", f, true);
}

/* The driver only relayouts and flattens the bands when the corner actually
 * moves, so hand the resulting state back rather than let the client guess. */
static void biamp_add_state(cJSON *parent) {
  biamp_add_freqs(parent);

  cJSON *gains = cJSON_CreateObject();
  biamp_add_gain_array(gains, "l_low", 0, TAS58XX_WAY_LOW);
  biamp_add_gain_array(gains, "l_high", 0, TAS58XX_WAY_HIGH);
  biamp_add_gain_array(gains, "r_low", 1, TAS58XX_WAY_LOW);
  biamp_add_gain_array(gains, "r_high", 1, TAS58XX_WAY_HIGH);
  cJSON_AddItemToObject(parent, "gains", gains);
}

static esp_err_t biamp_get_handler(httpd_req_t *req) {
  cJSON *json = cJSON_CreateObject();
  cJSON_AddBoolToObject(json, "active", dac_tas58xx_biamp_active());
  cJSON_AddNumberToObject(json, "crossover",
                          dac_tas58xx_get_biamp_crossover_hz());
  cJSON_AddNumberToObject(json, "xo_min", TAS58XX_BIAMP_XOVER_MIN_HZ);
  cJSON_AddNumberToObject(json, "xo_max", TAS58XX_BIAMP_XOVER_MAX_HZ);
  cJSON_AddBoolToObject(json, "swap", dac_tas58xx_get_biamp_swap());
  cJSON_AddNumberToObject(json, "bands", TAS58XX_WAY_BANDS);
  cJSON_AddNumberToObject(json, "min_db", TAS58XX_EQ_MIN_GAIN_DB);
  cJSON_AddNumberToObject(json, "max_db", TAS58XX_EQ_MAX_GAIN_DB);
  biamp_add_state(json);

  cJSON_AddBoolToObject(json, "success", true);
  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

/* Copy one "gains" member into the driver. Returns true if it was present. */
static bool biamp_apply_gain_member(const cJSON *gains, const char *name,
                                    int dev, tas58xx_way_t way) {
  float vals[TAS58XX_WAY_BANDS];
  if (!way_read_array(gains, name, vals)) {
    return false;
  }
  dac_tas58xx_biamp_set_gains(dev, way, vals);
  return true;
}

static esp_err_t biamp_persist_gains(void) {
  float saved[2][2][SETTINGS_WAY_BANDS];
  for (int spk = 0; spk < 2; spk++) {
    dac_tas58xx_biamp_get_gains(spk, TAS58XX_WAY_LOW, saved[spk][0]);
    dac_tas58xx_biamp_get_gains(spk, TAS58XX_WAY_HIGH, saved[spk][1]);
  }
  return settings_set_biamp_eq(saved);
}

static esp_err_t biamp_post_handler(httpd_req_t *req) {
  char *content = recv_body(req, 2048);
  if (!content) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
    return ESP_FAIL;
  }

  cJSON *json = cJSON_Parse(content);
  free(content);
  if (!json) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  bool handled = false;
  esp_err_t save_err = ESP_OK;
  cJSON *response = cJSON_CreateObject();

  cJSON *xo = cJSON_GetObjectItem(json, "crossover");
  if (xo && cJSON_IsNumber(xo)) {
    dac_tas58xx_set_biamp_crossover_hz((float)xo->valuedouble);
    settings_set_biamp_crossover(dac_tas58xx_get_biamp_crossover_hz());
    /* Moving the corner relayouts the bands and flattens the curves. */
    save_err = biamp_persist_gains();
    handled = true;
  }

  cJSON *swap = cJSON_GetObjectItem(json, "swap");
  if (swap && cJSON_IsBool(swap)) {
    dac_tas58xx_set_biamp_swap(cJSON_IsTrue(swap));
    settings_set_biamp_swap(dac_tas58xx_get_biamp_swap());
    handled = true;
  }

  cJSON *gains = cJSON_GetObjectItem(json, "gains");
  if (gains && cJSON_IsObject(gains)) {
    bool any = biamp_apply_gain_member(gains, "l_low", 0, TAS58XX_WAY_LOW);
    any |= biamp_apply_gain_member(gains, "l_high", 0, TAS58XX_WAY_HIGH);
    any |= biamp_apply_gain_member(gains, "r_low", 1, TAS58XX_WAY_LOW);
    any |= biamp_apply_gain_member(gains, "r_high", 1, TAS58XX_WAY_HIGH);
    if (any) {
      esp_err_t e = biamp_persist_gains();
      if (save_err == ESP_OK) {
        save_err = e;
      }
      handled = true;
    }
  }

  if (handled && save_err != ESP_OK) {
    cJSON_AddBoolToObject(response, "success", false);
    cJSON_AddStringToObject(response, "error", "Applied but could not save");
  } else if (handled) {
    cJSON_AddBoolToObject(response, "success", true);
    /* Band centres track the crossover, so hand the new layout back. */
    biamp_add_state(response);
  } else {
    cJSON_AddBoolToObject(response, "success", false);
    cJSON_AddStringToObject(
        response, "error", "Expected \"crossover\", \"swap\" and/or \"gains\"");
  }

  char *json_str = cJSON_Print(response);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  cJSON_Delete(response);
  return ESP_OK;
}
#endif /* CONFIG_DAC_TAS58XX */

// A shortage of sockets or memory right after a failed upload may pass.
static bool resume_airplay(void) {
  for (int i = 0; i < 5; i++) {
    if (i) {
      vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (rtsp_server_start() == ESP_OK || rtsp_server_is_running()) {
      return true;
    }
  }
  return false;
}

static esp_err_t ota_update_handler(httpd_req_t *req) {
  if (req->content_len == 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "No firmware uploaded");
    return ESP_FAIL;
  }

  if (!ota_size_fits(req->content_len)) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                        "File size does not fit the firmware partition");
    return ESP_FAIL;
  }

  // Stop AirPlay to free resources during OTA
  const bool airplay = rtsp_server_is_running();
  ESP_LOGI(TAG, "Stopping AirPlay for OTA update");
  rtsp_server_stop();

  esp_err_t err = ota_start_from_http(req);

  if (err != ESP_OK) {
    // The running firmware is untouched, so AirPlay comes back. A reboot is
    // the fallback, since the speaker would stay deaf without it.
    const bool back = !airplay || resume_airplay();
    ESP_LOGE(TAG, "OTA failed: %s, AirPlay %s", esp_err_to_name(err),
             back ? "resumed" : "did not resume, rebooting");
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        esp_err_to_name(err));
    if (!back) {
      vTaskDelay(pdMS_TO_TICKS(500));
      crash_log_note_restart(RESTART_OTA, 0, 0);
      wifi_shutdown_for_restart();
      esp_restart();
    }
    return ESP_FAIL;
  }

  // Send response before restarting
  httpd_resp_sendstr(req, "Firmware update complete, rebooting now!\n");
  vTaskDelay(pdMS_TO_TICKS(500));
  crash_log_note_restart(RESTART_OTA, 0, 0);
  wifi_shutdown_for_restart();
  esp_restart();

  return ESP_OK;
}

// FreeRTOS task table: name, state, priority, core, stack high-water mark.
// The state column is the point: a task that should be idle in recv() but
// shows Blocked on something else, or Ready/Running while it ought to be
// waiting, tells where a hang lives without a debugger.
static esp_err_t tasks_handler(httpd_req_t *req) {
  UBaseType_t n = uxTaskGetNumberOfTasks();
  TaskStatus_t *tab = calloc(n + 4, sizeof(TaskStatus_t));
  if (!tab) {
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no mem");
    return ESP_FAIL;
  }
  configRUN_TIME_COUNTER_TYPE total = 0;
  n = uxTaskGetSystemState(tab, n + 4, &total);
  if (n == 0) {
    free(tab);
    httpd_resp_set_status(req, "503 Service Unavailable");
    httpd_resp_sendstr(req, "Task table changed; retry");
    return ESP_FAIL;
  }
  cJSON *root = cJSON_CreateObject();
  cJSON *arr = cJSON_CreateArray();
  if (!root || !arr) {
    cJSON_Delete(root);
    cJSON_Delete(arr);
    free(tab);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no mem");
    return ESP_FAIL;
  }
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
  // HTTP handlers run serially. Keep the last successful table; only handle,
  // task number and counters are read later (task-name pointers may expire).
  static TaskStatus_t *previous;
  static UBaseType_t previous_n;
  static configRUN_TIME_COUNTER_TYPE previous_total;
  configRUN_TIME_COUNTER_TYPE interval = total - previous_total;
  bool sampled = previous != NULL && interval > 0;
  cJSON_AddBoolToObject(root, "cpu_sample_valid", sampled);
  cJSON_AddNumberToObject(root, "cpu_cores", configNUMBER_OF_CORES);
  if (sampled) {
    cJSON_AddNumberToObject(root, "cpu_interval_us", (double)interval);
  } else {
    cJSON_AddNullToObject(root, "cpu_interval_us");
  }
#else
  cJSON_AddBoolToObject(root, "cpu_sample_valid", false);
#endif
  static const char *const states[] = {"running",   "ready",   "blocked",
                                       "suspended", "deleted", "invalid"};
  for (UBaseType_t i = 0; i < n; i++) {
    cJSON *t = cJSON_CreateObject();
    cJSON_AddStringToObject(t, "name", tab[i].pcTaskName);
    unsigned st = (unsigned)tab[i].eCurrentState;
    cJSON_AddStringToObject(t, "state", st < 6 ? states[st] : "?");
    cJSON_AddNumberToObject(t, "prio", (double)tab[i].uxCurrentPriority);
#if CONFIG_FREERTOS_VTASKLIST_INCLUDE_COREID
    cJSON_AddNumberToObject(t, "core", (double)(int)tab[i].xCoreID);
#endif
    cJSON_AddNumberToObject(t, "stack_free",
                            (double)tab[i].usStackHighWaterMark);
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
    cJSON_AddNumberToObject(t, "runtime_us", (double)tab[i].ulRunTimeCounter);
    if (sampled) {
      cJSON_AddNumberToObject(
          t, "cpu_percent",
          task_cpu_percent(&tab[i], previous, previous_n, interval));
    } else {
      cJSON_AddNullToObject(t, "cpu_percent");
    }
#endif
    cJSON_AddItemToArray(arr, t);
  }
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
  free(previous);
  previous = tab;
  previous_n = n;
  previous_total = total;
#else
  free(tab);
#endif
  cJSON_AddItemToObject(root, "tasks", arr);
  cJSON_AddNumberToObject(root, "uptime_s",
                          (double)(esp_timer_get_time() / 1000000LL));
  char *out = cJSON_PrintUnformatted(root);
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
  free(out);
  cJSON_Delete(root);
  return ESP_OK;
}

static void append_retained_history(cJSON *boots) {
  crash_history_t history;
  crash_log_get_history(&history);
  cJSON *recent = cJSON_AddArrayToObject(boots, "recent");
  cJSON *wifi = cJSON_AddArrayToObject(boots, "wifi_disconnects");
  if (!recent || !wifi) {
    return;
  }
  for (size_t i = 0; i < CRASH_BOOT_HISTORY && history.boots[i].boot; ++i) {
    const retained_boot_t *b = &history.boots[i];
    cJSON *entry = cJSON_CreateObject();
    if (!entry) {
      return;
    }
    cJSON_AddItemToArray(recent, entry);
    cJSON_AddNumberToObject(entry, "boot", b->boot);
    cJSON_AddStringToObject(entry, "reset", crash_log_reason_name(b->reason));
    cJSON_AddStringToObject(entry, "initiator",
                            crash_log_source_name(b->source));
    if (b->source) {
      cJSON_AddNumberToObject(entry, "previous_uptime_s", b->previous_uptime_s);
    }
    if (b->source == RESTART_WIFI_WATCHDOG || b->source == RESTART_WIFI_SLEEP) {
      cJSON_AddNumberToObject(entry, "down_s", b->down_s);
      cJSON_AddNumberToObject(entry, "attempts", b->attempts);
    }
  }
  for (size_t i = 0; i < CRASH_WIFI_HISTORY && history.wifi[i].boot; ++i) {
    const retained_wifi_t *w = &history.wifi[i];
    cJSON *entry = cJSON_CreateObject();
    if (!entry) {
      return;
    }
    cJSON_AddItemToArray(wifi, entry);
    cJSON_AddNumberToObject(entry, "boot", w->boot);
    cJSON_AddNumberToObject(entry, "reason", w->reason);
    cJSON_AddNumberToObject(entry, "first_s", w->first_s);
    cJSON_AddNumberToObject(entry, "last_s", w->last_s);
    cJSON_AddNumberToObject(entry, "count", w->count);
    cJSON_AddNumberToObject(entry, "attempts", w->attempts);
  }
}

static esp_err_t system_info_handler(httpd_req_t *req) {
  cJSON *json = cJSON_CreateObject();
  cJSON *info = cJSON_CreateObject();

  char ip_str[16] = {0};
  char mac_str[18] = {0};
  char device_name[65] = {0};
  bool wifi_connected = wifi_is_connected();
  bool eth_connected = ethernet_is_connected();

  // Show IP and MAC for the active interface
  if (eth_connected) {
    ethernet_get_ip_str(ip_str, sizeof(ip_str));
    ethernet_get_mac_str(mac_str, sizeof(mac_str));
  } else {
    wifi_get_ip_str(ip_str, sizeof(ip_str));
    wifi_get_mac_str(mac_str, sizeof(mac_str));
  }
  settings_get_device_name(device_name, sizeof(device_name));

  cJSON_AddStringToObject(info, "ip", ip_str);
  cJSON_AddStringToObject(info, "mac", mac_str);
  cJSON_AddStringToObject(info, "device_name", device_name);
  cJSON_AddBoolToObject(info, "wifi_connected", wifi_connected);
  cJSON_AddBoolToObject(info, "eth_connected", eth_connected);
  cJSON_AddNumberToObject(info, "free_heap", esp_get_free_heap_size());

  // WiFi link diagnostics (only meaningful when associated as STA)
  if (wifi_connected) {
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
      char ssid_buf[33];
      size_t slen = strnlen((const char *)ap.ssid, sizeof(ap.ssid));
      if (slen > sizeof(ssid_buf) - 1) {
        slen = sizeof(ssid_buf) - 1;
      }
      memcpy(ssid_buf, ap.ssid, slen);
      ssid_buf[slen] = '\0';
      char bssid_buf[18];
      snprintf(bssid_buf, sizeof(bssid_buf), "%02x:%02x:%02x:%02x:%02x:%02x",
               ap.bssid[0], ap.bssid[1], ap.bssid[2], ap.bssid[3], ap.bssid[4],
               ap.bssid[5]);
      const char *phy = "?";
      if (ap.phy_11n) {
        phy = "11n";
      } else if (ap.phy_11g) {
        phy = "11g";
      } else if (ap.phy_11b) {
        phy = "11b";
      } else if (ap.phy_lr) {
        phy = "LR";
      }
      cJSON_AddStringToObject(info, "wifi_ssid", ssid_buf);
      cJSON_AddStringToObject(info, "wifi_bssid", bssid_buf);
      cJSON_AddNumberToObject(info, "wifi_rssi", ap.rssi);
      cJSON_AddNumberToObject(info, "wifi_channel", ap.primary);
      cJSON_AddStringToObject(info, "wifi_phy", phy);
    }
  }
  const esp_app_desc_t *app_desc = esp_app_get_description();
  cJSON_AddStringToObject(info, "firmware_version", app_desc->version);
  cJSON_AddStringToObject(info, "reset_reason",
                          crash_log_reason_name((int)esp_reset_reason()));

  /* One reset reason only ever describes the last boot.  A board that is
   * browning out under load looks exactly like a board that rebooted once,
   * until someone watches it for ten minutes — so publish the tally too. */
  crash_log_stats_t boots;
  crash_log_get_stats(&boots);
  cJSON *bootj = cJSON_CreateObject();
  cJSON_AddNumberToObject(bootj, "total", boots.boots);
  cJSON_AddNumberToObject(bootj, "abnormal", boots.abnormal);
  cJSON_AddNumberToObject(bootj, "since_abnormal", boots.since_abnormal);
  cJSON_AddStringToObject(bootj, "last_abnormal",
                          boots.last_abnormal
                              ? crash_log_reason_name(boots.last_abnormal)
                              : "none");
  cJSON *byreason = cJSON_CreateObject();
  for (int r = 0; r < CRASH_LOG_REASONS; r++) {
    if (boots.by_reason[r]) {
      cJSON_AddNumberToObject(byreason, crash_log_reason_name(r),
                              boots.by_reason[r]);
    }
  }
  cJSON_AddItemToObject(bootj, "by_reason", byreason);
  append_retained_history(bootj);
  cJSON_AddItemToObject(info, "boots", bootj);
  cJSON_AddNumberToObject(info, "uptime_s",
                          (double)(esp_timer_get_time() / 1000000));
#ifdef CONFIG_DAC_TAS58XX
  cJSON_AddBoolToObject(info, "eq_supported", true);
#else
  cJSON_AddBoolToObject(info, "eq_supported", false);
#endif
#ifdef DAC_HAS_SUB_OFFSET
  cJSON_AddBoolToObject(info, "sub_supported", dac_has_sub());
#else
  cJSON_AddBoolToObject(info, "sub_supported", false);
#endif
#ifdef CONFIG_DAC_TAS58XX
  cJSON_AddBoolToObject(info, "dual_supported", true);
#else
  cJSON_AddBoolToObject(info, "dual_supported", false);
#endif

  cJSON_AddItemToObject(json, "info", info);
  cJSON_AddBoolToObject(json, "success", true);

  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);

  return ESP_OK;
}

// GET /api/debug/ptp_trace: [ms, raw_us, filtered_us] per Sync since the
// last filter reset.
static esp_err_t ptp_trace_handler(httpd_req_t *req) {
  const ptp_trace_t *t = ptp_clock_trace();
  char buf[1024];
  uint32_t n = t ? __atomic_load_n(&t->count, __ATOMIC_ACQUIRE) : 0;
  httpd_resp_set_type(req, "application/json");
  size_t used = snprintf(buf, sizeof(buf), "{\"start_ms\":%lld,\"samples\":[",
                         t ? (long long)(t->start_us / 1000) : 0LL);
  for (uint32_t i = 0; i < n; i++) {
    if (sizeof(buf) - used < 48) {
      if (httpd_resp_send_chunk(req, buf, used) != ESP_OK)
        return ESP_FAIL;
      used = 0;
    }
    used += snprintf(buf + used, sizeof(buf) - used, "%s[%d,%d,%d]",
                     i ? "," : "", (int)t->at[i].ms, (int)t->at[i].raw_us,
                     (int)t->at[i].filtered_us);
  }
  if (httpd_resp_send_chunk(req, buf, used) != ESP_OK ||
      httpd_resp_send_chunk(req, "]}", 2) != ESP_OK)
    return ESP_FAIL;
  return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t dropouts_handler(httpd_req_t *req) {
  // Stream bounded chunks. Never hold the trace lock during HTTP I/O.
  audio_trace_status_t s;
  audio_trace_status(&s);
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_type(req, "application/json");
  // The HTTP task serializes handlers. A volatile boot token lets the UI
  // distinguish reused event IDs without writing to flash.
  static uint32_t boot;
  if (!boot)
    boot = esp_random() | 1U;
  char buf[1024];
  size_t used =
      snprintf(buf, sizeof(buf),
               "{\"boot\":%u,\"uptime_ms\":%lld,\"total\":%u,"
               "\"capacity\":%u,\"events\":[",
               (unsigned)boot, (long long)(esp_timer_get_time() / 1000),
               (unsigned)s.dropouts, AUDIO_DROPOUT_CAPACITY);
  for (uint32_t id = s.dropouts; id; --id) {
    audio_dropout_t entry;
    bool ongoing;
    if (!audio_trace_dropout(id, &entry, &ongoing))
      break;
    if (sizeof(buf) - used < 416) {
      if (httpd_resp_send_chunk(req, buf, used) != ESP_OK)
        return ESP_FAIL;
      used = 0;
    }
    // cause is a fixed token from audio_gap_cause().
    int n = snprintf(buf + used, sizeof(buf) - used,
                     "%s{\"id\":%u,\"start_ms\":%lld,\"duration_ms\":%u,"
                     "\"cause\":\"%s\",\"ongoing\":%s,\"resumed\":%s,"
                     "\"sid\":%u,\"epoch\":%u,\"transport\":\"%s\","
                     "\"blocks\":%u,\"packet_ms\":%d,\"decode_ms\":%d,"
                     "\"ptp_ms\":%d,\"attempts\":%u,\"retry\":\"%s\"}",
                     id == s.dropouts ? "" : ",", (unsigned)id,
                     (long long)entry.start_ms, (unsigned)entry.duration_ms,
                     entry.cause, ongoing ? "true" : "false",
                     entry.resumed ? "true" : "false", (unsigned)entry.sid,
                     (unsigned)entry.epoch, entry.tcp ? "TCP" : "UDP",
                     (unsigned)entry.blocks, entry.packet_ms, entry.decode_ms,
                     entry.ptp_ms, (unsigned)entry.attempts,
                     !entry.attempts   ? ""
                     : entry.ptp_retry ? "ptp"
                                       : "ntp");
    if (n < 0 || (size_t)n >= sizeof(buf) - used)
      return ESP_FAIL;
    used += n;
  }
  if (httpd_resp_send_chunk(req, buf, used) != ESP_OK ||
      httpd_resp_send_chunk(req, "]}", 2) != ESP_OK)
    return ESP_FAIL;
  return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t status_handler(httpd_req_t *req) {
  cJSON *json = device_status_build_json();
  char *json_str = cJSON_PrintUnformatted(json);
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t artwork_handler(httpd_req_t *req) {
  uint8_t *image = NULL;
  size_t len = 0;
  int format = 0;
  if (!device_status_copy_artwork(&image, &len, &format) || !image) {
    httpd_resp_set_status(req, "404 Not Found");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
  }
  httpd_resp_set_type(req, format == METADATA_ARTWORK_PNG ? "image/png"
                                                          : "image/jpeg");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  esp_err_t err = httpd_resp_send(req, (const char *)image, len);
  heap_caps_free(image);
  return err;
}

// Named-track seek prevents a late lyric tap from seeking in the next song.
static bool remote_track_matches(const cJSON *j, double seconds) {
  rtsp_metadata_t m;
  uint32_t seq;
  mrp_progress_t progress;
  const char *title =
      cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "title"));
  const char *artist =
      cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "artist"));
  const char *album =
      cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(j, "album"));
  return title && *title && artist && album &&
         device_status_metadata(&m, &seq, &progress) && seconds >= 0 &&
         seconds < m.duration_secs && !strcmp(title, m.title) &&
         !strcmp(artist, m.artist) && !strcmp(album, m.album);
}

static esp_err_t remote_adjust(httpd_req_t *req, bool seek) {
  char type[64];
  if (httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) !=
          ESP_OK ||
      strcasecmp(type, "application/json"))
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Expected JSON");
  char *body = recv_body(req, 2048);
  cJSON *j = body ? cJSON_ParseWithOpts(body, NULL, true) : NULL;
  free(body);
  const cJSON *sid = cJSON_GetObjectItemCaseSensitive(j, "sid");
  const cJSON *value = cJSON_GetObjectItemCaseSensitive(j, "value");
  rtsp_session_info_t session;
  if (!json_int_in_range(sid, 1, INT32_MAX) || !cJSON_IsNumber(value) ||
      !isfinite(value->valuedouble) ||
      !rtsp_server_get_session_info(&session) || !session.stream_active ||
      session.sid != (uint32_t)sid->valueint ||
      !(seek ? remote_track_matches(j, value->valuedouble)
             : json_int_in_range(value, 0, 100))) {
    cJSON_Delete(j);
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                               "Invalid or stale control");
  }
  double target = value->valuedouble;
  cJSON_Delete(j);
  // Match the native controller's local ramp and per-sender volume scale.
  bool ok = seek ? rtsp_remote_seek(session.sid, target)
                 : rtsp_server_set_controller_volume(
                       session.sid, ((float)target - 100.f) * .3f);
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_sendstr(req,
                            ok ? "{\"success\":true}" : "{\"success\":false}");
}

// POST /api/remote?cmd=playpause|play|pause|next|prev|seek|volume
// Sends a MediaRemote command to the AirPlay 2 sender over the event channel.
// Blocks for the sender's answer (at most ~1 s).
static esp_err_t remote_handler(httpd_req_t *req) {
  static const struct {
    const char *name;
    unsigned cmd;
  } cmds[] = {{"play", RTSP_REMOTE_CMD_PLAY},
              {"pause", RTSP_REMOTE_CMD_PAUSE},
              {"playpause", RTSP_REMOTE_CMD_PLAY_PAUSE},
              {"next", RTSP_REMOTE_CMD_NEXT},
              {"prev", RTSP_REMOTE_CMD_PREVIOUS}};
  char query[48] = {0}, name[16] = {0};
  int cmd = -1;
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
      httpd_query_key_value(query, "cmd", name, sizeof(name)) == ESP_OK) {
    if (!strcmp(name, "seek") || !strcmp(name, "volume"))
      return remote_adjust(req, !strcmp(name, "seek"));
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
      if (strcmp(name, cmds[i].name) == 0) {
        cmd = (int)cmds[i].cmd;
      }
    }
  }
  if (cmd < 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Unknown remote command");
    return ESP_FAIL;
  }
  bool ready = rtsp_remote_ready();
  bool sent = ready && rtsp_remote_send_command((unsigned)cmd);
  cJSON *json = cJSON_CreateObject();
  cJSON_AddBoolToObject(json, "success", sent);
  if (!sent) {
    cJSON_AddStringToObject(json, "error",
                            ready ? "The sender did not accept the command"
                                  : "No AirPlay 2 event channel");
  }
  char *json_str = cJSON_PrintUnformatted(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t pc_wake_handler(httpd_req_t *req) {
  pc_wake_result_t r;
  esp_err_t err = pc_wake_trigger(&r);
  cJSON *json = cJSON_CreateObject();
  cJSON_AddBoolToObject(json, "success", err == ESP_OK);
  cJSON_AddBoolToObject(json, "usb_attempted", r.usb_attempted);
  cJSON_AddBoolToObject(json, "usb_resume_sent", r.usb_resume_sent);
  cJSON_AddBoolToObject(json, "wol_attempted", r.wol_attempted);
  cJSON_AddBoolToObject(json, "wol_sent", r.wol_sent);
  cJSON_AddStringToObject(json, "detail", r.detail);
  char *json_str = cJSON_PrintUnformatted(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t pc_config_get_handler(httpd_req_t *req) {
  char mac[24] = {0};
  bool have = settings_get_wol_mac(mac, sizeof(mac)) == ESP_OK;
  cJSON *json = cJSON_CreateObject();
  cJSON_AddBoolToObject(json, "success", true);
  cJSON_AddStringToObject(json, "wol_mac", have ? mac : "");
  char fb[8] = "auto";
  settings_get_usb_feedback(fb, sizeof(fb));
  cJSON_AddStringToObject(json, "usb_feedback", fb);
  char *json_str = cJSON_PrintUnformatted(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t pc_config_post_handler(httpd_req_t *req) {
  char buf[128];
  int len = httpd_req_recv(req, buf, sizeof(buf) - 1);
  if (len <= 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid body");
    return ESP_FAIL;
  }
  buf[len] = '\0';
  cJSON *json = cJSON_Parse(buf);
  const cJSON *mac = json ? cJSON_GetObjectItem(json, "wol_mac") : NULL;
  const cJSON *fb = json ? cJSON_GetObjectItem(json, "usb_feedback") : NULL;
  if (!cJSON_IsString(mac) && !cJSON_IsString(fb)) {
    cJSON_Delete(json);
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                        "expected wol_mac and/or usb_feedback");
    return ESP_FAIL;
  }
  esp_err_t err = ESP_OK;
  char canonical[18] = "";
  if (cJSON_IsString(mac)) {
    uint8_t bytes[6];
    if (!pc_wake_parse_mac(mac->valuestring, bytes)) {
      cJSON_Delete(json);
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                          "wol_mac must be aa:bb:cc:dd:ee:ff");
      return ESP_FAIL;
    }
    pc_wake_format_mac(bytes, canonical, sizeof(canonical));
    err = settings_set_wol_mac(canonical);
  }
  char fb_mode[8] = "";
  if (cJSON_IsString(fb)) {
#if CONFIG_USB_AUDIO_SOURCE
    if (usb_audio_source_set_feedback_mode(fb->valuestring) != ESP_OK) {
      cJSON_Delete(json);
      httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                          "usb_feedback must be auto, windows or mac");
      return ESP_FAIL;
    }
#endif
    strlcpy(fb_mode, fb->valuestring, sizeof(fb_mode));
    esp_err_t e2 = settings_set_usb_feedback(fb_mode);
    if (e2 != ESP_OK) {
      err = e2;
    }
  }
  cJSON_Delete(json);
  cJSON *resp = cJSON_CreateObject();
  cJSON_AddBoolToObject(resp, "success", err == ESP_OK);
  if (canonical[0]) {
    cJSON_AddStringToObject(resp, "wol_mac", canonical);
  }
  if (fb_mode[0]) {
    cJSON_AddStringToObject(resp, "usb_feedback", fb_mode);
  }
  char *json_str = cJSON_PrintUnformatted(resp);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(resp);
  return ESP_OK;
}

// Allow a deliberate local reset only in the temporary discovery profile.
// Reject browser form submissions. The existing NVS worker serializes saves.
static esp_err_t homekit_reset_handler(httpd_req_t *req) {
  if (mdns_airplay_get_home_ident() != 1 || req->content_len ||
      httpd_req_get_hdr_value_len(req, "Origin") ||
      httpd_req_get_hdr_value_len(req, "Sec-Fetch-Site")) {
    return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN,
                               "Use an empty POST from curl with home=1");
  }
  rtsp_session_info_t session;
  if (rtsp_server_get_session_info(&session)) {
    httpd_resp_set_status(req, "409 Conflict");
    return httpd_resp_sendstr(req, "Disconnect AirPlay before resetting Home");
  }
  hap_pairings_clear();
  if (mdns_airplay_publish_access() != ESP_OK) {
    return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                               "Home cleared but discovery update failed");
  }
  ESP_LOGI(TAG, "Home reset requested, saving on idle");
  httpd_resp_set_status(req, "202 Accepted");
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_sendstr(req, "{\"accepted\":true}");
}

static esp_err_t net_loss_handler(httpd_req_t *req) {
  char query[24], value[8], body[64];
  // Without n it only reports.
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    if (httpd_query_key_value(query, "n", value, sizeof(value)) != ESP_OK ||
        !value[0] || strspn(value, "0123456789") != strlen(value) ||
        (strcmp(value, "0") && strtoul(value, NULL, 10) < 5)) {
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                 "n must be 0 or at least 5");
    }
    if (!net_loss_set((uint32_t)strtoul(value, NULL, 10))) {
      return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                 "no Wi-Fi interface");
    }
  }
  snprintf(body, sizeof(body), "{\"dropped\":%u}",
           (unsigned)net_loss_dropped());
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, body);
}

static esp_err_t stall_handler(httpd_req_t *req) {
  char query[32], value[8];
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "ms", value, sizeof(value)) != ESP_OK ||
      !value[0] || strspn(value, "0123456789") != strlen(value) ||
      strtoul(value, NULL, 10) > 60000) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                               "ms must be 0..60000");
  }
  unsigned ms = (unsigned)strtoul(value, NULL, 10);
  // ptp=<ms> drops the clock messages instead, or as well.
  if (httpd_query_key_value(query, "ptp", value, sizeof(value)) == ESP_OK) {
    if (!value[0] || strspn(value, "0123456789") != strlen(value) ||
        strtoul(value, NULL, 10) > 60000)
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                 "ptp must be 0..60000");
    ptp_clock_debug_mute((uint32_t)strtoul(value, NULL, 10));
  }
  esp_err_t found =
      httpd_query_key_value(query, "keep_open", value, sizeof(value));
  if (found != ESP_ERR_NOT_FOUND) {
    if (found != ESP_OK || (strcmp(value, "0") && strcmp(value, "1"))) {
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                 "keep_open must be 0 or 1");
    }
    audio_receiver_set_keep_open(value[0] == '1');
  }
  audio_receiver_debug_stall(ms);
  char body[48];
  snprintf(body, sizeof(body), "{\"stall_ms\":%u,\"keep_open\":%s}", ms,
           audio_receiver_get_keep_open() ? "true" : "false");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_sendstr(req, body);
}

/* GET /api/debug/seek_mode. kb applies to the next SETUP, seq at the next
 * immediate flush, fade while the envelope is closed and history from the
 * next buffered read. Cut applies on the next render iteration.
 * Ramp applies at the next AirPlay edge. All switches are volatile. */
static esp_err_t seek_mode_handler(httpd_req_t *req) {
  char query[64] = {0};
  char value[8] = {0};
  esp_err_t parsed = httpd_req_get_url_query_str(req, query, sizeof(query));
  if (parsed == ESP_ERR_HTTPD_RESULT_TRUNC) {
    return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "query too long");
  }
  if (parsed == ESP_OK) {
    const char *names[] = {
        "guard",      "seq",     "fade",    "history", "cut",    "ramp",
        "holdover",   "blend",   "fast",    "mrp",     "prime",  "drop_aac",
        "send_limit", "settle",  "watch",   "auth",    "splice", "pairauth",
        "late",       "gapfade", "trackcut"};
    int switches[sizeof(names) / sizeof(names[0])];
    memset(switches, -1, sizeof(switches));
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
      esp_err_t found =
          httpd_query_key_value(query, names[i], value, sizeof(value));
      if (found == ESP_ERR_NOT_FOUND) {
        continue;
      }
      if (found != ESP_OK || (strcmp(value, "0") && strcmp(value, "1"))) {
        return httpd_resp_send_err(
            req, HTTPD_400_BAD_REQUEST,
            "guard, seq, fade, history, cut, ramp, "
            "holdover, blend, fast, mrp, prime, "
            "drop_aac, send_limit, settle, watch, auth, splice, "
            "pairauth, late, gapfade and trackcut must be 0 or 1");
      }
      switches[i] = value[0] == '1';
    }
    esp_err_t pod = httpd_query_key_value(query, "pod", value, sizeof(value));
    if (pod != ESP_ERR_NOT_FOUND) {
      if (pod != ESP_OK || strlen(value) != 1 || value[0] < '0' ||
          value[0] > '2')
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "pod must be 0, 1 or 2");
      mrp_local_set_profile((mrp_profile_t)(value[0] - '0'));
    }
    if (switches[3] >= 0 && !audio_receiver_set_history(switches[3])) {
      return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                 "PSRAM unavailable for resume history");
    }
    if (switches[0] >= 0) {
      audio_receiver_set_anchor_guard(switches[0]);
    }
    if (switches[1] >= 0) {
      audio_receiver_set_seq_gate(switches[1]);
    }
    if (switches[2] >= 0) {
      audio_output_set_fade_on_pcm(switches[2]);
    }
    if (switches[4] >= 0) {
      audio_output_set_cut(switches[4]);
    }
    if (switches[5] >= 0) {
      audio_output_set_ramp(switches[5]);
    }
    if (switches[6] >= 0) {
      ptp_clock_set_holdover(switches[6]);
    }
    if (switches[7] >= 0)
      audio_receiver_set_blend(switches[7]);
    if (switches[8] >= 0)
      ptp_clock_set_fast_start(switches[8]);
    if (httpd_query_key_value(query, "kb", value, sizeof(value)) == ESP_OK) {
      audio_receiver_set_advertised_buffer_bytes((uint32_t)atoi(value) * 1024U);
    }
    if (httpd_query_key_value(query, "preroll", value, sizeof(value)) ==
        ESP_OK) {
      audio_engine_v2_set_preroll_ms((uint32_t)atoi(value));
    }
    if (httpd_query_key_value(query, "lead", value, sizeof(value)) == ESP_OK) {
      mdc_apap_set_local_lead_ms((uint32_t)atoi(value));
    }
    if (httpd_query_key_value(query, "verify", value, sizeof(value)) ==
        ESP_OK) {
      if (strcmp(value, "0") && strcmp(value, "1"))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "verify must be 0 or 1");
      if (mdns_set_fast_verify(value[0] == '1') != ESP_OK)
        return httpd_resp_send_err(
            req, HTTPD_400_BAD_REQUEST,
            "Verify hint unavailable. Check Home pairing and mDNS.");
    }
    if (httpd_query_key_value(query, "raop", value, sizeof(value)) == ESP_OK) {
      if (strcmp(value, "0") && strcmp(value, "1")) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "raop must be 0 or 1");
      }
      if (mdns_airplay_set_raop_classic(value[0] == '1') != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "RAOP record not published");
      }
    }
    if (httpd_query_key_value(query, "home", value, sizeof(value)) == ESP_OK) {
      if (strlen(value) != 1 || value[0] < '0' || value[0] > '2') {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "home must be 0, 1 or 2");
      }
      if (mdns_airplay_set_home_ident(value[0] - '0') != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "home identity not published");
      }
    }
    if (httpd_query_key_value(query, "mdclog", value, sizeof(value)) ==
        ESP_OK) {
      if (strcmp(value, "0") && strcmp(value, "1")) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "mdclog must be 0 or 1");
      }
      rtsp_mdc_set_verbose(value[0] == '1');
    }
    if (httpd_query_key_value(query, "apap", value, sizeof(value)) == ESP_OK) {
      if (strlen(value) != 1 || value[0] < '0' ||
          value[0] >= '0' + AIRPLAY_PROFILE_COUNT) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "apap must be 0 to 5");
      }
      if (mdns_airplay_set_probe(value[0] - '0') != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                   "probe profile not published");
      }
    }
    if (switches[9] >= 0)
      mrp_local_set_enabled(switches[9]);
    if (switches[10] >= 0)
      rtsp_relay_arm(switches[10]);
    if (switches[11] >= 0 && !audio_receiver_debug_drop_aac(switches[11]))
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                 "drop_aac requires active buffered playback");
    if (switches[12] >= 0)
      rtsp_send_set_short_limit(switches[12]);
    if (switches[13] >= 0)
      ptp_clock_set_settle(switches[13]);
    if (switches[14] >= 0)
      socket_utils_set_watch_peers(switches[14]);
    if (switches[15] >= 0)
      rtsp_server_set_claim_auth(switches[15]);
    if (switches[16] >= 0)
      audio_splice_set_enabled(switches[16]);
    if (switches[17] >= 0)
      hap_pairings_set_guard(switches[17]);
    if (switches[18] >= 0)
      audio_engine_v2_set_late_start(switches[18]);
    if (switches[19] >= 0)
      audio_timeline_set_gap_fade(switches[19]);
    if (switches[20] >= 0)
      audio_splice_set_track_cut(switches[20]);
    if (httpd_query_key_value(query, "step", value, sizeof(value)) == ESP_OK &&
        !audio_receiver_debug_step_aac(atoi(value)))
      return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                 "step requires a buffered stream");
  }
  char body[560];
  snprintf(body, sizeof(body),
           "{\"verify\":%s,\"audio_buffer_kb\":%u,\"guard\":%s,\"seq\":%s,"
           "\"fade\":%s,"
           "\"history\":%s,\"cut\":%s,\"ramp\":%s,\"holdover\":%s,\"blend\":%s,"
           "\"fast\":%s,\"apap\":%d,\"lead\":%u,\"preroll\":%u,\"mdclog\":%s,"
           "\"home\":%d,\"pod\":%d,\"mrp\":%s,\"prime\":%s,\"send_limit\":%s,"
           "\"raop\":%s,\"settle\":%s,\"watch\":%s,\"auth\":%s,"
           "\"splice\":%s,\"pairauth\":%s,\"late\":%s,"
           "\"gapfade\":%s,\"trackcut\":%s}",
           mdns_fast_verify() ? "true" : "false",
           (unsigned)(audio_receiver_get_advertised_buffer_bytes() / 1024U),
           audio_receiver_get_anchor_guard() ? "true" : "false",
           audio_receiver_get_seq_gate() ? "true" : "false",
           audio_output_get_fade_on_pcm() ? "true" : "false",
           audio_receiver_get_history() ? "true" : "false",
           audio_output_get_cut() ? "true" : "false",
           audio_output_get_ramp() ? "true" : "false",
           ptp_clock_get_holdover() ? "true" : "false",
           audio_receiver_get_blend() ? "true" : "false",
           ptp_clock_get_fast_start() ? "true" : "false",
           mdns_airplay_probe_mode(), (unsigned)mdc_apap_get_local_lead_ms(),
           (unsigned)audio_engine_v2_get_preroll_ms(),
           rtsp_mdc_get_verbose() ? "true" : "false",
           mdns_airplay_get_home_ident(), (int)mrp_local_profile(),
           mrp_local_enabled() ? "true" : "false",
           rtsp_relay_armed() ? "true" : "false",
           rtsp_send_short_limit() ? "true" : "false",
           mdns_airplay_get_raop_classic() ? "true" : "false",
           ptp_clock_get_settle() ? "true" : "false",
           socket_utils_get_watch_peers() ? "true" : "false",
           rtsp_server_get_claim_auth() ? "true" : "false",
           audio_splice_get_enabled() ? "true" : "false",
           hap_pairings_get_guard() ? "true" : "false",
           audio_engine_v2_get_late_start() ? "true" : "false",
           audio_timeline_get_gap_fade() ? "true" : "false",
           audio_splice_get_track_cut() ? "true" : "false");
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

/* Test knob: GET /api/debug/srp[?force=N]
 * Pair-setup encodings that happen by chance once in 256 sessions, on
 * purpose: bit 0 = the salt starts with a zero byte, bit 1 = B does.
 * 0 = normal (the default after every boot). */
static esp_err_t debug_srp_handler(httpd_req_t *req) {
  char query[32] = {0};
  char value[8] = {0};
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK &&
      httpd_query_key_value(query, "force", value, sizeof(value)) == ESP_OK) {
    srp_debug_force(atoi(value) & 3);
    srp_pool_flush();
  }
  char body[32];
  snprintf(body, sizeof(body), "{\"force\":%d}", srp_debug_get_force());
  httpd_resp_set_type(req, "application/json");
  return httpd_resp_send(req, body, HTTPD_RESP_USE_STRLEN);
}

/* Diagnostic: GET /api/debug/capture[?on=0|1][&mute=0|1]
 * on   = USB capture tap (the host records what the DAC is given)
 * mute = DAC mute test mode (zeros to I2S, the tap still gets the audio)
 * Both are off at boot.  Returns the state and the capture counters. */
static esp_err_t capture_handler(httpd_req_t *req) {
  char query[48] = {0};
  char value[8] = {0};
  bool have_query =
      httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK;
#if CONFIG_USB_AUDIO_CAPTURE
  if (have_query &&
      httpd_query_key_value(query, "on", value, sizeof(value)) == ESP_OK) {
    usb_audio_capture_set_enabled(atoi(value) != 0);
  }
#endif
  if (have_query &&
      httpd_query_key_value(query, "mute", value, sizeof(value)) == ESP_OK) {
    audio_output_set_dac_mute(atoi(value) != 0);
  }

  cJSON *resp = cJSON_CreateObject();
#if CONFIG_USB_AUDIO_CAPTURE
  usb_audio_capture_stats_t cs;
  usb_audio_capture_get_stats(&cs);
  cJSON_AddBoolToObject(resp, "available", true);
  cJSON_AddBoolToObject(resp, "on", cs.enabled);
  cJSON_AddBoolToObject(resp, "mute", audio_output_get_dac_mute());
  cJSON_AddBoolToObject(resp, "host_streaming", cs.host_streaming);
  cJSON_AddNumberToObject(resp, "streams", cs.streams);
  cJSON_AddNumberToObject(resp, "tapped_frames", cs.tapped_frames);
  cJSON_AddNumberToObject(resp, "sent_frames", cs.sent_frames);
  cJSON_AddNumberToObject(resp, "dropped_frames", cs.dropped_frames);
  cJSON_AddNumberToObject(resp, "silence_frames", cs.silence_frames);
  cJSON_AddNumberToObject(resp, "underruns", cs.underruns);
  cJSON_AddNumberToObject(resp, "ring_frames", cs.ring_frames);
  cJSON_AddNumberToObject(resp, "fifo_frames", cs.fifo_frames);
#else
  cJSON_AddBoolToObject(resp, "available", false);
  cJSON_AddBoolToObject(resp, "on", false);
  cJSON_AddBoolToObject(resp, "mute", audio_output_get_dac_mute());
#endif
  char *json_str = cJSON_PrintUnformatted(resp);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(resp);
  return ESP_OK;
}

static esp_err_t system_restart_handler(httpd_req_t *req) {
  cJSON *json = cJSON_CreateObject();
  cJSON_AddBoolToObject(json, "success", true);

  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);

  ESP_LOGI(TAG, "Restart requested via web interface");
  vTaskDelay(pdMS_TO_TICKS(500));
  crash_log_note_restart(RESTART_WEB, 0, 0);
  wifi_shutdown_for_restart();
  esp_restart();

  return ESP_OK;
}

/* ================================================================== */
/*  SPIFFS File Management API                                         */
/* ================================================================== */

// Allowed path prefixes for file upload (prevent writes outside SPIFFS)
static const char *ALLOWED_PREFIXES[] = {"/spiffs/"};

static bool is_path_allowed(const char *path) {
  for (int i = 0; i < sizeof(ALLOWED_PREFIXES) / sizeof(ALLOWED_PREFIXES[0]);
       i++) {
    if (strncmp(path, ALLOWED_PREFIXES[i], strlen(ALLOWED_PREFIXES[i])) == 0) {
      // Reject path traversal
      if (strstr(path, "..") != NULL) {
        return false;
      }
      return true;
    }
  }
  return false;
}

static esp_err_t fs_upload_handler(httpd_req_t *req) {
  // Get target path from query string
  char query[128] = {0};
  char path[64] = {0};

  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "path", path, sizeof(path)) != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                        "Missing 'path' query parameter");
    return ESP_FAIL;
  }

  if (!is_path_allowed(path)) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Path not allowed");
    return ESP_FAIL;
  }

  // Streamed to SPIFFS in SPIFFS_CHUNK_SIZE pieces, so the cap only bounds
  // the file size, not RAM.
  if (req->content_len == 0 || req->content_len > (size_t)(256 * 1024)) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                        "Body required (max 256KB)");
    return ESP_FAIL;
  }

  FILE *f = fopen(path, "wb");
  if (!f) {
    ESP_LOGE(TAG, "Failed to create %s", path);
    httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                        "Failed to create file");
    return ESP_FAIL;
  }

  char buf[SPIFFS_CHUNK_SIZE];
  size_t remaining = req->content_len;
  while (remaining > 0) {
    size_t to_read = remaining < sizeof(buf) ? remaining : sizeof(buf);
    int received = httpd_req_recv(req, buf, to_read);
    if (received <= 0) {
      fclose(f);
      remove(path);
      httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                          "Receive failed");
      return ESP_FAIL;
    }
    fwrite(buf, 1, (size_t)received, f);
    remaining -= (size_t)received;
  }
  fclose(f);

  ESP_LOGI(TAG, "Uploaded %u bytes to %s", (unsigned)req->content_len, path);

  cJSON *json = cJSON_CreateObject();
  cJSON_AddBoolToObject(json, "success", true);
  cJSON_AddNumberToObject(json, "size", (double)req->content_len);
  cJSON_AddStringToObject(json, "path", path);
  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t fs_delete_handler(httpd_req_t *req) {
  char query[128] = {0};
  char path[64] = {0};

  if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "path", path, sizeof(path)) != ESP_OK) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                        "Missing 'path' query parameter");
    return ESP_FAIL;
  }

  if (!is_path_allowed(path)) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Path not allowed");
    return ESP_FAIL;
  }

  cJSON *json = cJSON_CreateObject();
  if (remove(path) == 0) {
    ESP_LOGI(TAG, "Deleted %s", path);
    cJSON_AddBoolToObject(json, "success", true);
  } else {
    cJSON_AddBoolToObject(json, "success", false);
    cJSON_AddStringToObject(json, "error", "File not found");
  }
  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t fs_list_handler(httpd_req_t *req) {
  char query[128] = {0};
  char dir_path[64] = "/spiffs";

  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    httpd_query_key_value(query, "dir", dir_path, sizeof(dir_path));
  }

  if (!is_path_allowed(dir_path) && strcmp(dir_path, "/spiffs") != 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Path not allowed");
    return ESP_FAIL;
  }

  DIR *d = opendir(dir_path);
  cJSON *json = cJSON_CreateObject();
  cJSON *files = cJSON_CreateArray();

  if (d) {
    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
      cJSON *item = cJSON_CreateObject();
      cJSON_AddStringToObject(item, "name", entry->d_name);

      char full_path[320];
      snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, entry->d_name);
      struct stat st;
      if (stat(full_path, &st) == 0) {
        cJSON_AddNumberToObject(item, "size", (double)st.st_size);
      }
      cJSON_AddItemToArray(files, item);
    }
    closedir(d);
    cJSON_AddBoolToObject(json, "success", true);
  } else {
    cJSON_AddBoolToObject(json, "success", false);
    cJSON_AddStringToObject(json, "error", "Cannot open directory");
  }

  cJSON_AddItemToObject(json, "files", files);
  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

/* ================================================================== */
/*  Speaker EQ (parametric, in the render task)                        */
/* ================================================================== */

#ifdef CONFIG_AUDIO_PEQ

#define PEQ_GRID_POINTS 96
#define PEQ_JSON_MAX    8192
#define PEQ_REW_MAX     16384

static double round2(double v) {
  return round(v * 100.0) / 100.0;
}

static esp_err_t send_json(httpd_req_t *req, cJSON *json) {
  char *str = cJSON_PrintUnformatted(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store");
  httpd_resp_send(req, str ? str : "{}", HTTPD_RESP_USE_STRLEN);
  free(str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t peq_page_handler(httpd_req_t *req) {
  return serve_spiffs_file(req, "/spiffs/www/peq.html", "text/html");
}

/* GET /api/peq: configuration, what the designer made of it, and the
 * resulting response per channel on a log grid (so the page draws exactly
 * what the speaker plays). */
static esp_err_t peq_get_handler(httpd_req_t *req) {
  peq_config_t *cfg = malloc(sizeof(*cfg));
  peq_design_t *d = malloc(sizeof(*d));
  if (!cfg || !d) {
    free(cfg);
    free(d);
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  audio_peq_store_get(cfg);
  audio_peq_store_get_design(d);
  uint32_t rate = audio_peq_store_rate();

  cJSON *json = cJSON_CreateObject();
#ifdef CONFIG_FABLE_HIFI
  unsigned flags = audio_peq_tone();
  cJSON_AddNumberToObject(json, "output_bits", 32);
  cJSON_AddBoolToObject(json, "loudness", flags & LISTEN_LOUDNESS);
  cJSON_AddBoolToObject(json, "fine_volume", flags & LISTEN_FINE);
#endif
  cJSON_AddBoolToObject(json, "enabled", cfg->enabled);
  cJSON_AddBoolToObject(json, "active", d->active);
  cJSON_AddNumberToObject(json, "rate", rate);
  cJSON_AddNumberToObject(json, "max_bands", PEQ_MAX_BANDS);
  float grid[PEQ_GRID_POINTS];
  cJSON *jgrid = cJSON_AddArrayToObject(json, "grid");
  for (int i = 0; i < PEQ_GRID_POINTS; i++) {
    grid[i] = 20.0f * powf(1000.0f, (float)i / (PEQ_GRID_POINTS - 1));
    cJSON_AddItemToArray(jgrid, cJSON_CreateNumber(round(grid[i])));
  }
  cJSON *chans = cJSON_AddArrayToObject(json, "channels");
  for (int c = 0; c < PEQ_CHANNELS; c++) {
    const peq_channel_t *ch = &cfg->ch[c];
    cJSON *jc = cJSON_CreateObject();
    cJSON_AddNumberToObject(jc, "preamp_db", round2(ch->preamp_db));
    cJSON_AddNumberToObject(jc, "applied_preamp_db", round2(d->preamp_db[c]));
    cJSON_AddNumberToObject(jc, "peak_db", round2(d->peak_db[c]));
    cJSON *bands = cJSON_AddArrayToObject(jc, "bands");
    for (int i = 0; i < ch->count; i++) {
      const peq_band_t *b = &ch->band[i];
      cJSON *jb = cJSON_CreateObject();
      cJSON_AddStringToObject(jb, "type", peq_type_name(b->type));
      cJSON_AddNumberToObject(jb, "fc", round2(b->fc_hz));
      cJSON_AddNumberToObject(jb, "gain", round2(b->gain_db));
      cJSON_AddNumberToObject(jb, "q", round(b->q * 1000.0) / 1000.0);
      cJSON_AddItemToArray(bands, jb);
    }
    cJSON *resp = cJSON_AddArrayToObject(jc, "response");
    for (int i = 0; i < PEQ_GRID_POINTS; i++) {
      float db = peq_design_response_db(d, c, grid[i], rate);
      cJSON_AddItemToArray(resp, cJSON_CreateNumber(round2(db)));
    }
    cJSON_AddItemToArray(chans, jc);
  }
  free(cfg);
  free(d);
  return send_json(req, json);
}

static bool peq_channel_from_json(const cJSON *jc, peq_channel_t *out) {
  memset(out, 0, sizeof(*out));
  const cJSON *pre = cJSON_GetObjectItem(jc, "preamp_db");
  if (cJSON_IsNumber(pre)) {
    out->preamp_db = (float)pre->valuedouble;
  }
  const cJSON *bands = cJSON_GetObjectItem(jc, "bands");
  if (!cJSON_IsArray(bands) || cJSON_GetArraySize(bands) > PEQ_MAX_BANDS) {
    return false;
  }
  const cJSON *jb;
  cJSON_ArrayForEach(jb, bands) {
    const cJSON *type = cJSON_GetObjectItem(jb, "type");
    const cJSON *fc = cJSON_GetObjectItem(jb, "fc");
    const cJSON *gain = cJSON_GetObjectItem(jb, "gain");
    const cJSON *q = cJSON_GetObjectItem(jb, "q");
    if (!cJSON_IsString(type) || !cJSON_IsNumber(fc)) {
      return false;
    }
    peq_band_t *b = &out->band[out->count++];
    b->type = (uint8_t)peq_type_from_name(type->valuestring);
    b->fc_hz = (float)fc->valuedouble;
    b->gain_db = cJSON_IsNumber(gain) ? (float)gain->valuedouble : 0.0f;
    b->q = cJSON_IsNumber(q) ? (float)q->valuedouble : 0.7071f;
  }
  return true;
}

/* POST /api/peq: {"enabled": bool} and/or
 * {"channels": [{"preamp_db": x, "bands": [{type, fc, gain, q}]}, {...}]}.
 * A single channel object in the array applies to both. */
static esp_err_t peq_post_handler(httpd_req_t *req) {
  char *content = recv_body(req, PEQ_JSON_MAX);
  if (!content) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Body required (max 8KB)");
    return ESP_FAIL;
  }
  cJSON *json = cJSON_Parse(content);
  free(content);
  if (!json) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }
  peq_config_t *cfg = malloc(sizeof(*cfg));
  if (!cfg) {
    cJSON_Delete(json);
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  audio_peq_store_get(cfg);

  bool ok = true;
#ifdef CONFIG_FABLE_HIFI
  const cJSON *loud = cJSON_GetObjectItem(json, "loudness");
  const cJSON *fine = cJSON_GetObjectItem(json, "fine_volume");
  bool change_tone = loud || fine;
  unsigned flags = audio_peq_tone();
  if (loud)
    flags =
        (flags & ~LISTEN_LOUDNESS) | (cJSON_IsTrue(loud) ? LISTEN_LOUDNESS : 0);
  if (fine)
    flags = (flags & ~LISTEN_FINE) | (cJSON_IsTrue(fine) ? LISTEN_FINE : 0);
  if ((loud && !cJSON_IsBool(loud)) || (fine && !cJSON_IsBool(fine)))
    ok = false;
#endif
  const cJSON *en = cJSON_GetObjectItem(json, "enabled");
  if (cJSON_IsBool(en)) {
    cfg->enabled = cJSON_IsTrue(en);
  }
  const cJSON *chans = cJSON_GetObjectItem(json, "channels");
  if (chans) {
    int n = cJSON_IsArray(chans) ? cJSON_GetArraySize(chans) : 0;
    if (n == 1 || n == PEQ_CHANNELS) {
      for (int c = 0; c < PEQ_CHANNELS && ok; c++) {
        ok = peq_channel_from_json(cJSON_GetArrayItem(chans, n == 1 ? 0 : c),
                                   &cfg->ch[c]);
      }
    } else {
      ok = false;
    }
  }
  bool change_eq = en || chans;
  cJSON_Delete(json);

  cJSON *resp = cJSON_CreateObject();
  if (ok) {
#ifdef CONFIG_FABLE_HIFI
    if (change_tone)
      audio_peq_change_tone(flags);
#endif
    esp_err_t err = change_eq ? audio_peq_store_set(cfg) : ESP_OK;
    cJSON_AddBoolToObject(resp, "success", true);
    cJSON_AddBoolToObject(resp, "saved", err == ESP_OK);
  } else {
    cJSON_AddBoolToObject(resp, "success", false);
    cJSON_AddStringToObject(resp, "error",
                            "channels: 1 or 2 objects with up to 16 bands of "
                            "{type: PK|LS|HS|LP|HP, fc, gain, q}");
  }
  free(cfg);
  return send_json(req, resp);
}

/* POST /api/peq/import?ch=L|R|LR: body is a REW "Filter Settings" export
 * (or an Equalizer APO config). */
static esp_err_t peq_import_handler(httpd_req_t *req) {
  char query[32] = {0};
  char ch[4] = "LR";
  if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
    httpd_query_key_value(query, "ch", ch, sizeof(ch));
  }
  int channel = -1;
  if (strcmp(ch, "L") == 0) {
    channel = 0;
  } else if (strcmp(ch, "R") == 0) {
    channel = 1;
  } else if (strcmp(ch, "LR") != 0) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "ch must be L, R or LR");
    return ESP_FAIL;
  }
  char *text = recv_body(req, PEQ_REW_MAX);
  if (!text) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Body required (max 16KB)");
    return ESP_FAIL;
  }
  int bands = 0, skipped = 0;
  esp_err_t err =
      audio_peq_store_import_rew(text, strlen(text), channel, &bands, &skipped);
  free(text);

  cJSON *resp = cJSON_CreateObject();
  cJSON_AddBoolToObject(resp, "success", err == ESP_OK);
  cJSON_AddNumberToObject(resp, "bands", bands);
  cJSON_AddNumberToObject(resp, "skipped", skipped);
  if (err == ESP_ERR_INVALID_SIZE) {
    cJSON_AddStringToObject(resp, "error", "more than 16 filters");
  } else if (err == ESP_ERR_NOT_FOUND) {
    cJSON_AddStringToObject(resp, "error", "no filters found");
  } else if (err != ESP_OK) {
    cJSON_AddStringToObject(resp, "error", esp_err_to_name(err));
  }
  return send_json(req, resp);
}

#endif /* CONFIG_AUDIO_PEQ */

/* ================================================================== */
/*  EQ Page + API  (only when TAS58xx DAC is configured)               */
/* ================================================================== */

#ifdef CONFIG_DAC_TAS58XX

static esp_err_t eq_page_handler(httpd_req_t *req) {
  return serve_spiffs_file(req, "/spiffs/www/eq.html", "text/html");
}

static esp_err_t eq_get_handler(httpd_req_t *req) {
  cJSON *json = cJSON_CreateObject();
  cJSON *arr = cJSON_CreateArray();

  float gains[SETTINGS_EQ_BANDS];
  if (settings_get_eq_gains(gains) == ESP_OK) {
    for (int i = 0; i < SETTINGS_EQ_BANDS; i++) {
      cJSON_AddItemToArray(arr, cJSON_CreateNumber((double)gains[i]));
    }
  } else {
    /* No saved EQ — return all zeros (flat) */
    for (int i = 0; i < SETTINGS_EQ_BANDS; i++) {
      cJSON_AddItemToArray(arr, cJSON_CreateNumber(0.0));
    }
  }

  cJSON_AddItemToObject(json, "gains", arr);
  cJSON_AddNumberToObject(json, "bands", SETTINGS_EQ_BANDS);
  cJSON_AddBoolToObject(json, "success", true);

  char *json_str = cJSON_Print(json);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  return ESP_OK;
}

static esp_err_t eq_post_handler(httpd_req_t *req) {
  char content[512];
  int ret = httpd_req_recv(req, content, sizeof(content) - 1);
  if (ret <= 0) {
    httpd_resp_send_500(req);
    return ESP_FAIL;
  }
  content[ret] = '\0';

  cJSON *json = cJSON_Parse(content);
  if (!json) {
    httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
    return ESP_FAIL;
  }

  cJSON *response = cJSON_CreateObject();
  cJSON *gains_arr = cJSON_GetObjectItem(json, "gains");

  if (gains_arr && cJSON_IsArray(gains_arr) &&
      cJSON_GetArraySize(gains_arr) == SETTINGS_EQ_BANDS) {

    float gains[SETTINGS_EQ_BANDS];
    for (int i = 0; i < SETTINGS_EQ_BANDS; i++) {
      cJSON *item = cJSON_GetArrayItem(gains_arr, i);
      gains[i] = cJSON_IsNumber(item) ? (float)item->valuedouble : 0.0f;
      /* Clamp */
      if (gains[i] > 15.0f) {
        gains[i] = 15.0f;
      }
      if (gains[i] < -15.0f) {
        gains[i] = -15.0f;
      }
    }

    /* Emit event — listeners (settings + DAC) will handle it */
    eq_event_data_t ev_data;
    memcpy(ev_data.all_bands.gains_db, gains, sizeof(gains));
    eq_events_emit(EQ_EVENT_ALL_BANDS_SET, &ev_data);

    cJSON_AddBoolToObject(response, "success", true);
  } else {
    cJSON_AddBoolToObject(response, "success", false);
    cJSON_AddStringToObject(response, "error",
                            "Expected 'gains' array with 15 values");
  }

  char *json_str = cJSON_Print(response);
  httpd_resp_set_type(req, "application/json");
  httpd_resp_send(req, json_str, HTTPD_RESP_USE_STRLEN);
  free(json_str);
  cJSON_Delete(json);
  cJSON_Delete(response);
  return ESP_OK;
}

#endif /* CONFIG_DAC_TAS58XX */

esp_err_t web_server_start(uint16_t port) {
  if (s_server) {
    ESP_LOGW(TAG, "Web server already running");
    return ESP_OK;
  }

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = port;
#ifdef CONFIG_BT_ENABLED
  config.max_open_sockets = 2;   // BT: tighter socket budget (LWIP 12)
  config.send_wait_timeout = 10; // BT/WiFi coexistence slows TCP drain
#else
  config.max_open_sockets = 3; // Limit to save lwIP socket slots for AirPlay
#endif
  config.lru_purge_enable = true; // Reclaim stale sockets when all are in use
  config.max_uri_handlers =
      45; // captive portal + EQ + speedtest + logs API + status/wake API
#ifdef DAC_HAS_SUB_OFFSET
  config.max_uri_handlers += 2; // sub level get/post
#endif
#ifdef CONFIG_DAC_TAS58XX
  config.max_uri_handlers += 2; // dual DAC role get/post
  config.max_uri_handlers += 2; // bi-amp get/post
#endif
  config.max_uri_handlers += 1; // Home reset
  config.max_uri_handlers += 4; // seek mode, stall, dropouts, PTP trace
  config.max_uri_handlers += 1; // debug capture / DAC mute
  config.max_uri_handlers += 2; // debug srp, MediaRemote test
  config.max_uri_handlers += 3; // artwork, catalog, AirPlay 2 remote
#ifdef CONFIG_AUDIO_PEQ
  config.max_uri_handlers += 4; // speaker EQ page, get, set, REW import
#endif
  config.max_resp_headers = 8;
  config.stack_size = 8192;

  esp_err_t err = httpd_start(&s_server, &config);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "Failed to start web server: %s", esp_err_to_name(err));
    return err;
  }

  // Register handlers
  httpd_uri_t root_uri = {
      .uri = "/", .method = HTTP_GET, .handler = root_handler};
  httpd_register_uri_handler(s_server, &root_uri);

  httpd_uri_t favicon_uri = {
      .uri = "/favicon.ico", .method = HTTP_GET, .handler = favicon_handler};
  httpd_register_uri_handler(s_server, &favicon_uri);

  httpd_uri_t logs_uri = {
      .uri = "/logs", .method = HTTP_GET, .handler = logs_page_handler};
  httpd_register_uri_handler(s_server, &logs_uri);

  httpd_uri_t speedtest_page_uri = {.uri = "/speedtest",
                                    .method = HTTP_GET,
                                    .handler = speedtest_page_handler};
  httpd_register_uri_handler(s_server, &speedtest_page_uri);

  httpd_uri_t speedtest_ping_uri = {.uri = "/api/speedtest/ping",
                                    .method = HTTP_GET,
                                    .handler = speedtest_ping_handler};
  httpd_register_uri_handler(s_server, &speedtest_ping_uri);

  httpd_uri_t speedtest_dl_uri = {.uri = "/api/speedtest/download",
                                  .method = HTTP_GET,
                                  .handler = speedtest_download_handler};
  httpd_register_uri_handler(s_server, &speedtest_dl_uri);

  httpd_uri_t speedtest_ul_uri = {.uri = "/api/speedtest/upload",
                                  .method = HTTP_POST,
                                  .handler = speedtest_upload_handler};
  httpd_register_uri_handler(s_server, &speedtest_ul_uri);

  httpd_uri_t wifi_scan_uri = {.uri = "/api/wifi/scan",
                               .method = HTTP_GET,
                               .handler = wifi_scan_handler};
  httpd_register_uri_handler(s_server, &wifi_scan_uri);

  httpd_uri_t wifi_config_uri = {.uri = "/api/wifi/config",
                                 .method = HTTP_POST,
                                 .handler = wifi_config_handler};
  httpd_register_uri_handler(s_server, &wifi_config_uri);

  httpd_uri_t device_name_uri = {.uri = "/api/device/name",
                                 .method = HTTP_POST,
                                 .handler = device_name_handler};
  httpd_register_uri_handler(s_server, &device_name_uri);

  httpd_uri_t led_brightness_get_uri = {.uri = "/api/led/brightness",
                                        .method = HTTP_GET,
                                        .handler = led_brightness_get_handler};
  httpd_register_uri_handler(s_server, &led_brightness_get_uri);

  httpd_uri_t led_brightness_post_uri = {.uri = "/api/led/brightness",
                                         .method = HTTP_POST,
                                         .handler =
                                             led_brightness_post_handler};
  httpd_register_uri_handler(s_server, &led_brightness_post_uri);

  httpd_uri_t channel_mode_get_uri = {.uri = "/api/audio/channel",
                                      .method = HTTP_GET,
                                      .handler = channel_mode_get_handler};
  httpd_register_uri_handler(s_server, &channel_mode_get_uri);

  httpd_uri_t channel_mode_post_uri = {.uri = "/api/audio/channel",
                                       .method = HTTP_POST,
                                       .handler = channel_mode_post_handler};
  httpd_register_uri_handler(s_server, &channel_mode_post_uri);

#ifdef DAC_HAS_SUB_OFFSET
  httpd_uri_t sub_offset_get_uri = {.uri = "/api/audio/sub",
                                    .method = HTTP_GET,
                                    .handler = sub_offset_get_handler};
  httpd_register_uri_handler(s_server, &sub_offset_get_uri);

  httpd_uri_t sub_offset_post_uri = {.uri = "/api/audio/sub",
                                     .method = HTTP_POST,
                                     .handler = sub_offset_post_handler};
  httpd_register_uri_handler(s_server, &sub_offset_post_uri);
#endif

#ifdef CONFIG_DAC_TAS58XX
  httpd_uri_t dual_mode_get_uri = {.uri = "/api/audio/dual",
                                   .method = HTTP_GET,
                                   .handler = dual_mode_get_handler};
  httpd_register_uri_handler(s_server, &dual_mode_get_uri);

  httpd_uri_t dual_mode_post_uri = {.uri = "/api/audio/dual",
                                    .method = HTTP_POST,
                                    .handler = dual_mode_post_handler};
  httpd_register_uri_handler(s_server, &dual_mode_post_uri);

  httpd_uri_t biamp_get_uri = {.uri = "/api/audio/biamp",
                               .method = HTTP_GET,
                               .handler = biamp_get_handler};
  httpd_register_uri_handler(s_server, &biamp_get_uri);

  httpd_uri_t biamp_post_uri = {.uri = "/api/audio/biamp",
                                .method = HTTP_POST,
                                .handler = biamp_post_handler};
  httpd_register_uri_handler(s_server, &biamp_post_uri);
#endif

  httpd_uri_t ota_uri = {.uri = "/api/ota/update",
                         .method = HTTP_POST,
                         .handler = ota_update_handler};
  httpd_register_uri_handler(s_server, &ota_uri);

  httpd_uri_t tasks_uri = {
      .uri = "/api/tasks", .method = HTTP_GET, .handler = tasks_handler};
  httpd_register_uri_handler(s_server, &tasks_uri);

  httpd_uri_t stall_uri = {
      .uri = "/api/debug/stall", .method = HTTP_GET, .handler = stall_handler};
  httpd_register_uri_handler(s_server, &stall_uri);
  httpd_uri_t net_loss_uri = {.uri = "/api/debug/netloss",
                              .method = HTTP_GET,
                              .handler = net_loss_handler};
  httpd_register_uri_handler(s_server, &net_loss_uri);

  httpd_uri_t homekit_reset_uri = {.uri = "/api/homekit/reset",
                                   .method = HTTP_POST,
                                   .handler = homekit_reset_handler};
  httpd_register_uri_handler(s_server, &homekit_reset_uri);

  httpd_uri_t seek_mode_uri = {.uri = "/api/debug/seek_mode",
                               .method = HTTP_GET,
                               .handler = seek_mode_handler};
  httpd_register_uri_handler(s_server, &seek_mode_uri);

  httpd_uri_t ptp_trace_uri = {.uri = "/api/debug/ptp_trace",
                               .method = HTTP_GET,
                               .handler = ptp_trace_handler};
  httpd_register_uri_handler(s_server, &ptp_trace_uri);
  httpd_uri_t debug_srp_uri = {.uri = "/api/debug/srp",
                               .method = HTTP_GET,
                               .handler = debug_srp_handler};
  httpd_register_uri_handler(s_server, &debug_srp_uri);

  httpd_uri_t capture_uri = {.uri = "/api/debug/capture",
                             .method = HTTP_GET,
                             .handler = capture_handler};
  httpd_register_uri_handler(s_server, &capture_uri);

  httpd_uri_t system_info_uri = {.uri = "/api/system/info",
                                 .method = HTTP_GET,
                                 .handler = system_info_handler};
  httpd_register_uri_handler(s_server, &system_info_uri);

  httpd_uri_t status_uri = {
      .uri = "/api/status", .method = HTTP_GET, .handler = status_handler};
  httpd_register_uri_handler(s_server, &status_uri);

  httpd_uri_t catalog_uri = {.uri = "/api/now-playing/catalog",
                             .method = HTTP_POST,
                             .handler = catalog_handler};
  httpd_register_uri_handler(s_server, &catalog_uri);

  httpd_uri_t artwork_uri = {.uri = "/api/now-playing/artwork",
                             .method = HTTP_GET,
                             .handler = artwork_handler};
  httpd_register_uri_handler(s_server, &artwork_uri);

  httpd_uri_t dropouts_uri = {
      .uri = "/api/dropouts", .method = HTTP_GET, .handler = dropouts_handler};
  httpd_register_uri_handler(s_server, &dropouts_uri);

  httpd_uri_t remote_uri = {
      .uri = "/api/remote", .method = HTTP_POST, .handler = remote_handler};
  httpd_register_uri_handler(s_server, &remote_uri);

  httpd_uri_t pc_wake_uri = {
      .uri = "/api/pc/wake", .method = HTTP_POST, .handler = pc_wake_handler};
  httpd_register_uri_handler(s_server, &pc_wake_uri);

  httpd_uri_t pc_cfg_get_uri = {.uri = "/api/pc/config",
                                .method = HTTP_GET,
                                .handler = pc_config_get_handler};
  httpd_register_uri_handler(s_server, &pc_cfg_get_uri);

  httpd_uri_t pc_cfg_post_uri = {.uri = "/api/pc/config",
                                 .method = HTTP_POST,
                                 .handler = pc_config_post_handler};
  httpd_register_uri_handler(s_server, &pc_cfg_post_uri);

  httpd_uri_t system_restart_uri = {.uri = "/api/system/restart",
                                    .method = HTTP_POST,
                                    .handler = system_restart_handler};
  httpd_register_uri_handler(s_server, &system_restart_uri);

  // File management API
  httpd_uri_t fs_upload_uri = {.uri = "/api/fs/upload",
                               .method = HTTP_POST,
                               .handler = fs_upload_handler};
  httpd_register_uri_handler(s_server, &fs_upload_uri);

  httpd_uri_t fs_delete_uri = {.uri = "/api/fs/delete",
                               .method = HTTP_POST,
                               .handler = fs_delete_handler};
  httpd_register_uri_handler(s_server, &fs_delete_uri);

  httpd_uri_t fs_list_uri = {
      .uri = "/api/fs/list", .method = HTTP_GET, .handler = fs_list_handler};
  httpd_register_uri_handler(s_server, &fs_list_uri);

  // Captive portal detection endpoints
  // Apple iOS/macOS
  httpd_uri_t apple_captive1 = {.uri = "/hotspot-detect.html",
                                .method = HTTP_GET,
                                .handler = captive_apple_handler};
  httpd_register_uri_handler(s_server, &apple_captive1);

  httpd_uri_t apple_captive2 = {.uri = "/library/test/success.html",
                                .method = HTTP_GET,
                                .handler = captive_apple_handler};
  httpd_register_uri_handler(s_server, &apple_captive2);

  // Android
  httpd_uri_t android_captive = {.uri = "/generate_204",
                                 .method = HTTP_GET,
                                 .handler = captive_android_handler};
  httpd_register_uri_handler(s_server, &android_captive);

  // Windows
  httpd_uri_t windows_captive = {.uri = "/connecttest.txt",
                                 .method = HTTP_GET,
                                 .handler = captive_windows_handler};
  httpd_register_uri_handler(s_server, &windows_captive);
  windows_captive.uri = "/redirect";
  httpd_register_uri_handler(s_server, &windows_captive);

#ifdef CONFIG_DAC_TAS58XX
  httpd_uri_t eq_page_uri = {
      .uri = "/eq", .method = HTTP_GET, .handler = eq_page_handler};
  httpd_register_uri_handler(s_server, &eq_page_uri);

  httpd_uri_t eq_get_uri = {
      .uri = "/api/eq", .method = HTTP_GET, .handler = eq_get_handler};
  httpd_register_uri_handler(s_server, &eq_get_uri);

  httpd_uri_t eq_post_uri = {
      .uri = "/api/eq", .method = HTTP_POST, .handler = eq_post_handler};
  httpd_register_uri_handler(s_server, &eq_post_uri);
#endif

#ifdef CONFIG_AUDIO_PEQ
  httpd_uri_t peq_page_uri = {
      .uri = "/peq", .method = HTTP_GET, .handler = peq_page_handler};
  httpd_register_uri_handler(s_server, &peq_page_uri);

  httpd_uri_t peq_get_uri = {
      .uri = "/api/peq", .method = HTTP_GET, .handler = peq_get_handler};
  httpd_register_uri_handler(s_server, &peq_get_uri);

  httpd_uri_t peq_post_uri = {
      .uri = "/api/peq", .method = HTTP_POST, .handler = peq_post_handler};
  httpd_register_uri_handler(s_server, &peq_post_uri);

  httpd_uri_t peq_import_uri = {.uri = "/api/peq/import",
                                .method = HTTP_POST,
                                .handler = peq_import_handler};
  httpd_register_uri_handler(s_server, &peq_import_uri);
#endif

  log_stream_register(s_server);

  ESP_LOGI(TAG, "Web server started on port %d with captive portal support",
           port);
  return ESP_OK;
}

void web_server_stop(void) {
  if (s_server) {
    httpd_stop(s_server);
    s_server = NULL;
    ESP_LOGI(TAG, "Web server stopped");
  }
}
