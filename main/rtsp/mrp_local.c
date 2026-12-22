// SPDX-License-Identifier: GPL-3.0-or-later
// Music on macOS may accept a MediaRemote stream but have no AVOutputContext
// delegate to receive its data. Let a real source answer first. On silence
// only, use the same Now Playing data and remote as the Fable web card.
#include "mrp_local.h"
#include "device_status.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "mdns_airplay.h"
#include "mrp_codec.h"
#include "mrp_progress.h"
#if defined(CONFIG_IDF_TARGET_ESP32S3) && defined(CONFIG_FABLE_HIFI)
#include "mrp_artwork.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#define PREVIEW_CAP (48 * 1024)
#endif
#include "plist.h"
#include "rtsp_relay.h"
#include "rtsp_remote.h"
#include "rtsp_server.h"
#include "settings.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "mrp_relay";
#define LOCAL_STREAMS 8
#define HELLO_WAIT_US 500000
// Music sent the cover 30-90 ms before the title on some transitions.
// Allow an extra controller poll without sleeping in the RTSP task.
#define COVER_LEAD_US 250000

typedef struct {
  uint32_t stream;
  int64_t deadline;
  char id[65];
  bool now_playing, volume_updates, output_updates;
  float volume;
  uint32_t revision, cover_seq;
  bool lyrics_announced;
  int64_t cover_due;
} local_stream_t;

// All state is private to one controller task. Keep snapshots in PSRAM
// rather than on the 8 KiB RTSP stack.
struct mrp_local {
  mrp_profile_t profile;
  uint32_t owner, revision, art_seq;
  char name[64], group[64], output[37], item[40], endpoint[37];
  char sender_group[64], art_id[37];
  bool waiting_for_cover;
  uint32_t pending_seq;
  int64_t pending_until;
  rtsp_metadata_t meta;
  mrp_progress_t progress;
  mrp_state_t state;
  local_stream_t streams[LOCAL_STREAMS];
};

#ifdef PREVIEW_CAP
// Only controller tasks take this mutex. Never hold the metadata lock while
// converting or the preview lock while sending to a socket.
static SemaphoreHandle_t preview_lock;
static uint32_t preview_seq;
static uint8_t *preview;
static size_t preview_len;
#endif

void mrp_local_init(void) {
#ifdef PREVIEW_CAP
  if (!preview_lock)
    preview_lock = xSemaphoreCreateMutex();
#endif
}

