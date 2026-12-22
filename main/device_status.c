#include "device_status.h"
#include "mdns_airplay.h"
#include "esp_heap_caps.h"
#include "stereo_lanes.h"

#include "audio_arbiter.h"
#include "audio_output.h"
#include "audio_receiver.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "audio_trace.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "fable_revision.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "hap_pairings.h"
#include "log_stream.h"
#include "ptp_clock.h"
#include "rtsp_events.h"
#include "rtsp_remote.h"
#include "rtsp_server.h"
#include "settings.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#ifdef CONFIG_USB_AUDIO_SOURCE
#include "usb_audio_source.h"
#endif
#ifdef CONFIG_USB_AUDIO_CAPTURE
#include "usb_audio_capture.h"
#endif

static const char *TAG = "status";

static rtsp_metadata_t s_meta;
static int64_t s_meta_us;
static mrp_progress_t s_progress;
static bool s_meta_valid;
static SemaphoreHandle_t s_lock;
static uint8_t *s_artwork;
static size_t s_artwork_len;
static metadata_artwork_format_t s_artwork_format;
static uint32_t s_artwork_seq;

static void clear_artwork_locked(void) {
  if (s_artwork) {
    heap_caps_free(s_artwork);
    s_artwork = NULL;
  }
  s_artwork_len = 0;
  s_artwork_format = METADATA_ARTWORK_JPEG;
  // Keep s_artwork_seq running: restarting it at 1 after a clear or a
  // reconnect would hand the next cover a key the UI may still hold.
}

