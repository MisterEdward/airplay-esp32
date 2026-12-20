"""Replay teardown interleavings against production functions on the host."""
import os
from pathlib import Path
import subprocess
import tempfile


def part(file, start, end):
    text = Path("main", file + ".c").read_text()
    a = text.index(start)
    return text[a:text.index(end, a)]


def run(name, code):
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp, name)
        subprocess.run([os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra",
                        "-Werror", "-O1", "-g", "-fsanitize=address,undefined",
                        "-x", "c", "-", "-o", str(exe)], input=common + code,
                       text=True, check=True)
        subprocess.run([exe], check=True)


common = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define pdMS_TO_TICKS(t) (t)
#define portMAX_DELAY 9999
static bool locked;
#define xSemaphoreTake(m,t) do { assert(!locked); locked = true; } while (0)
#define xSemaphoreGive(m) do { assert(locked); locked = false; } while (0)
"""

reader = "audio/audio_stream_buffered"
run("reader", r"""
typedef struct { bool running; } audio_stream_t;
typedef struct {
  bool buffered_reader_live;
  int buffered_client_socket, buffered_listen_socket, buffered_port;
  void *buffered_recv_buffer;
} audio_receiver_state_t;
static audio_receiver_state_t rx;
static audio_stream_t stream;
#define audio_stream_state(s) (&rx)
#define audio_receiver_debug_stall(t) ((void)0)
#define heap_caps_free(p) free(p)
#define SHUT_RDWR 2
static int wakes, closes, listeners, mode, waits;
static void shutdown(int fd, int how) {
  assert(locked && fd == 7 && how == SHUT_RDWR && !closes);
  ++wakes;
}
static void close(int fd) {
  assert(!locked);
  if (fd == 7) {
    assert(rx.buffered_client_socket == -1 && ++closes == 1);
  } else {
    assert(fd == 9 && !rx.buffered_reader_live && ++listeners == 1);
  }
}
static void vTaskDelay(int ms);
""" + part(reader, "static bool reader_running", "// Only the reader sleeps")
    + part(reader, "static bool reader_live", "static esp_err_t buffered_start")
    + part(reader, "static void buffered_stop", "static uint16_t buffered_get_port")
    + r"""
static void vTaskDelay(int ms) {
  assert(!locked && ms == 50 && !stream.running && ++waits < 30);
  if (mode == 3 && waits < 25) return;
  if (mode == 1) {
    // Stop won the race between accept and publication.
    assert(!publish_client(&stream, 7));
    close(7);
  } else if (mode != 2) {
    close_client(&rx, 7);
  }
  rx.buffered_reader_live = false;
}
int main(void) {
  for (mode = 0; mode < 4; ++mode) {
    wakes = closes = listeners = waits = 0;
    stream.running = true;
    rx = (audio_receiver_state_t){true, -1, 9, 123, malloc(1)};
    if (mode != 1) assert(publish_client(&stream, 7));
    if (mode == 2) close_client(&rx, 7); // EOF or allocation failure
    buffered_stop(&stream);
    buffered_stop(&stream);
    assert(wakes == (mode == 0 || mode == 3));
    assert(closes == 1 && listeners == 1 && !rx.buffered_recv_buffer);
    assert(!rx.buffered_port && rx.buffered_listen_socket == -1);
  }
  puts("PASS: stop during recv, accept, early close and slow reader");
}
""")

server = "rtsp/rtsp_server"
run("handover", r"""
typedef struct {
  bool claimed, should_stop, is_old, remote_control;
  void *task, *conn;
} client_slot_t;
#define RTSP_MAX_CLIENTS 4
static client_slot_t clients[RTSP_MAX_CLIENTS], *pending_slot;
static int current_slot, elapsed, release_at, claims, cancel_at;
static bool server_running = true;
#define mdns_airplay_set_relay(...) ((void)0)
static void rtsp_conn_claim(void *conn) {
  assert(locked && conn && !clients[0].claimed);
  ++claims;
}
static void signal_old_client_stop(int i) {
  assert(locked && clients[i].claimed);
  clients[i].should_stop = clients[i].is_old = true;
}
static void close_remote_controls(void) { assert(locked); }
static void vTaskDelay(int ms);
""" + part(server, "#define HANDOVER_WAIT_MS", "// Guards slot->conn")
    + part(server, "static bool claim_session(", "// Process buffered RTSP")
    + r"""