// Return an owned copy, just like the unscaled web path. A stale snapshot
// must fail even when we already have a preview for that sequence.
static bool copy_cover(uint32_t seq, uint8_t **out, size_t *len) {
  int format;
#ifndef PREVIEW_CAP
  return device_status_copy_artwork_seq(out, len, &format, seq);
#else
  if (!preview_lock)
    return device_status_copy_artwork_seq(out, len, &format, seq);
  xSemaphoreTake(preview_lock, portMAX_DELAY);
  bool ok = false;
  uint8_t *original = NULL;
  size_t size = 0;
  if (preview_seq != seq || !preview_len) {
    if (!device_status_copy_artwork_seq(&original, &size, &format, seq))
      goto done;
    if (size > PREVIEW_CAP && preview_seq != seq) {
      if (!preview)
        preview = heap_caps_aligned_calloc(16, 1, PREVIEW_CAP,
                                           MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (preview) {
        int64_t start = esp_timer_get_time();
        preview_seq = seq;
        preview_len = mrp_artwork_preview(original, size, preview, PREVIEW_CAP);
        ESP_LOGD(TAG, "preview seq=%u %u -> %u in %u ms", (unsigned)seq,
                 (unsigned)size, (unsigned)preview_len,
                 (unsigned)((esp_timer_get_time() - start) / 1000));
        (void)start;
      }
    }
  }
  if (!device_status_artwork_matches(seq))
    goto done;
  if (preview_seq == seq && preview_len) {
    *out = heap_caps_malloc(preview_len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (*out) {
      memcpy(*out, preview, preview_len);
      *len = preview_len;
      ok = true;
      goto done;
    }
  }
  if (original) {
    *out = original;
    *len = size;
    original = NULL;
    ok = true;
  }
done:
  free(original);
  xSemaphoreGive(preview_lock);
  return ok;
#endif
}

// The native relay stays enabled independently of this Mac-only fallback.
static bool enabled = true;
static mrp_profile_t requested_profile;

void mrp_local_set_profile(mrp_profile_t profile) {
  __atomic_store_n(&requested_profile, profile, __ATOMIC_RELEASE);
}

mrp_profile_t mrp_local_profile(void) {
  return __atomic_load_n(&requested_profile, __ATOMIC_ACQUIRE);
}

void mrp_local_set_enabled(bool on) {
  __atomic_store_n(&enabled, on, __ATOMIC_RELEASE);
}

bool mrp_local_enabled(void) {
  return __atomic_load_n(&enabled, __ATOMIC_ACQUIRE);
}

bool mrp_local_should_close(rtsp_conn_t *conn) {
  struct mrp_local *l = conn->rc_local;
  if (!l || (mrp_local_enabled() && l->profile == mrp_local_profile()))
    return false;
  // Only reconnect controllers which already received a local reply.
  // Never switch between responders in the middle of an MRP stream.
  for (size_t i = 0; i < LOCAL_STREAMS; ++i)
    if (l->streams[i].stream && !l->streams[i].deadline)
      return true;
  return false;
}

static void uuid(char out[37]) {
  uint32_t a[4];
  esp_fill_random(a, sizeof(a));
  snprintf(out, 37, "%08X-%04X-4%03X-%04X-%04X%08X", (unsigned)a[0],
           (unsigned)(a[1] >> 16), (unsigned)(a[1] & 4095),
           (unsigned)(0x8000 | ((a[2] >> 16) & 16383)),
           (unsigned)(a[2] & 65535), (unsigned)a[3]);
}

static bool snapshot(struct mrp_local *l) {
  rtsp_session_info_t session;
  if (!mrp_local_enabled() || !rtsp_server_get_session_info(&session) ||
      session.sid != l->owner || !mdns_airplay_relay_offered())
    return false;
  rtsp_metadata_t meta = {0};
  uint32_t seq = 0;
  mrp_progress_t progress = {0};
  device_status_metadata(&meta, &seq, &progress);
  mrp_state_t *s = &l->state;
  float volume = (session.volume_db + 30.f) / 30.f;
  bool item = !l->revision || strcmp(meta.title, l->meta.title) ||
              strcmp(meta.artist, l->meta.artist) ||
              strcmp(meta.album, l->meta.album) ||
              (meta.store_id && l->meta.store_id &&
               meta.store_id != l->meta.store_id);
  // If a replacement JPEG arrives while the previous title is still
  // current, keep it pending. Consuming its sequence here would make the
  // following title wait for a second copy which Music may never send.
  if (meta.has_artwork && s->has_art && !item && seq != l->art_seq) {
    int64_t now = esp_timer_get_time();
    if (l->pending_seq != seq) {
      l->pending_seq = seq;
      l->pending_until = now + COVER_LEAD_US;
    }
    if (now < l->pending_until)
      seq = l->art_seq;
  }
  if (seq != l->art_seq || !meta.has_artwork)
    l->pending_seq = 0;
  if (item) {
    uuid(l->item);
    for (size_t i = 0; i < LOCAL_STREAMS; ++i)
      l->streams[i].lyrics_announced = false;
  }
  // In the other order, do not attach the previous song's cover to the
  // new item. Title, transport and volume changes are still immediate.
  if (seq != l->art_seq || !meta.has_artwork)
    l->waiting_for_cover = false;
  else if (item && l->revision && l->meta.title[0])
    l->waiting_for_cover = true;
  if (l->waiting_for_cover)
    meta.has_artwork = false;
  if (meta.has_artwork && (!s->has_art || seq != l->art_seq))
    uuid(l->art_id);
  // Music resends the cover on resume. A pending queue request must
  // still resolve to the same song even if the image arrived separately.
  if (item || seq != l->art_seq || session.stream_paused != s->paused ||
      meta.store_id != s->store_id ||
      meta.lyrics_available != s->lyrics_available ||
      meta.has_artwork != s->has_art || meta.duration_secs != s->duration ||
      meta.position_secs != l->meta.position_secs ||
      progress.anchor_us != l->progress.anchor_us)
    ++l->revision;
  l->art_seq = seq;
  l->meta = meta;
  l->progress = progress;
  *s = (mrp_state_t){
      .profile = l->profile,
      .name = l->name,
      .model = mdns_airplay_model(),
      .group = l->group,
      .sender_group = l->sender_group,
      .output = l->output,
      .endpoint = l->endpoint,
      .item = l->item,
      .art_id = l->art_id,
      .title = l->meta.title,
      .artist = l->meta.artist,
      .album = l->meta.album,
      .store_id = meta.store_id,
      .lyrics_available = meta.lyrics_available,
      .duration = meta.duration_secs,
      .position = mrp_progress_position(
          progress, esp_timer_get_time(),
          meta.position_secs + meta.position_fraction_ms / 1000.0,
          meta.duration_secs),
      .paused = session.stream_paused,
      .has_art = meta.has_artwork,
      .volume = volume};
  return true;
}

static bool send_frame(rtsp_conn_t *conn, local_stream_t *slot, unsigned type,
                       const mrp_request_t *req, bool ok) {
  mrp_state_t state = conn->rc_local->state;
  struct mrp_local *l = conn->rc_local;
  bool queue = type == MRP_STATE && req && req->type == MRP_QUEUE;
  bool match = queue && mrp_queue_matches(req, state.item);
  uint8_t *art = NULL;
  // Only the delayed cover path requests image bytes for an item update.
  if ((type == MRP_UPDATE_ITEM && slot->cover_seq != l->art_seq) ||
      (match && state.has_art && (req->artwork_width || req->artwork_height))) {
    if (copy_cover(l->art_seq, &art, &state.art_len)) {
      state.art = art;
    } else if (type == MRP_UPDATE_ITEM) {
      return false;
    }
  }
  if (queue)
    ESP_LOGD(TAG, "sid=%u queue %dx%d metadata=%d artwork=%u by_id=%d "
                  "match=%d lyrics_available=%d",
             (unsigned)conn->sid, req->artwork_width, req->artwork_height,
             req->include_metadata, (unsigned)state.art_len, req->by_id,
             match, match && state.lyrics_available);
  size_t cap = 2048 + state.art_len + (req ? req->request_len : 0);
  uint8_t *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  char id[37];
  uuid(id);
  size_t n = buf ? mrp_encode(buf, cap, type, id, req, &state, ok) : 0;
  free(art);
  bool sent = n && rtsp_relay_write_local(conn, slot->stream, buf, n);
  free(buf);
  if (sent && state.art_len) {
    slot->cover_seq = conn->rc_local->art_seq;
    slot->cover_due = 0;
  }
  ESP_LOGD(TAG, "Local -> controller %u type %u bytes %u sent=%d",
           (unsigned)slot->stream, type, (unsigned)n, sent);
  return sent;
}

// A native subscription gets one event containing a run of framed
// protobufs. Publish a consistent snapshot so the player, queue and
// volume belong to the same subscription, even during a track change.
static void publish(rtsp_conn_t *conn, local_stream_t *slot, bool initial) {
  struct mrp_local *l = conn->rc_local;
  bool volume =
      slot->volume_updates && (initial || l->state.volume != slot->volume);
  bool track = slot->now_playing && l->meta.title[0] &&
               (initial || l->revision != slot->revision);
  bool output = initial && slot->output_updates;
  if (!volume && !track && !output)
    return;
  unsigned types[8];
  size_t count = 0;
  if (output)
    types[count++] = MRP_OUTPUT;
  if (initial && volume) {
    types[count++] = MRP_AVAILABLE;
    types[count++] = MRP_CAPABILITIES;
  }
  if (volume)
    types[count++] = MRP_VOLUME;
  if (track) {
    if (initial || !slot->revision) {
      types[count++] = MRP_CLIENT;
      types[count++] = MRP_UPDATE_CLIENT;
      types[count++] = MRP_PLAYER;
    }
    types[count++] = MRP_STATE;
  }
  const size_t cap = 4096;
  uint8_t *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!buf)
    return;
  size_t used = 0;
  for (size_t i = 0; i < count; ++i) {
    char id[37];
    uuid(id);
    size_t n =
        mrp_encode(buf + used, cap - used, types[i], id, NULL, &l->state, true);
    if (!n) {
      free(buf);
      return;
    }
    used += n;
  }
  bool sent = rtsp_relay_write_local(conn, slot->stream, buf, used);
  free(buf);
  if (sent) {
    if (volume)
      slot->volume = l->state.volume;
    if (track) {
      slot->revision = l->revision;
      // Give queue requests priority. A controller already displaying the
      // previous item may never request the replacement after a skip.
      if (l->state.has_art && slot->cover_seq != l->art_seq)
        slot->cover_due = esp_timer_get_time() + 750000;
    }
  }
  ESP_LOGD(TAG, "sid=%u update track=%d volume=%d frames=%u bytes=%u sent=%d",
           (unsigned)conn->sid, track, volume, (unsigned)count, (unsigned)used,
           sent);
}

void mrp_local_forget_stream(rtsp_conn_t *conn, uint32_t stream) {
  struct mrp_local *l = conn->rc_local;
  if (!l)
    return;
  for (size_t i = 0; i < LOCAL_STREAMS; ++i) {
    if (l->streams[i].stream == stream)
      l->streams[i] = (local_stream_t){0};
  }
}

void mrp_local_poll(rtsp_conn_t *conn) {
  struct mrp_local *l = conn->rc_local;
  if (l && !mrp_local_enabled()) {
    for (size_t i = 0; i < LOCAL_STREAMS; ++i)
      if (l->streams[i].deadline)
        l->streams[i] = (local_stream_t){0};
    return;
  }
  if (!l || conn->rc_event_client < 0 || !snapshot(l))
    return;
  int64_t now = esp_timer_get_time();
  for (size_t i = 0; i < LOCAL_STREAMS; ++i) {
    local_stream_t *slot = &l->streams[i];
    if (!slot->stream)
      continue;
    if (slot->deadline && now >= slot->deadline) {
      if (!rtsp_relay_claim_silent(conn, slot->stream)) {
        slot->stream = 0;
        continue;
      }
      mrp_request_t req = {.type = MRP_DEVICE};
      strlcpy(req.id, slot->id, sizeof(req.id));
      slot->deadline = 0;
      ESP_LOGD(TAG, "No Mac reply, answering controller %u locally pod=%d",
               (unsigned)slot->stream, (int)l->profile);
      send_frame(conn, slot, MRP_DEVICE, &req, true);
    }
    if (slot->now_playing || slot->volume_updates)
      publish(conn, slot, false);
    // Only the opt-in catalog hint sets lyrics_available. Wait for the
    // current state and cover to arrive before refreshing the same item.
    if (!l->state.lyrics_available) {
      slot->lyrics_announced = false;
    } else if (slot->now_playing && !slot->lyrics_announced &&
               slot->revision == l->revision && l->state.store_id &&
               l->state.has_art && slot->cover_seq == l->art_seq &&
               !l->pending_seq && device_status_artwork_matches(l->art_seq)) {
      slot->lyrics_announced =
          send_frame(conn, slot, MRP_UPDATE_ITEM, NULL, true);
      ESP_LOGD(TAG, "sid=%u catalog item update seq=%u sent=%d",
               (unsigned)conn->sid, (unsigned)l->art_seq,
               slot->lyrics_announced);
    }
    if (slot->cover_due && now >= slot->cover_due) {
      slot->cover_due = 0;
      if (slot->now_playing && l->state.has_art &&
          slot->revision == l->revision && slot->cover_seq != l->art_seq &&
          !l->pending_seq) {
        send_frame(conn, slot, MRP_UPDATE_ITEM, NULL, true);
        // Return to select and drain sockets before another large write.
        break;
      }
    }
  }
}

static void process(rtsp_conn_t *conn, local_stream_t *slot,
                    const mrp_request_t *r) {
  struct mrp_local *l = conn->rc_local;
  if (!snapshot(l))
    return;
  ESP_LOGD(TAG, "sid=%u controller %u -> local type %u command=%u",
           (unsigned)conn->sid, (unsigned)slot->stream, (unsigned)r->type,
           (unsigned)r->command);
  switch (r->type) {
  case MRP_DEVICE:
    send_frame(conn, slot, MRP_DEVICE, r, true);
    break;
  case MRP_SUBSCRIBE:
    ESP_LOGD(TAG, "sid=%u subscribe player=%d volume=%d output=%d",
             (unsigned)conn->sid, r->now_playing, r->volume_updates,
             r->output_updates);
    slot->now_playing = r->now_playing;
    slot->volume_updates = r->volume_updates;
    slot->output_updates = r->output_updates;
    if (!slot->now_playing)
      slot->revision = 0;
    publish(conn, slot, true);
    if (r->id[0])
      send_frame(conn, slot, 0, r, true);
    break;
  case MRP_QUEUE:
    if (r->include_lyrics)
      ESP_LOGD(TAG, "sid=%u requested lyrics", (unsigned)conn->sid);
    send_frame(conn, slot, MRP_STATE, r, true);
    break;
  case MRP_COMMAND: {
    // MRP 1..6 (play through previous) maps to AirPlay commands 0..5.
    bool ok = r->command >= 1 && r->command <= 6 &&
              rtsp_remote_send_command_to(l->owner, r->command - 1);
    if (r->command == MRP_SEEK_TO_POSITION && r->has_seek &&
        l->state.duration && r->seek_seconds <= l->state.duration) {
      // Only a new progress report from Music moves the published clock.
      ok = rtsp_remote_seek(l->owner, r->seek_seconds);
      ESP_LOGD(TAG, "sid=%u seek %.3f s accepted=%d", (unsigned)conn->sid,
               r->seek_seconds, ok);
    }
    send_frame(conn, slot, MRP_RESULT, r, ok);
    break;
  }
  case MRP_SET_VOLUME: {
    bool target = !r->output[0] || !strcmp(r->output, l->output) ||
                  !strcmp(r->output, l->group);
    // Mac Music acknowledges a volume event without ever sending back
    // SET_PARAMETER. Use the same ramp and per-sender level as that path.
    bool ok = target && rtsp_server_set_controller_volume(
                            l->owner, (r->volume - 1.f) * 30.f);
    if (r->id[0])
      send_frame(conn, slot, 0, r, ok);
    break;
  }
  default:
    if (r->id[0])
      send_frame(conn, slot, 0, r, r->type == MRP_CONNECTION);
  }
}

bool mrp_local_handle(rtsp_conn_t *conn, uint32_t stream, const uint8_t *body,
                      size_t len) {
  if (!conn->encrypted_mode || !conn->remote_control_only || !stream ||
      stream > conn->rc_stream_cnt || !body)
    return false;
  struct mrp_local *l = conn->rc_local;
  if (!l) {
    rtsp_session_info_t session;
    if (!mrp_local_enabled() || !rtsp_server_get_session_info(&session) ||
        strncmp(session.source_model, "Mac", 3) != 0)
      return false;
    l = heap_caps_aligned_calloc(16, 1, sizeof(*l),
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!l)
      return false;
    if (!mdns_airplay_relay_ids(l->group, l->output) ||
        settings_get_device_name(l->name, sizeof(l->name)) != ESP_OK) {
      free(l);
      return false;
    }
    // With a single AirPlay speaker iOS uses pi as its output group,
    // even when the sender advertises a different groupUUID in SETUP.
    // Keep that sender UUID for senderDefaultGroupUID and the TXT record.
    strlcpy(l->sender_group, l->group, sizeof(l->sender_group));
    if (mdns_airplay_get_home_ident())
      strlcpy(l->group, mdns_airplay_pairing_id(), sizeof(l->group));
    // Pin the identity from DEVICE_INFO through the final output update.
    l->profile = mrp_local_profile();
    l->owner = session.sid;
    uuid(l->endpoint);
    conn->rc_local = l;
  }
  local_stream_t *slot = NULL, *empty = NULL;
  for (size_t i = 0; i < LOCAL_STREAMS; ++i) {
    if (l->streams[i].stream == stream)
      slot = &l->streams[i];
    if (!l->streams[i].stream)
      empty = &l->streams[i];
  }
  const uint8_t *data;
  size_t left;
  if (!bplist_find_nested_data_ref(body, len, "params", "data", &data, &left))
    return false;
  mrp_request_t req;
  if (!slot) {
    if (mrp_local_enabled() && empty && mrp_next(&data, &left, &req) &&
        req.type == MRP_DEVICE) {
      *empty = (local_stream_t){
          .stream = stream, .deadline = esp_timer_get_time() + HELLO_WAIT_US};
      strlcpy(empty->id, req.id, sizeof(empty->id));
    }
    return false;
  }
  if (slot->deadline)
    return false;
  while (left && mrp_next(&data, &left, &req))
    process(conn, slot, &req);
  return true;
}
