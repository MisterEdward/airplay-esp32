// SPDX-License-Identifier: GPL-3.0-or-later
#include "hap_pairings.h"

#include <stdlib.h>
#include "audio_arbiter.h"
#include "audio_envelope.h"
#include "audio_output.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "rtsp_server.h"

static const char *TAG = "hk_store";
#define HK_NAMESPACE "fable_hk"
#define HK_KEY       "controllers"

static bool idle(void) {
  audio_arbiter_state_t arb;
  audio_output_stats_t out;
  rtsp_session_info_t client;
  audio_arbiter_get_state(&arb);
  audio_output_get_stats(&out);
  return !arb.airplay_playing && !arb.airplay_connected && !out.pause_pending &&
         out.envelope_state == ENVELOPE_SILENT &&
         !rtsp_server_get_session_info(&client);
}

// Keep NVS on an internal task stack, off RTSP and the timer service.
// Snapshot under the table lock. A concurrent change stays dirty.
static void save_task(void *arg) {
  (void)arg;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(2000));
    if (!hap_pairings_dirty() || !idle())
      continue;
    uint8_t *buf = malloc(HAP_BLOB_CAP);
    if (!buf)
      continue;
    uint32_t rev;
    size_t n = hap_pairings_snapshot(buf, HAP_BLOB_CAP, &rev);
    if (n && idle()) {
      nvs_handle_t h;
      esp_err_t err = nvs_open(HK_NAMESPACE, NVS_READWRITE, &h);
      if (err == ESP_OK) {
        err = nvs_set_blob(h, HK_KEY, buf, n);
        if (err == ESP_OK)
          err = nvs_commit(h);
        nvs_close(h);
      }
      if (err == ESP_OK) {
        hap_pairings_saved(rev);
        ESP_LOGI(TAG, "saved %zu bytes", n);
      } else {
        ESP_LOGW(TAG, "save deferred: %s", esp_err_to_name(err));
      }
    }
    free(buf);
  }
}

void hap_store_init(void) {
  nvs_handle_t h;
  esp_err_t err = nvs_open(HK_NAMESPACE, NVS_READONLY, &h);
  if (err == ESP_OK) {
    size_t n = HAP_BLOB_CAP;
    uint8_t *buf = malloc(n);
    err = buf ? nvs_get_blob(h, HK_KEY, buf, &n) : ESP_ERR_NO_MEM;
    if (err == ESP_OK && !hap_pairings_restore(buf, n))
      err = ESP_ERR_INVALID_RESPONSE;
    free(buf);
    nvs_close(h);
  }
  if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) {
    ESP_LOGW(TAG, "load failed: %s, RAM only", esp_err_to_name(err));
    return;
  }
  ESP_LOGI(TAG, "loaded %zu pairing(s)", hap_pairings_count());
  if (xTaskCreate(save_task, "hk_save", 4096, NULL, 1, NULL) != pdPASS)
    ESP_LOGW(TAG, "no save task, RAM only");
}