static void on_rtsp_event(rtsp_event_t event, const rtsp_event_data_t *data,
                          void *user_data) {
  (void)user_data;
  if (!s_lock) {
    return;
  }
  xSemaphoreTake(s_lock, portMAX_DELAY);
  switch (event) {
  case RTSP_EVENT_METADATA:
    if (data) {
      // Senders deliver title/artist/album, progress, and artwork in separate
      // messages; merge so one update does not wipe the others or reset age_s.
      bool updated_meta = false;
      const rtsp_metadata_t *m = &data->metadata;
      if ((m->title[0] && strcmp(m->title, s_meta.title)) ||
          (m->artist[0] && strcmp(m->artist, s_meta.artist)) ||
          (m->album[0] && strcmp(m->album, s_meta.album)) ||
          (m->store_id && m->store_id != s_meta.store_id)) {
        s_meta.store_id = 0;
        s_meta.lyrics_available = false;
      }
      if (m->store_id && m->title[0])
        s_meta.store_id = m->store_id;
      if (data->metadata.title[0]) {
        strlcpy(s_meta.title, data->metadata.title, sizeof(s_meta.title));
        updated_meta = true;
      }
      if (data->metadata.artist[0]) {
        strlcpy(s_meta.artist, data->metadata.artist, sizeof(s_meta.artist));
        updated_meta = true;
      }
      if (data->metadata.album[0]) {
        strlcpy(s_meta.album, data->metadata.album, sizeof(s_meta.album));
        updated_meta = true;
      }
      if (data->metadata.duration_secs) {
        s_meta.duration_secs = data->metadata.duration_secs;
        s_meta.position_secs = data->metadata.position_secs;
        s_meta.position_fraction_ms = m->position_fraction_ms;
        mrp_progress_set(&s_progress, esp_timer_get_time());
        updated_meta = true;
      }
      if (data->metadata.clear_artwork) {
        clear_artwork_locked();
        s_meta.has_artwork = false;
      } else if (data->metadata.has_artwork && data->metadata.artwork &&
                 data->metadata.artwork_len > 0 &&
                 data->metadata.artwork_len <= METADATA_ARTWORK_MAX) {
        uint8_t *copy = heap_caps_malloc(data->metadata.artwork_len,
                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (copy) {
          memcpy(copy, data->metadata.artwork, data->metadata.artwork_len);
          if (s_artwork) {
            heap_caps_free(s_artwork);
          }
          s_artwork = copy;
          s_artwork_len = data->metadata.artwork_len;
          s_artwork_format = data->metadata.artwork_format;
          s_artwork_seq++;
          if (s_artwork_seq == 0) {
            s_artwork_seq = 1;
          }
          s_meta.has_artwork = true;
        }
      }
      if (updated_meta) {
        s_meta_us = esp_timer_get_time();
        s_meta_valid = true;
      } else if (s_meta.has_artwork && !s_meta_valid) {
        s_meta_us = esp_timer_get_time();
        s_meta_valid = true;
      }
    }
    break;
  case RTSP_EVENT_PAUSED:
  case RTSP_EVENT_PLAYING:
    mrp_progress_pause(&s_progress, esp_timer_get_time(),
                       event == RTSP_EVENT_PAUSED);
    break;
  case RTSP_EVENT_DISCONNECTED:
    s_progress = (mrp_progress_t){0};
    memset(&s_meta, 0, sizeof(s_meta));
    s_meta_valid = false;
    clear_artwork_locked();
    break;
  default:
    break;
  }
  xSemaphoreGive(s_lock);
}

bool device_status_metadata(rtsp_metadata_t *out, uint32_t *art_seq,
                            mrp_progress_t *progress) {
  if (!out || !art_seq || !progress || !s_lock)
    return false;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  *out = s_meta;
  *art_seq = s_artwork_seq;
  *progress = s_progress;
  bool valid = s_meta_valid;
  xSemaphoreGive(s_lock);
  return valid;
}

bool device_status_catalog(uint32_t seq, const char *title, const char *artist,
                           const char *album, uint64_t id, bool lyrics) {
  if (!s_lock || !seq || !id || !title || !*title || !artist || !*artist ||
      !album)
    return false;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  bool ok = s_meta_valid && s_artwork && seq == s_artwork_seq &&
            !strcmp(title, s_meta.title) && !strcmp(artist, s_meta.artist) &&
            !strcmp(album, s_meta.album) &&
            (!s_meta.store_id || s_meta.store_id == id);
  if (ok) {
    s_meta.store_id = id;
    s_meta.lyrics_available = lyrics;
  }
  xSemaphoreGive(s_lock);
  return ok;
}

bool device_status_artwork_matches(uint32_t seq) {
  if (!s_lock || !seq)
    return false;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  bool match = s_artwork && s_artwork_seq == seq;
  xSemaphoreGive(s_lock);
  return match;
}

bool device_status_copy_artwork(uint8_t **out_buf, size_t *out_len,
                                int *out_format) {
  return device_status_copy_artwork_seq(out_buf, out_len, out_format, 0);
}

bool device_status_copy_artwork_seq(uint8_t **out_buf, size_t *out_len,
                                    int *out_format, uint32_t seq) {
  if (!out_buf || !out_len || !out_format || !s_lock) {
    return false;
  }
  *out_buf = NULL;
  *out_len = 0;
  *out_format = 0;
  bool copied = false;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  if (s_artwork && s_artwork_len > 0 && (!seq || seq == s_artwork_seq)) {
    uint8_t *copy =
        heap_caps_malloc(s_artwork_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (copy) {
      memcpy(copy, s_artwork, s_artwork_len);
      *out_buf = copy;
      *out_len = s_artwork_len;
      *out_format = s_artwork_format;
      copied = true;
    }
  }
  xSemaphoreGive(s_lock);
  return copied;
}

esp_err_t device_status_init(void) {
  if (s_lock) {
    return ESP_OK;
  }
  s_lock = xSemaphoreCreateMutex();
  if (!s_lock) {
    return ESP_ERR_NO_MEM;
  }
  rtsp_events_register(on_rtsp_event, NULL);
  return ESP_OK;
}

static const char *source_name(audio_source_t src) {
  switch (src) {
  case AUDIO_SOURCE_AIRPLAY:
    return "airplay";
  case AUDIO_SOURCE_EXTERNAL:
    return "usb";
  default:
    return "none";
  }
}

static const char *envelope_name(int state) {
  switch (state) {
  case 1:
    return "fading_in";
  case 2:
    return "open";
  case 3:
    return "fading_out";
  default:
    return "silent";
  }
}

// Only device_status_ota_mark_valid_if_pending() changes the state of the
// running image, so read the flash once and not on every poll.
#define OTA_STATE_UNREAD INT32_MIN
static int s_ota_state = OTA_STATE_UNREAD;

static esp_err_t running_ota_state(const esp_partition_t *running,
                                   esp_ota_img_states_t *state) {
  int known = __atomic_load_n(&s_ota_state, __ATOMIC_RELAXED);
  if (known == OTA_STATE_UNREAD) {
    esp_err_t err = esp_ota_get_state_partition(running, state);
    if (err != ESP_OK)
      return err;
    // Not over a state that was just marked valid.
    if (__atomic_compare_exchange_n(&s_ota_state, &known, (int)*state, false,
                                    __ATOMIC_RELAXED, __ATOMIC_RELAXED))
      return ESP_OK;
  }
  *state = (esp_ota_img_states_t)known;
  return ESP_OK;
}

cJSON *device_status_build_json(void) {
  // Read before the reply itself takes memory.
  const unsigned ram = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  const size_t ram_free = heap_caps_get_free_size(ram);
  const size_t ram_min = heap_caps_get_minimum_free_size(ram);
  const size_t ram_largest = heap_caps_get_largest_free_block(ram);
  const size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
  cJSON *root = cJSON_CreateObject();

  // ---- output / source -------------------------------------------------
  audio_output_stats_t out;
  audio_output_get_stats(&out);
  cJSON *output = cJSON_CreateObject();
  cJSON_AddStringToObject(output, "source", source_name(out.active_source));
  cJSON_AddStringToObject(output, "envelope",
                          envelope_name(out.envelope_state));
  cJSON_AddBoolToObject(output, "pause_pending", out.pause_pending);
  cJSON_AddNumberToObject(output, "dma_underruns", out.dma_underruns);
  cJSON_AddNumberToObject(output, "source_starved", out.source_starved);
  cJSON_AddNumberToObject(output, "external_empty", out.external_empty);
  cJSON_AddNumberToObject(output, "fades_in", out.fades_in);
  cJSON_AddNumberToObject(output, "fades_out", out.fades_out);
  cJSON_AddNumberToObject(output, "flushes", out.flushes);
  cJSON_AddNumberToObject(output, "source_switches", out.source_switches);
  cJSON_AddNumberToObject(output, "sample_rate", CONFIG_OUTPUT_SAMPLE_RATE_HZ);
  cJSON_AddItemToObject(root, "output", output);

  audio_arbiter_state_t arb;
  audio_arbiter_get_state(&arb);
  cJSON *arbiter = cJSON_CreateObject();
  cJSON_AddBoolToObject(arbiter, "airplay_connected", arb.airplay_connected);
  cJSON_AddBoolToObject(arbiter, "airplay_playing", arb.airplay_playing);
  cJSON_AddBoolToObject(arbiter, "release_pending", arb.release_pending);
  cJSON_AddNumberToObject(arbiter, "hand_overs", arb.hand_overs);
  cJSON_AddItemToObject(root, "arbiter", arbiter);

  // ---- AirPlay session --------------------------------------------------
  rtsp_session_info_t sess;
  cJSON *airplay = cJSON_CreateObject();
  if (rtsp_server_get_session_info(&sess)) {
    cJSON_AddBoolToObject(airplay, "connected", true);
    cJSON_AddNumberToObject(airplay, "sid", sess.sid);
    cJSON_AddStringToObject(airplay, "sender_id", sess.source_id);
    cJSON_AddStringToObject(airplay, "sender_name", sess.source_name);
    cJSON_AddStringToObject(airplay, "sender_model", sess.source_model);
    cJSON_AddNumberToObject(airplay, "volume_db", sess.volume_db);
    cJSON_AddBoolToObject(airplay, "stream_active", sess.stream_active);
    cJSON_AddBoolToObject(airplay, "paused", sess.stream_paused);
    cJSON_AddNumberToObject(airplay, "protocol", sess.protocol_version);
    // The sender opened the event channel and the keys are there: play/pause
    // and track skip can be sent back to it (rtsp_remote.c)
    cJSON_AddBoolToObject(airplay, "web_controls", sess.stream_active);
    cJSON_AddBoolToObject(airplay, "remote", rtsp_remote_ready());
    cJSON_AddNumberToObject(airplay, "remote_last", rtsp_remote_last_result());
    cJSON_AddNumberToObject(
        airplay, "connected_s",
        (double)((esp_timer_get_time() - sess.connected_us) / 1000000LL));
  } else {
    cJSON_AddBoolToObject(airplay, "connected", false);
  }
  cJSON_AddItemToObject(root, "airplay", airplay);

  hap_peer_info_t *peers = calloc(HAP_PAIRINGS_MAX, sizeof(*peers));
  if (peers) {
    bool dirty;
    size_t n = hap_pairings_info(peers, &dirty);
    cJSON *hk = cJSON_AddObjectToObject(root, "homekit");
    hap_access_t access = hap_access_get();
    cJSON_AddBoolToObject(hk, "enabled", access.enabled);
    cJSON_AddNumberToObject(hk, "level", access.level);
    cJSON_AddNumberToObject(hk, "status_flags", mdns_status_flags());
    cJSON_AddBoolToObject(hk, "prefer_verify", mdns_fast_verify());
    cJSON_AddNumberToObject(hk, "count", n);
    cJSON_AddBoolToObject(hk, "dirty", dirty);
    cJSON *list = cJSON_AddArrayToObject(hk, "controllers");
    for (size_t i = 0; i < n; i++) {
      cJSON *peer = cJSON_CreateObject();
      cJSON_AddStringToObject(peer, "id", peers[i].id);
      cJSON_AddNumberToObject(peer, "permissions", peers[i].permissions);
      cJSON_AddItemToArray(list, peer);
    }
    free(peers);
  }

  // ---- Now playing -----------------------------------------------------
  cJSON *np = cJSON_CreateObject();
  if (s_lock) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    cJSON_AddBoolToObject(np, "valid", s_meta_valid);
    bool has_artwork = s_artwork && s_artwork_len > 0;
    cJSON_AddBoolToObject(np, "has_artwork", has_artwork);
    cJSON_AddNumberToObject(np, "artwork_seq", has_artwork ? s_artwork_seq : 0);
    if (s_meta_valid) {
      cJSON_AddStringToObject(np, "title", s_meta.title);
      if (s_meta.store_id)
        cJSON_AddNumberToObject(np, "store_id", (double)s_meta.store_id);
      if (s_meta.lyrics_available)
        cJSON_AddBoolToObject(np, "lyrics_available", true);
      cJSON_AddStringToObject(np, "artist", s_meta.artist);
      cJSON_AddStringToObject(np, "album", s_meta.album);
      cJSON_AddNumberToObject(np, "duration_s", s_meta.duration_secs);
      cJSON_AddNumberToObject(np, "position_s", s_meta.position_secs);
      if (s_progress.anchor_us && s_meta.duration_secs) {
        double seconds =
            s_meta.position_secs + s_meta.position_fraction_ms / 1000.0;
        double now = mrp_progress_position(s_progress, esp_timer_get_time(),
                                           seconds, s_meta.duration_secs);
        cJSON_AddNumberToObject(np, "playhead_s", now);
      }
      cJSON_AddNumberToObject(
          np, "age_s",
          (double)((esp_timer_get_time() - s_meta_us) / 1000000LL));
    }
    xSemaphoreGive(s_lock);
  }
  cJSON_AddItemToObject(root, "now_playing", np);

  // ---- Timing / sync (engine v2) -----------------------------------------
  audio_receiver_diag_t diag;
  audio_receiver_get_diag(&diag);
  cJSON *timing = cJSON_CreateObject();
  cJSON_AddStringToObject(timing, "state", diag.state);
  cJSON_AddStringToObject(timing, "wait", diag.wait);
  cJSON_AddBoolToObject(timing, "playing", diag.playing);
  cJSON_AddBoolToObject(timing, "scheduled", diag.scheduled);
  cJSON_AddNumberToObject(timing, "err_us", diag.err_us);
  cJSON_AddNumberToObject(timing, "raw_err_us", diag.raw_err_us);
  cJSON_AddNumberToObject(timing, "drift_ppm", diag.drift_ppm);
  cJSON_AddNumberToObject(timing, "trims", diag.trims);
  cJSON_AddNumberToObject(timing, "steps", diag.steps);
  cJSON_AddNumberToObject(timing, "buffered_blocks", diag.buffered_blocks);
  cJSON_AddNumberToObject(timing, "conceal_events", diag.conceal_events);
  cJSON_AddNumberToObject(timing, "concealed_ms", diag.concealed_ms);
  cJSON_AddNumberToObject(timing, "start_attempts", diag.start_attempts);
  cJSON_AddNumberToObject(timing, "packets_received", diag.packets_received);
  cJSON_AddNumberToObject(timing, "packets_dropped", diag.packets_dropped);
  cJSON_AddNumberToObject(timing, "decrypt_errors", diag.decrypt_errors);
  audio_trace_status_t trace;
  audio_trace_status(&trace);
  cJSON_AddNumberToObject(timing, "last_packet_age_ms", trace.packet_ms);
  cJSON_AddNumberToObject(timing, "last_pcm_age_ms", trace.decode_ms);
  cJSON_AddNumberToObject(timing, "dropout_count", trace.dropouts);
  cJSON_AddNumberToObject(timing, "dropout_ms", trace.dropout_ms);
  cJSON_AddStringToObject(timing, "dropout_cause",
                          trace.cause ? trace.cause : "");
  cJSON_AddNumberToObject(timing, "trace_lost", trace.lost);
  cJSON_AddNumberToObject(timing, "recovery_requests", trace.recovery_requests);
  cJSON_AddNumberToObject(timing, "resumed", trace.resumed);
  cJSON_AddNumberToObject(timing, "startup_ms", trace.startup_ms);
  cJSON_AddNumberToObject(timing, "setup_ms", trace.setup_ms);
  cJSON_AddNumberToObject(timing, "ready_ms", trace.ready_ms);
  cJSON_AddNumberToObject(timing, "data_ms", trace.data_ms);
  cJSON_AddNumberToObject(timing, "anchor_ms", trace.anchor_ms);
  cJSON_AddNumberToObject(timing, "ready_to_sample_ms",
                          trace.ready_to_sample_ms);
  cJSON_AddNumberToObject(timing, "seek_ms", trace.seek_ms);
  const audio_history_stats_t *h = &diag.history;
  cJSON *history = cJSON_AddObjectToObject(timing, "history");
  if (history) {
    cJSON_AddNumberToObject(history, "armed", h->armed);
    cJSON_AddNumberToObject(history, "miss_snapshot", h->miss_snapshot);
    cJSON_AddNumberToObject(history, "miss_window", h->miss_window);
    cJSON_AddNumberToObject(history, "miss_epoch", h->miss_epoch);
    cJSON_AddNumberToObject(history, "miss_disabled", h->miss_disabled);
    cJSON_AddNumberToObject(history, "miss_discontinuity",
                            h->miss_discontinuity);
    cJSON_AddStringToObject(history, "last", h->last ? h->last : "none");
    cJSON_AddNumberToObject(history, "past_frames", h->past_frames);
    cJSON_AddNumberToObject(history, "available_frames", h->available_frames);
    cJSON_AddNumberToObject(history, "served_frames", h->served_frames);
  }
  cJSON_AddItemToObject(root, "timing", timing);
  cJSON *memory = cJSON_AddObjectToObject(root, "memory");
  if (memory) {
#ifdef FABLE_PIE
    cJSON_AddBoolToObject(memory, "stereo_simd", fable_pie_ready);
#endif
    cJSON_AddNumberToObject(memory, "ram_free", ram_free);
    cJSON_AddNumberToObject(memory, "ram_min", ram_min);
    cJSON_AddNumberToObject(memory, "ram_largest", ram_largest);
    cJSON_AddNumberToObject(memory, "psram_free", psram_free);
  }

  ptp_stats_t ps;
  ptp_clock_get_stats(&ps);
  cJSON *ptp = cJSON_CreateObject();
  cJSON_AddBoolToObject(ptp, "locked", ptp_clock_is_locked());
  char clk[20];
  snprintf(clk, sizeof(clk), "%016llx",
           (unsigned long long)ptp_clock_get_tracked_clock_id());
  cJSON_AddStringToObject(ptp, "clock", clk);
  cJSON_AddNumberToObject(ptp, "sync_count", ps.sync_count);
  cJSON_AddNumberToObject(ptp, "outliers", ps.outlier_count);
  cJSON_AddNumberToObject(ptp, "steps", ps.step_count);
  cJSON_AddNumberToObject(ptp, "rejoins", ps.rejoin_count);
  cJSON_AddNumberToObject(ptp, "last_sample_age_ms",
                          (int32_t)ps.last_sample_age_ms);
  cJSON_AddNumberToObject(ptp, "last_sync_age_ms",
                          (double)(int32_t)ps.last_sync_age_ms);
  cJSON_AddNumberToObject(
      ptp, "gap_us",
      (double)((ps.last_offset_ns - ps.filtered_offset_ns) / 1000LL));
  cJSON_AddItemToObject(root, "ptp", ptp);

  // ---- USB / PC ---------------------------------------------------------
  cJSON *usb = cJSON_CreateObject();
#ifdef CONFIG_USB_AUDIO_SOURCE
  usb_audio_stats_t us;
  usb_audio_source_get_stats(&us);
  cJSON_AddBoolToObject(usb, "available", true);
  cJSON_AddStringToObject(usb, "pc_state",
                          us.host_state == USB_HOST_ACTIVE      ? "on"
                          : us.host_state == USB_HOST_SUSPENDED ? "asleep"
                                                                : "off");
  cJSON_AddBoolToObject(usb, "bus_connected", us.bus_connected);
  cJSON_AddBoolToObject(usb, "mounted", us.mounted);
  cJSON_AddBoolToObject(usb, "streaming", us.streaming);
  cJSON_AddBoolToObject(usb, "remote_wakeup_armed", us.remote_wakeup_armed);
  cJSON_AddNumberToObject(usb, "ring_ms",
                          (double)us.ring_frames * 1000.0 /
                              CONFIG_OUTPUT_SAMPLE_RATE_HZ);
  cJSON_AddNumberToObject(usb, "ring_target_ms",
                          (double)us.ring_target * 1000.0 /
                              CONFIG_OUTPUT_SAMPLE_RATE_HZ);
  cJSON_AddNumberToObject(usb, "underruns", us.underruns);
  cJSON_AddNumberToObject(usb, "overruns", us.overruns);
  cJSON_AddNumberToObject(usb, "trims", us.trims);
  cJSON_AddNumberToObject(usb, "packets", us.packets);
  cJSON_AddBoolToObject(usb, "host_is_windows", us.host_is_windows);
  cJSON_AddStringToObject(usb, "feedback_mode", us.feedback_mode);
  cJSON_AddStringToObject(usb, "feedback_format",
                          us.feedback_10_14 ? "10.14" : "16.16");
  cJSON_AddNumberToObject(usb, "discarded_kb", us.discarded_bytes / 1024);
  cJSON_AddNumberToObject(usb, "volume_q15", us.volume_q15);
  cJSON_AddBoolToObject(usb, "muted", us.muted);
#ifdef CONFIG_USB_AUDIO_CAPTURE
  // Debug capture (GET /api/debug/capture has the full set).
  usb_audio_capture_stats_t cs;
  usb_audio_capture_get_stats(&cs);
  cJSON *cap = cJSON_CreateObject();
  cJSON_AddBoolToObject(cap, "on", cs.enabled);
  cJSON_AddBoolToObject(cap, "dac_mute", audio_output_get_dac_mute());
  cJSON_AddBoolToObject(cap, "host_streaming", cs.host_streaming);
  cJSON_AddNumberToObject(cap, "tapped_frames", cs.tapped_frames);
  cJSON_AddNumberToObject(cap, "dropped_frames", cs.dropped_frames);
  cJSON_AddNumberToObject(cap, "underruns", cs.underruns);
  cJSON_AddItemToObject(usb, "capture", cap);
#endif
#else
  cJSON_AddBoolToObject(usb, "available", false);
#endif
  char wol[24] = {0};
  if (settings_get_wol_mac(wol, sizeof(wol)) == ESP_OK) {
    cJSON_AddStringToObject(usb, "wol_mac", wol);
  } else {
    cJSON_AddStringToObject(usb, "wol_mac", "");
  }
  cJSON_AddItemToObject(root, "pc", usb);

  // ---- Firmware ----------------------------------------------------------
  cJSON *fw = cJSON_CreateObject();
  const esp_app_desc_t *app = esp_app_get_description();
  cJSON_AddStringToObject(fw, "version", app->version);
  cJSON_AddStringToObject(fw, "built", app->date);
  cJSON_AddStringToObject(fw, "commit", FABLE_COMMIT);
  cJSON_AddStringToObject(fw, "build_time", FABLE_BUILD_TIME);
  const esp_partition_t *running = esp_ota_get_running_partition();
  esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
  if (running && running_ota_state(running, &state) == ESP_OK) {
    cJSON_AddStringToObject(fw, "ota_state",
                            state == ESP_OTA_IMG_PENDING_VERIFY
                                ? "pending_verify"
                            : state == ESP_OTA_IMG_VALID ? "valid"
                            : state == ESP_OTA_IMG_NEW   ? "new"
                                                         : "undefined");
    cJSON_AddStringToObject(fw, "partition", running->label);
  }
  cJSON_AddNumberToObject(fw, "uptime_s",
                          (double)(esp_timer_get_time() / 1000000LL));
  // The journal's own timestamp clock: maps its lines to wall time.
  cJSON_AddNumberToObject(fw, "log_ms", (double)esp_log_timestamp());
  cJSON_AddNumberToObject(fw, "log_journal_kb",
                          log_stream_journal_used() / 1024);
  cJSON_AddItemToObject(root, "firmware", fw);

  cJSON_AddBoolToObject(root, "success", true);
  return root;
}

void device_status_ota_mark_valid_if_pending(const char *reason) {
  const esp_partition_t *running = esp_ota_get_running_partition();
  esp_ota_img_states_t state;
  if (!running || esp_ota_get_state_partition(running, &state) != ESP_OK) {
    return;
  }
  if (state == ESP_OTA_IMG_PENDING_VERIFY) {
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err == ESP_OK)
      __atomic_store_n(&s_ota_state, (int)ESP_OTA_IMG_VALID, __ATOMIC_RELAXED);
    ESP_LOGI(TAG, "OTA image on %s marked valid (%s): %s", running->label,
             reason, esp_err_to_name(err));
  }
}
