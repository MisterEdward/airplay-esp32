#include "audio_arbiter.h"

#include "audio_output.h"
#include "rtsp_events.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "led.h"

#ifdef CONFIG_USB_AUDIO_SOURCE
#include "usb_audio_source.h"
#endif

static const char *TAG = "arbiter";

// RTSP and esp_timer run on different tasks. Serialize the decision and
// both output requests, never the I2S render loop.
static StaticSemaphore_t s_lock_storage;
static SemaphoreHandle_t s_lock;
static audio_source_t s_requested;
static int64_t s_release_at;
static bool s_usb_available;
static audio_arbiter_state_t s_state;
static esp_timer_handle_t s_release_timer;

static void give_to(audio_source_t src, const char *why) {
  s_requested = src;
  audio_output_select_source(src);
#ifdef CONFIG_USB_AUDIO_SOURCE
  usb_audio_source_set_active(src == AUDIO_SOURCE_EXTERNAL);
#endif
  s_state.hand_overs++;
  s_state.last_change_us = esp_timer_get_time();
  ESP_LOGI(TAG, "Output -> %s (%s)",
           src == AUDIO_SOURCE_AIRPLAY    ? "AirPlay"
           : src == AUDIO_SOURCE_EXTERNAL ? "USB"
                                          : "none",
           why);
}

#ifdef CONFIG_USB_AUDIO_SOURCE
// The LED is event-driven for AirPlay; USB has no session events, so poll
// its streaming flag at a human rate.
static esp_timer_handle_t s_led_poll_timer;
static void led_poll_cb(void *arg) {
  (void)arg;
  usb_audio_stats_t st;
  usb_audio_source_get_stats(&st);
  led_set_external_playing(
      audio_output_active_source() == AUDIO_SOURCE_EXTERNAL && st.streaming);
}
#endif

static void release_timer_cb(void *arg) {
  (void)arg;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  // An old callback may already be queued when a sender reconnects and
  // disconnects again. It cannot consume the new grace period.
  if (s_state.release_pending && !s_state.airplay_connected &&
      esp_timer_get_time() >= s_release_at) {
    s_state.release_pending = false;
    give_to(AUDIO_SOURCE_EXTERNAL, "AirPlay gone for 3 s");
  }
  xSemaphoreGive(s_lock);
}

static void on_rtsp_event(rtsp_event_t event, const rtsp_event_data_t *data,
                          void *user_data) {
  (void)data;
  (void)user_data;
  if (event != RTSP_EVENT_CLIENT_CONNECTED && event != RTSP_EVENT_PLAYING &&
      event != RTSP_EVENT_PAUSED && event != RTSP_EVENT_DISCONNECTED)
    return;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  switch (event) {
  case RTSP_EVENT_CLIENT_CONNECTED:
  case RTSP_EVENT_PLAYING:
  case RTSP_EVENT_PAUSED:
    s_state.airplay_connected = true;
    s_state.airplay_playing = event == RTSP_EVENT_PLAYING;
    if (s_state.release_pending) {
      esp_timer_stop(s_release_timer);
      s_state.release_pending = false;
      ESP_LOGI(TAG, "AirPlay back within grace period; USB stays parked");
    }
    // The renderer may still be fading AirPlay out for a pending USB
    // request. Revoke that request even while AirPlay is still audible.
    if (s_requested != AUDIO_SOURCE_AIRPLAY) {
      give_to(AUDIO_SOURCE_AIRPLAY, event == RTSP_EVENT_CLIENT_CONNECTED
                                        ? "AirPlay client connected"
                                        : "AirPlay session active");
    }
    break;
  case RTSP_EVENT_DISCONNECTED:
    s_state.airplay_connected = false;
    s_state.airplay_playing = false;
    if (s_usb_available && !s_state.release_pending) {
      const int64_t grace_us = AIRPLAY_RELEASE_GRACE_MS * 1000LL;
      s_release_at = esp_timer_get_time() + grace_us;
      if (esp_timer_start_once(s_release_timer, grace_us) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to arm USB release timer");
        break;
      }
      s_state.release_pending = true;
      ESP_LOGI(TAG, "AirPlay disconnected; releasing to USB in %d ms",
               AIRPLAY_RELEASE_GRACE_MS);
    }
    break;
  default:
    break;
  }
  xSemaphoreGive(s_lock);
}

esp_err_t audio_arbiter_init(bool usb_available) {
  s_lock = xSemaphoreCreateMutexStatic(&s_lock_storage);
  if (!s_lock)
    return ESP_ERR_NO_MEM;
  s_usb_available = usb_available;
  const esp_timer_create_args_t args = {
      .callback = release_timer_cb,
      .name = "arb_release",
  };
  esp_err_t err = esp_timer_create(&args, &s_release_timer);
  if (err != ESP_OK) {
    return err;
  }
#ifdef CONFIG_USB_AUDIO_SOURCE
  if (usb_available) {
    const esp_timer_create_args_t poll = {.callback = led_poll_cb,
                                          .name = "arb_led"};
    if (esp_timer_create(&poll, &s_led_poll_timer) == ESP_OK) {
      esp_timer_start_periodic(s_led_poll_timer, 500000);
    }
  }
#endif
  // Nobody is connected at boot: USB (if present) may have the speaker.
  xSemaphoreTake(s_lock, portMAX_DELAY);
  give_to(usb_available ? AUDIO_SOURCE_EXTERNAL : AUDIO_SOURCE_AIRPLAY, "boot");
  xSemaphoreGive(s_lock);
  rtsp_events_register(on_rtsp_event, NULL);
  return ESP_OK;
}

void audio_arbiter_get_state(audio_arbiter_state_t *out) {
  if (!out)
    return;
  if (!s_lock) {
    *out = (audio_arbiter_state_t){0};
    return;
  }
  xSemaphoreTake(s_lock, portMAX_DELAY);
  *out = s_state;
  xSemaphoreGive(s_lock);
}
