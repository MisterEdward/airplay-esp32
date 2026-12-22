// SPDX-License-Identifier: GPL-3.0-or-later
// Run the firmware controller task with a fake clock, sender and event channel.
#include "mrp_codec.h"
#include "mrp_progress.h"
#include <assert.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
typedef struct {
  uint32_t sid;
  const char *source_model;
  float volume_db;
  bool stream_paused;
} rtsp_session_info_t;
typedef struct {
  char title[16], artist[16], album[16];
  uint64_t store_id;
  bool lyrics_available;
  bool has_artwork;
  uint32_t duration_secs, position_secs;
  int16_t position_fraction_ms;
} rtsp_metadata_t;
typedef struct {
  uint32_t rc_stream_cnt, sid;
  bool encrypted_mode, remote_control_only;
  int rc_event_client;
  struct mrp_local *rc_local;
} rtsp_conn_t;
static rtsp_session_info_t test_session = {1, "MacBookPro17,1", -18, false};
static unsigned events, frames, commands, covers, hints;
static int64_t fake_now;
static bool native;
static int seeks;
static double last_seek;
static bool rtsp_remote_seek(uint32_t sid, double seconds) {
  assert(sid == test_session.sid);
  ++seeks;
  last_seek = seconds;
  return true;
}
#define esp_fill_random(a, n) memset(a, 42, n)
#define esp_timer_get_time()  fake_now
static rtsp_metadata_t metadata = {.title = "Song", .has_artwork = true};
static uint32_t fake_art_seq = 1;
static mrp_progress_t progress_clock;
#define device_status_metadata(m, s, p) \
  ((*(m) = metadata), (*(s) = fake_art_seq), (*(p) = progress_clock))
#define strlcpy(d, s, n)             snprintf(d, n, "%s", s)
#define mdns_airplay_model()         "Fable1,1"
#define mdns_airplay_relay_offered() true
static unsigned copies;
static bool device_status_artwork_matches(uint32_t seq) {
  return seq == fake_art_seq && metadata.has_artwork;
}
static bool device_status_copy_artwork_seq(uint8_t **p, size_t *len,
                                           int *format, uint32_t seq) {
  (void)format;
  if (seq != fake_art_seq)
    return false;
  ++copies;
  *len = 70000;
  *p = calloc(1, *len);
  return *p != NULL;
}
#define rtsp_server_get_session_info(p)         ((*(p) = test_session), true)
#define rtsp_remote_send_command_to(s, c) \
  (assert((s) == test_session.sid), ++commands, true)
#define rtsp_server_set_controller_volume(a, b) true
#define rtsp_relay_claim_silent(c, s)           (!native)
#define mdns_airplay_relay_ids(g, o)            true
#define mdns_airplay_get_home_ident()           1
#define mdns_airplay_pairing_id()               "group"
#define settings_get_device_name(n, c)          0
#define ESP_OK                                  0
#define heap_caps_aligned_calloc(n, a, b, c)    calloc(a, b)
#define heap_caps_malloc(a, b)                  malloc(a)
#define ESP_LOGD(tag, ...)                      ((void)(tag))
#define bplist_find_nested_data_ref(b, n, x, y, p, q) \
  ((*(p) = b), (*(q) = n), true)
static bool rtsp_relay_write_local(rtsp_conn_t *c, uint32_t s, const uint8_t *p,
                                   size_t n) {
  (void)c;
  (void)s;
  ++events;
  mrp_request_t msg;
  while (n) {
    assert(mrp_next(&p, &n, &msg));
    ++frames;
    if (msg.type == MRP_UPDATE_ITEM) {
      if (metadata.lyrics_available)
        ++hints;
      else
        ++covers;
    }
  }
  return true;
}
#define CONFIG_IDF_TARGET_ESP32S3 1
#define CONFIG_FABLE_HIFI         1
typedef int SemaphoreHandle_t;
static int locked;
#define xSemaphoreCreateMutex() 1
#define xSemaphoreTake(m, t) assert(!locked++)
#define xSemaphoreGive(m) assert(locked-- == 1)
static unsigned previews;
static bool change_during_preview;
size_t mrp_artwork_preview(uint8_t *jpeg, size_t len, uint8_t *out,
                           size_t cap) {
  assert(jpeg && len == 70000 && cap < len && (uintptr_t)out % 16 == 0);
  if (change_during_preview)
    ++fake_art_seq;
  ++previews;
  return previews == 1 ? 128 : 0;
}
#include "mrp_local.c"

