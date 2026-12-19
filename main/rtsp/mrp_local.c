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

typedef struct {
  uint32_t stream;
  int64_t deadline;
  char id[65];
  bool subscribed;
  uint32_t revision;
} local_stream_t;

// All state is private to one controller task. Keep snapshots in PSRAM
// rather than on the 8 KiB RTSP stack.
struct mrp_local {
  uint32_t owner, revision, art_seq;
  char name[64], group[64], output[37], item[40];
  rtsp_metadata_t meta;
  mrp_state_t state;
  local_stream_t streams[LOCAL_STREAMS];
};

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
  if (!rtsp_server_get_session_info(&session) || session.sid != l->owner ||
      !mdns_airplay_relay_offered())
    return false;
  rtsp_metadata_t meta = {0};
  uint32_t seq = 0;
  device_status_metadata(&meta, &seq);
  mrp_state_t *s = &l->state;
  float volume = (session.volume_db + 30.f) / 30.f;
  bool item =
      !l->revision || seq != l->art_seq || strcmp(meta.title, l->meta.title) ||
      strcmp(meta.artist, l->meta.artist) || strcmp(meta.album, l->meta.album);
  if (item)
    uuid(l->item);
  if (item || session.stream_paused != s->paused || volume != s->volume ||
      meta.has_artwork != s->has_art || meta.duration_secs != s->duration ||
      meta.position_secs != s->position)
    ++l->revision;
  l->art_seq = seq;
  l->meta = meta;
  *s = (mrp_state_t){.name = l->name,
                     .model = mdns_airplay_model(),
                     .group = l->group,
                     .output = l->output,
                     .item = l->item,
                     .title = l->meta.title,
                     .artist = l->meta.artist,
                     .album = l->meta.album,
                     .duration = meta.duration_secs,
                     .position = meta.position_secs,
                     .paused = session.stream_paused,
                     .has_art = meta.has_artwork,
                     .volume = volume};
  return true;
}

static bool send_frame(rtsp_conn_t *conn, local_stream_t *slot, unsigned type,
                       const mrp_request_t *req, bool ok) {
  mrp_state_t state = conn->rc_local->state;
  int format;
  uint8_t *art = NULL;
  if (type == MRP_STATE && req && req->type == MRP_QUEUE && state.has_art) {
    device_status_copy_artwork(&art, &state.art_len, &format);
    state.art = art;
  }
  size_t cap = 2048 + state.art_len + (req ? req->request_len : 0);
  uint8_t *buf = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  char id[37];
  uuid(id);
  size_t n = buf ? mrp_encode(buf, cap, type, id, req, &state, ok) : 0;
  free(art);
  bool sent = n && rtsp_relay_write_local(conn, slot->stream, buf, n);
  free(buf);
  ESP_LOGD(TAG, "Local -> controller %u type %u bytes %u sent=%d",
           (unsigned)slot->stream, type, (unsigned)n, sent);
  return sent;
}

static void publish(rtsp_conn_t *conn, local_stream_t *slot, bool initial) {
  if (initial) {
    static const unsigned types[] = {MRP_AVAILABLE, MRP_CAPABILITIES,
                                     MRP_CLIENT, MRP_PLAYER};
    for (size_t i = 0; i < sizeof(types) / sizeof(*types); ++i)
      if (!send_frame(conn, slot, types[i], NULL, true))
        return;
  }
  if (send_frame(conn, slot, MRP_VOLUME, NULL, true) &&
      send_frame(conn, slot, MRP_STATE, NULL, true))
    slot->revision = conn->rc_local->revision;
}

void mrp_local_poll(rtsp_conn_t *conn) {
  struct mrp_local *l = conn->rc_local;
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
      ESP_LOGD(TAG, "No Mac reply, answering controller %u locally",
               (unsigned)slot->stream);
      send_frame(conn, slot, MRP_DEVICE, &req, true);
    }
    if (slot->subscribed && slot->revision != l->revision)
      publish(conn, slot, false);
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
    slot->subscribed = true;
    publish(conn, slot, true);
    if (r->id[0])
      send_frame(conn, slot, 0, r, true);
    break;
  case MRP_QUEUE:
    send_frame(conn, slot, MRP_STATE, r, true);
    break;
  case MRP_COMMAND: {
    // MRP 1..6 (play through previous) maps to AirPlay commands 0..5.
    bool ok = r->command >= 1 && r->command <= 6 &&
              rtsp_remote_send_command(r->command - 1);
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
    // Keep this experiment on the sending Mac. Other devices (in
    // particular Home and Control Center on iOS) get only native replies.
    if (!rtsp_server_get_session_info(&session) || !conn->client_ip ||
        session.source_ip != conn->client_ip ||
        strncmp(session.source_model, "Mac", 3) != 0)
      return false;
    l = heap_caps_calloc(1, sizeof(*l), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!l)
      return false;
    if (!mdns_airplay_relay_ids(l->group, l->output) ||
        settings_get_device_name(l->name, sizeof(l->name)) != ESP_OK) {
      free(l);
      return false;
    }
    l->owner = session.sid;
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
    if (empty && mrp_next(&data, &left, &req) && req.type == MRP_DEVICE) {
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