static void vTaskDelay(int ms) {
  elapsed += ms;
  assert(!locked && current_slot == 0 && !claims);
  assert(!clients[1].claimed && pending_slot == &clients[1]);
  if (elapsed == 20) {
    // A third request cannot jump the queue or evict the reservation.
    assert(pick_slot_for_new_client() == 2);
    assert(!claim_session(&clients[2]) && clients[2].should_stop);
  }
  if (elapsed == release_at) clients[0].claimed = false;
  if (elapsed == cancel_at) clients[1].should_stop = true;
}
static void start(void) {
  for (int i = 0; i < RTSP_MAX_CLIENTS; ++i)
    clients[i] = (client_slot_t){.task=clients, .conn=&clients[i]};
  clients[0].claimed = true;
  elapsed = current_slot = claims = cancel_at = 0;
}
int main(void) {
  for (release_at = 20; release_at <= 2520; release_at += 20) {
    start();
    bool ok = claim_session(&clients[1]);
    assert(!locked && !pending_slot);
    assert(ok == (release_at <= 2500));
    assert(claims == ok && current_slot == ok && clients[1].claimed == ok);
    assert(elapsed <= 2500);
    if (!ok) {
      assert(clients[1].should_stop && clients[0].claimed);
      clients[0].claimed = false;
      assert(claim_session(&clients[3]) && claims == 1);
    }
  }
  start();
  cancel_at = 80;
  assert(!claim_session(&clients[1]) && !pending_slot && !claims);
  assert(clients[0].claimed && elapsed == 80);
  puts("PASS: release through 2500 ms, timeout, retry, A/B/C and cancellation");
}
""")

arbiter = "audio/audio_arbiter"
run("arbiter", r"""
typedef int audio_source_t;
typedef int rtsp_event_t, rtsp_event_data_t;
typedef struct {
  bool airplay_connected, airplay_playing, release_pending;
  unsigned hand_overs;
  int64_t last_change_us;
} audio_arbiter_state_t;
enum { AUDIO_SOURCE_AIRPLAY, AUDIO_SOURCE_EXTERNAL };
enum { RTSP_EVENT_CLIENT_CONNECTED, RTSP_EVENT_PLAYING, RTSP_EVENT_PAUSED,
       RTSP_EVENT_DISCONNECTED };
#define AIRPLAY_RELEASE_GRACE_MS 3000
#define ESP_OK 0
#define CONFIG_USB_AUDIO_SOURCE
static int64_t now, s_release_at;
static int s_requested, s_requested_source;
static bool usb, armed, s_usb_available = true;
static audio_arbiter_state_t s_state;
static void audio_output_select_source(int src) { s_requested_source = src; }
static void usb_audio_source_set_active(bool b) { usb = b; }
static int64_t esp_timer_get_time(void) { return now; }
#define esp_timer_stop(t) (armed = false)
static int arm(int64_t delay) {
  assert(!armed && delay == 3000000);
  armed = true;
  return ESP_OK;
}
#define esp_timer_start_once(t, d) arm(d)
#define event(e) on_rtsp_event(e, NULL, NULL)
#undef ESP_LOGI
#define ESP_LOGI(tag,...) ((void)sizeof(printf(__VA_ARGS__)))
""" + part(arbiter, "static void give_to", "\n#ifdef CONFIG_USB_AUDIO_SOURCE\n// The LED")
    + part(arbiter, "static void release_timer_cb", "esp_err_t audio_arbiter_init")
    + """
int main(void) {
  give_to(AUDIO_SOURCE_AIRPLAY, "boot");
  event(RTSP_EVENT_PLAYING);
  event(RTSP_EVENT_DISCONNECTED);
  now = 2999999;
  event(RTSP_EVENT_PAUSED);
  release_timer_cb(NULL);
  assert(!usb && !armed && !s_state.release_pending);
  event(RTSP_EVENT_DISCONNECTED);
  now += 1;
  release_timer_cb(NULL); // queued expiry of the first disconnect
  assert(!usb && armed && s_state.release_pending);
  now += 2999999;
  armed = false;
  release_timer_cb(NULL);
  assert(usb && s_requested_source == AUDIO_SOURCE_EXTERNAL);
  audio_source_t active = AUDIO_SOURCE_AIRPLAY;
  bool switch_pending = true, handover_in = true;
  event(RTSP_EVENT_PLAYING);
""" + part("audio/audio_output", "    audio_source_t requested = s_requested_source;",
            "    if (s_pause_pending && !audio_envelope")
    + r"""
  assert(!usb && !switch_pending && !handover_in && requested == active);
  assert(s_state.airplay_playing && s_state.hand_overs == 3 && !locked);
  event(RTSP_EVENT_DISCONNECTED);
  now += 3000001;
  armed = false;
  release_timer_cb(NULL);
  assert(usb);
  event(RTSP_EVENT_CLIENT_CONNECTED);
  assert(!usb && !s_state.airplay_playing && s_state.airplay_connected);
  puts("PASS: reconnect before, during and after USB release, stale callback");
}
""")