int main(void) {
  mrp_local_init();
  rtsp_conn_t c = {
      .rc_stream_cnt = 1, .encrypted_mode = true, .remote_control_only = true};
  const uint8_t hello[] = {8, 8, 15, 162, 1, 3, 18, 1, 65};
  const uint8_t sub[] = {17, 8,  16, 170, 1, 12, 8, 1,  16,
                         0,  24, 1,  32,  0, 40, 1, 48, 0};
  const uint8_t cmd[] = {6, 8, 1, 50, 2, 8, 5};
#define handle(m) mrp_local_handle(&c, 1, m, sizeof(m))
  assert(mrp_local_enabled());
  assert(mrp_local_profile() == MRP_PROFILE_MAC);
  mrp_local_set_profile(MRP_PROFILE_HOMEPOD);
  test_session.source_model = "iPhone13,1";
  assert(!handle(hello) && !c.rc_local);
  test_session.source_model = "MacBookPro17,1";
  c.encrypted_mode = false;
  assert(!handle(hello) && !c.rc_local);
  c.encrypted_mode = true;
  mrp_local_set_enabled(false);
  assert(!handle(hello) && !c.rc_local);
  mrp_local_set_enabled(true);
  assert(!handle(hello) && c.rc_local);
  fake_now = 499999;
  mrp_local_poll(&c);
  assert(!events);
  fake_now++;
  mrp_local_poll(&c);
  assert(events == 1 && frames == 1);
  assert(c.rc_local->state.profile == MRP_PROFILE_HOMEPOD);
  mrp_local_set_profile(MRP_PROFILE_CATALOG);
  assert(mrp_local_should_close(&c));
  mrp_local_poll(&c);
  assert(c.rc_local->state.profile == MRP_PROFILE_HOMEPOD);
  mrp_local_set_profile(MRP_PROFILE_HOMEPOD);
  assert(!mrp_local_should_close(&c));
  assert(handle(sub) && events == 2 && frames == 9);
  mrp_local_poll(&c);
  assert(events == 2);
  test_session.volume_db = -20;
  mrp_local_poll(&c);
  assert(events == 3 && frames == 10);
  assert(handle(cmd) && commands == 1);
  assert(c.rc_local->state.has_art);
  strcpy(metadata.title, "Next");
  mrp_local_poll(&c);
  assert(!c.rc_local->state.has_art);
  fake_art_seq++;
  mrp_local_poll(&c);
  assert(c.rc_local->state.has_art);
  // JPEG before DMAP. Simulate a poll between the two messages.
  fake_art_seq++;
  unsigned prev = events;
  mrp_local_poll(&c);
  assert(events == prev && c.rc_local->art_seq == fake_art_seq - 1);
  fake_now += 90000;
  strcpy(metadata.title, "Early cover");
  mrp_local_poll(&c);
  assert(events == prev + 1 && c.rc_local->state.has_art);
  assert(c.rc_local->art_seq == fake_art_seq);
  fake_now += 800000;
  mrp_local_poll(&c);
  assert(covers == 1);
  fake_now += 800000;
  mrp_local_poll(&c);
  assert(covers == 1);
  const uint8_t art[] = {14, 8, 32, 170, 2, 9, 33, 0, 0, 0, 0, 0, 0, 116, 64};
  assert(handle(art) && previews == 1 && preview_len == 128 && copies == 1);
  // A second controller sees the same image without copying the original.
  rtsp_conn_t c2 = c;
  c2.rc_local = NULL;
  assert(!mrp_local_handle(&c2, 1, hello, sizeof(hello)));
  fake_now += HELLO_WAIT_US;
  mrp_local_poll(&c2);
  assert(mrp_local_handle(&c2, 1, art, sizeof(art)));
  assert(copies == 1 && previews == 1 && !locked);
  // Both controllers have the same cover. One is already subscribed,
  // the other joins after the hint. Each gets one separate item update.
  metadata.store_id = 42;
  metadata.lyrics_available = true;
  mrp_local_poll(&c);
  assert(hints == 1 && copies == 1);
  mrp_local_poll(&c2);
  assert(hints == 1);
  assert(mrp_local_handle(&c2, 1, sub, sizeof(sub)));
  mrp_local_poll(&c2);
  assert(hints == 2 && copies == 1);
  metadata.position_secs++;
  mrp_local_poll(&c);
  mrp_local_poll(&c2);
  assert(hints == 2 && copies == 1);
  metadata.lyrics_available = false;
  mrp_local_poll(&c);
  metadata.lyrics_available = true;
  mrp_local_poll(&c);
  assert(hints == 3 && copies == 1);
  metadata.lyrics_available = false;
  metadata.store_id = 0;
  metadata.position_secs = 0;
  mrp_local_poll(&c);
  free(c2.rc_local);
  uint8_t *image = NULL;
  size_t len = 0;
  metadata.has_artwork = false;
  assert(!copy_cover(fake_art_seq, &image, &len) && !image && !locked);
  metadata.has_artwork = true;
  // A refresh without a title change must eventually become visible.
  fake_art_seq++;
  mrp_local_poll(&c);
  fake_now += COVER_LEAD_US;
  mrp_local_poll(&c);
  assert(c.rc_local->state.has_art && c.rc_local->art_seq == fake_art_seq);
  // A failed conversion must never reuse the previous cover.
  assert(handle(art) && previews == 2 && !preview_len);
  fake_now += 800000;
  mrp_local_poll(&c);
  assert(covers == 1);
  // A later track with no new picture must not inherit that cover.
  strcpy(metadata.title, "No cover");
  mrp_local_poll(&c);
  assert(!c.rc_local->state.has_art);
  metadata.has_artwork = false;
  mrp_local_poll(&c);
  assert(!c.rc_local->state.has_art);
  uint8_t seek[] = {17, 8, 1, 50, 13, 8, 45, 18, 9, 73, 0, 0, 0, 0, 0, 0, 0, 0};
  const uint8_t missing[] = {6, 8, 1, 50, 2, 8, 45};
  assert(handle(seek) && seeks == 0); // unknown duration
  metadata.duration_secs = 120;
  assert(handle(missing) && seeks == 0);
  assert(handle(seek) && seeks == 1 && last_seek == 0);
  double t = 71.25;
  memcpy(seek + 10, &t, sizeof(t));
  assert(handle(seek) && seeks == 2 && last_seek == t);
  assert(c.rc_local->state.position == 0);
  metadata.duration_secs = 60;
  assert(handle(seek) && seeks == 2);
  mrp_progress_set(&progress_clock, fake_now);
  metadata.position_secs = 12;
  metadata.position_fraction_ms = 625;
  mrp_local_poll(&c);
  assert(c.rc_local->state.position == 12.625);
  metadata.position_fraction_ms = 0;
  mrp_local_poll(&c);
  unsigned before = events;
  fake_now += 5250000;
  mrp_local_poll(&c);
  assert(events == before && c.rc_local->state.position == 17.25);
  mrp_progress_pause(&progress_clock, fake_now, true);
  fake_now += 3000000;
  mrp_progress_pause(&progress_clock, fake_now, true);
  mrp_local_poll(&c);
  assert(c.rc_local->state.position == 17.25);
  mrp_progress_set(&progress_clock, fake_now); // same seek second while paused
  fake_now += 1000000;
  mrp_local_poll(&c);
  assert(events == before + 1 && c.rc_local->state.position == 12);
  mrp_progress_pause(&progress_clock, fake_now, false);
  fake_now += 1000000;
  mrp_local_poll(&c);
  assert(c.rc_local->state.position == 13);
  fake_now += 60000000;
  mrp_local_poll(&c);
  assert(c.rc_local->state.position == 60);
  mrp_local_set_enabled(false);
  assert(mrp_local_should_close(&c));
  assert(handle(cmd) && commands == 1);
  mrp_local_forget_stream(&c, 1);
  assert(!mrp_local_should_close(&c));
  mrp_local_set_enabled(true);
  mrp_local_set_profile(MRP_PROFILE_MAC);
  native = true;
  assert(!handle(hello));
  fake_now += 700000;
  mrp_local_poll(&c);
  assert(!handle(sub));
  mrp_local_set_enabled(false);
  assert(!mrp_local_should_close(&c));
  native = false;
  mrp_local_set_enabled(true);
  assert(!handle(hello));
  fake_now += 700000;
  mrp_local_poll(&c);
  test_session.sid++;
  assert(handle(cmd) && commands == 1);
  free(c.rc_local);
  metadata.has_artwork = true;
  change_during_preview = true;
  ++fake_art_seq;
  assert(!copy_cover(fake_art_seq, &image, &len) && !image && !locked);
  free(preview);
  puts("PASS: shared preview, stale cache and replacement during conversion");
  puts("PASS: Mac-only fallback, native precedence, cover changes, disable, "
       "teardown and handover");
}
