#include "rtsp_server.h"

#include <errno.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "audio_receiver.h"
#include "audio_output.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "spiram_worker.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "mdns_airplay.h"
#include "rtsp_claim.h"
#include "rtsp_relay.h"
#include "mrp_local.h"
#include "rtsp_conn.h"
#include "rtsp_crypto.h"
#include "rtsp_handlers.h"
#include "rtsp_message.h"

#include "ntp_clock.h"
#include "ptp_clock.h"
#include "rtsp_events.h"
#include "dacp_client.h"
#include "settings.h"
#include "socket_utils.h"
#include "source_volume_store.h"

static const char *TAG = "rtsp_server";

#define RTSP_PORT           7000
#define RTSP_BUFFER_INITIAL 4096
#define RTSP_BUFFER_LARGE   ((size_t)544 * 1024)

#define CLIENT_STACK_SIZE 8192
#define SERVER_STACK_SIZE 4096

static int server_socket = -1;
static volatile bool server_task_active;
static volatile bool server_running = false;

// RTSP tasks are restartable. Use dynamic TCB allocation so
// reconnect/start-stop paths cannot reuse static task memory before FreeRTOS
// idle finishes deletion.

// Who stops the shared audio path when a session ends. Exactly one task does,
// and always before the next session uses it: normally the old one, or its
// successor when the old one is stuck in a request.
typedef enum {
  AUDIO_HELD = 0,
  AUDIO_CLEANING, // its own task is stopping it
  AUDIO_RELEASED,
  AUDIO_TAKEN, // the successor did, so its own task must not
} audio_hold_t;

// Client slot for tracking connections
typedef struct {
  rtsp_conn_t *conn;
  TaskHandle_t task;
  int socket;
  volatile bool should_stop;
  volatile bool is_old;         // Marked as old client being killed
  volatile audio_hold_t hold;   // changes under s_slot_mutex
  volatile bool claimed;        // only the sender owns the session
  volatile bool remote_control; // evict after probes
} client_slot_t;

#define RTSP_MAX_CLIENTS 4
static client_slot_t clients[RTSP_MAX_CLIENTS];
// The slot that owns the session.  Set in claim_session() under
// s_slot_mutex, read by the volume and status API.
static volatile int current_slot = 0;
// Serializes claiming the session against server_task choosing a slot to
// reuse, so the server never stops a connection that is taking over.
static SemaphoreHandle_t s_slot_mutex = NULL;

#define SLOT_EXIT_POLL_MS 100
#define SLOT_EXIT_TIMEOUT 30   // polls, 3 s
#define HANDOVER_WAIT_MS  2500 // old session releasing the audio path
#define HANDOVER_CLEAN_MS 5000 // the same, once it is at it
// Guards slot->conn against the status API reading a connection that the
// client task is about to free.
static portMUX_TYPE s_slot_lock = portMUX_INITIALIZER_UNLOCKED;

// Flag set by the play/pause button to tell the grace period loop
// to send a DACP resume command and keep waiting for reconnect.
static volatile bool s_resume_requested = false;

// Public API for volume control
void airplay_set_volume(float volume_db) {
  client_slot_t *c = &clients[current_slot];
  if (c->claimed && c->conn && !c->is_old) {
    rtsp_conn_set_volume(c->conn, volume_db);
  }
}

bool rtsp_server_set_controller_volume(uint32_t sid, float volume_db) {
  // Both a handover and the unpublish-before-close step in cleanup take
  // this mutex. Never let a delayed slider event reach the next sender.
  xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
  client_slot_t *c = &clients[current_slot];
  bool ok = c->claimed && !c->is_old && !c->should_stop && c->socket >= 0 &&
            c->conn && c->conn->sid == sid && c->conn->stream_active;
  if (ok)
    rtsp_conn_set_volume(c->conn, volume_db);
  xSemaphoreGive(s_slot_mutex);
  return ok;
}

int32_t airplay_get_volume_q15(void) {
  client_slot_t *c = &clients[current_slot];
  if (c->claimed && c->conn && !c->is_old) {
    return rtsp_conn_get_volume_q15(c->conn);
  }
  return 16384; // 50% volume for new clients
}

void rtsp_server_request_resume(void) {
  s_resume_requested = true;
}

bool rtsp_server_get_session_info(rtsp_session_info_t *out) {
  if (!out) {
    return false;
  }
  memset(out, 0, sizeof(*out));
  portENTER_CRITICAL(&s_slot_lock);
  client_slot_t *c = &clients[current_slot];
  rtsp_conn_t *conn = c->conn;
  bool ok = c->claimed && conn && !c->is_old && c->socket >= 0;
  if (ok) {
    out->sid = conn->sid;
    strlcpy(out->source_id, conn->source_id, sizeof(out->source_id));
    strlcpy(out->source_name, conn->source_name, sizeof(out->source_name));
    strlcpy(out->source_model, conn->source_model, sizeof(out->source_model));
    out->volume_db = conn->volume_db;
    out->stream_active = conn->stream_active;
    out->stream_paused = conn->stream_paused;
    out->protocol_version = conn->protocol_version;
    out->connected_us = conn->connected_us;
  }
  portEXIT_CRITICAL(&s_slot_lock);
  return ok;
}

// Helper to grow buffer
static uint8_t *grow_buffer(uint8_t *old_buf, size_t old_size, size_t new_size,
                            size_t data_len) {
  (void)old_size;
  // process_rtsp_buffer temporarily terminates even an exactly full message.
  uint8_t *new_buf =
      heap_caps_malloc(new_size + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!new_buf) {
    new_buf = malloc(new_size + 1);
  }
  if (!new_buf) {
    return NULL;
  }
  if (old_buf && data_len > 0) {
    memcpy(new_buf, old_buf, data_len);
  }
  free(old_buf);
  return new_buf;
}

static void signal_old_client_stop(int old_slot);

// A controller's stream IDs belong to one sender. Shut down the RTSP
// sockets to wake their tasks, which own and close the side connections.
// Caller holds s_slot_mutex.
static void close_remote_controls(void) {
  for (int i = 0; i < RTSP_MAX_CLIENTS; i++) {
    client_slot_t *c = &clients[i];
    if (c->task && c->remote_control) {
      c->should_stop = true;
      if (c->socket >= 0)
        shutdown(c->socket, SHUT_RDWR);
    }
  }
  rtsp_relay_reset();
}

// Stop the audio path, whichever session left it running.
static void stop_session_audio(uint32_t sid) {
  // Immediate: stop audio and NTP.  The output flush fades the block the
  // render task holds, so even a dropped connection ends with a short ramp
  // instead of a truncated waveform.
  audio_output_resume();
  audio_receiver_stop();
  audio_receiver_end_session();
  audio_output_flush();
  ntp_clock_stop();

  // A v1 SETUP stops PTP to free the two UDP sockets. A replacement can
  // arrive during DACP grace, when the old task no longer owns the clock.
  // Restore it before releasing the slot, even on an abrupt disconnect.
  ptp_clock_clear();
  esp_err_t ptp_err = ptp_clock_init();
  if (ptp_err == ESP_OK) {
    ESP_LOGI(TAG, "sid=%" PRIu32 " restored PTP after RAOP", sid);
  } else if (ptp_err != ESP_ERR_INVALID_STATE) {
    ESP_LOGE(TAG, "Failed to restart PTP: %s", esp_err_to_name(ptp_err));
  }
}

// A replaced session that still holds the audio path, -1 if none. Not only
// the latest: with A, B and C in a row, A may still be busy when B gives up.
// Caller holds s_slot_mutex.
static int find_retiring(int except) {
  for (int i = 0; i < RTSP_MAX_CLIENTS; i++) {
    if (i != except && clients[i].task && clients[i].claimed &&
        clients[i].is_old && clients[i].hold <= AUDIO_CLEANING) {
      return i;
    }
  }
  return -1;
}

// Wait until no replaced session can touch the audio path any more. False if
// this connection was stopped meanwhile, or an old one hangs in its cleanup.
static bool take_over_audio(client_slot_t *slot) {
  const int idx = (int)(slot - clients);
  int waited_ms = 0;
  while (!slot->should_stop) {
    xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
    const int old = find_retiring(idx);
    const bool stuck = old >= 0 && waited_ms >= HANDOVER_WAIT_MS &&
                       clients[old].hold == AUDIO_HELD;
    if (stuck) {
      clients[old].hold = AUDIO_TAKEN;
    }
    xSemaphoreGive(s_slot_mutex);
    if (old < 0) {
      ESP_LOGI(TAG, "Hand-over: slot %d has the audio after %d ms", idx,
               waited_ms);
      return true;
    }
    if (stuck) {
      ESP_LOGW(TAG, "Hand-over: slot %d still busy, stopping its audio", old);
      // It may be in the middle of a request that starts audio. Let that one
      // finish; rtsp_dispatch() refuses it any other.
      SemaphoreHandle_t lock = rtsp_command_lock();
      if (lock) {
        xSemaphoreTakeRecursive(lock, portMAX_DELAY);
      }
      stop_session_audio(slot->conn->sid);
      if (lock) {
        xSemaphoreGiveRecursive(lock);
      }
      continue;
    }
    if (waited_ms >= HANDOVER_WAIT_MS + HANDOVER_CLEAN_MS) {
      ESP_LOGE(TAG, "Hand-over: slot %d hangs in its cleanup", old);
      slot->should_stop = true;
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    waited_ms += 20;
  }
  return false;
}

// An ending session calls this before it stops the audio path. False if a
// successor already did, because this task was stuck: by now it would stop the
// successor's audio.
static bool begin_audio_cleanup(client_slot_t *slot) {
  xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
  const bool mine = slot->hold != AUDIO_TAKEN;
  if (mine) {
    slot->hold = AUDIO_CLEANING;
  }
  xSemaphoreGive(s_slot_mutex);
  return mine;
}

// Only the first request that needs audio takes the session (#236, #252).
static bool claim_session(client_slot_t *slot) {
  if (slot->claimed) {
    return true;
  }
  int idx = (int)(slot - clients);

  xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
  if (slot->should_stop) {
    xSemaphoreGive(s_slot_mutex);
    return false;
  }
  int old_idx = current_slot;
  bool had_old =
      old_idx != idx && clients[old_idx].claimed && clients[old_idx].task;
  slot->claimed = true;
  if (had_old) {
    signal_old_client_stop(old_idx);
    close_remote_controls();
  }
  current_slot = idx;
  xSemaphoreGive(s_slot_mutex);

  // The old client's cleanup stops the receiver and flushes the output; if
  // this connection's SETUP raced that, the old task's audio_receiver_stop()
  // could tear down the stream the new session had just started (observed as
  // "connected but silent" on phone->Mac switches).  Senders tolerate a
  // couple of seconds before their first request times out.  A v1 grace
  // period (DACP) can keep the old TASK alive much longer; only wait for the
  // audio release, not the task exit.
  ESP_LOGI(TAG, "Slot %d claimed the session%s", idx,
           had_old ? ", replacing another" : "");
  if (!take_over_audio(slot))
    return false;
  mdns_airplay_set_relay(false, NULL, false);
  rtsp_conn_claim(slot->conn);
  return true;
}

// Choose the slot for a new connection.  Caller holds s_slot_mutex.  Never
// the session owner: a connection that has not claimed yet may be a probe.
static int pick_slot_for_new_client(void) {
  for (int i = 0; i < RTSP_MAX_CLIENTS; i++) {
    if (clients[i].task == NULL) {
      return i;
    }
  }
  for (int i = 0; i < RTSP_MAX_CLIENTS; i++) {
    if (!clients[i].claimed && !clients[i].remote_control) {
      return i; // a probe, or a client that has sent only passive requests
    }
  }
  for (int i = 0; i < RTSP_MAX_CLIENTS; i++) {
    if (clients[i].is_old) {
      return i; // a replaced session still cleaning up
    }
  }
  for (int i = 0; i < RTSP_MAX_CLIENTS; i++) {
    if (!clients[i].claimed) {
      return i; // a remote control
    }
  }
  return (current_slot + 1) % RTSP_MAX_CLIENTS;
}

static bool claim_auth = true;

void rtsp_server_set_claim_auth(bool enabled) {
  claim_auth = enabled;
}

bool rtsp_server_get_claim_auth(void) {
  return claim_auth;
}

// Process buffered RTSP requests
static void process_rtsp_buffer(client_slot_t *slot, uint8_t *buffer,
                                size_t *buf_len) {
  while (*buf_len > 0 && !slot->should_stop) {
    const uint8_t *header_end = rtsp_find_header_end(buffer, *buf_len);
    if (!header_end) {
      break;
    }

    size_t header_len = (size_t)(header_end - buffer) + 4;
    char *header_str = malloc(header_len + 1);
    if (!header_str) {
      *buf_len = 0;
      break;
    }
    memcpy(header_str, buffer, header_len);
    header_str[header_len] = '\0';

    int content_len = rtsp_parse_content_length(header_str);
    if (content_len < 0) {
      content_len = 0;
    }

    size_t total_len = header_len + (size_t)content_len;
    if (total_len > RTSP_BUFFER_LARGE || *buf_len < total_len) {
      free(header_str);
      if (total_len > RTSP_BUFFER_LARGE) {
        ESP_LOGW(TAG, "RTSP message too large (%zu bytes > %zu)", total_len,
                 RTSP_BUFFER_LARGE);
        *buf_len = 0;
      }
      break;
    }

    // Null-terminate so strcasestr in parse_raw_header won't read past
    // the message boundary (buffer capacity > total_len).
    uint8_t saved = buffer[total_len];
    buffer[total_len] = '\0';
    const bool trusted = !claim_auth || slot->claimed ||
                         slot->conn->encrypted_mode ||
                         (slot->conn->hap_session &&
                          slot->conn->hap_session->session_established);
    rtsp_claim_t claim = rtsp_request_claim(
        buffer, total_len, slot->conn->remote_control_only, trusted);
    if (claim == RTSP_CLAIM_REFUSED) {
      ESP_LOGW(TAG, "sid=%" PRIu32 " refused %.*s: not paired", slot->conn->sid,
               (int)strcspn(header_str, " \r\n"), header_str);
      rtsp_send_response(slot->socket, slot->conn, 470,
                         "Connection Authorization Required",
                         rtsp_parse_cseq(header_str), NULL, NULL, 0);
      free(header_str);
      *buf_len = 0;
      slot->should_stop = true; // the rest of its stream means nothing now
      break;
    }
    if (claim == RTSP_CLAIM_REMOTE_CONTROL && !slot->claimed) {
      xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
      slot->remote_control = true;
      slot->conn->remote_control_only = true;
      xSemaphoreGive(s_slot_mutex);
    }
    if (slot->should_stop ||
        (claim == RTSP_CLAIM_SESSION && !claim_session(slot))) {
      // Stopped by the server while taking over: drop the request.
      free(header_str);
      *buf_len = 0;
      break;
    }
    rtsp_dispatch(slot->socket, slot->conn, buffer, total_len);
    buffer[total_len] = saved;
    free(header_str);

    if (*buf_len > total_len) {
      memmove(buffer, buffer + total_len, *buf_len - total_len);
    }
    *buf_len -= total_len;
  }
}

// Client task
static void client_task(void *pvParameters) {
  int slot_idx = (int)(intptr_t)pvParameters;
  client_slot_t *slot = &clients[slot_idx];

  // Create connection state
  rtsp_conn_t *conn = rtsp_conn_create();
  if (!conn) {
    ESP_LOGE(TAG, "Failed to create connection state");
    close(slot->socket);
    slot->socket = -1;
    slot->task = NULL;
    vTaskDelete(NULL);
    return;
  }
  portENTER_CRITICAL(&s_slot_lock);
  slot->conn = conn;
  portEXIT_CRITICAL(&s_slot_lock);

  // Get client IP address for timing requests
  struct sockaddr_in peer_addr;
  socklen_t peer_len = sizeof(peer_addr);
  if (getpeername(slot->socket, (struct sockaddr *)&peer_addr, &peer_len) ==
      0) {
    conn->client_ip = peer_addr.sin_addr.s_addr;
    ESP_LOGI(TAG, "sid=%" PRIu32 " connected from %u.%u.%u.%u (slot %d)",
             conn->sid, (unsigned int)(conn->client_ip & 0xFF),
             (unsigned int)((conn->client_ip >> 8) & 0xFF),
             (unsigned int)((conn->client_ip >> 16) & 0xFF),
             (unsigned int)((conn->client_ip >> 24) & 0xFF), slot_idx);
  }

  // Allocate buffer
  size_t buf_capacity = RTSP_BUFFER_INITIAL;
  uint8_t *buffer = grow_buffer(NULL, 0, buf_capacity, 0);
  if (!buffer) {
    ESP_LOGE(TAG, "Failed to allocate buffer");
    portENTER_CRITICAL(&s_slot_lock);
    slot->conn = NULL;
    portEXIT_CRITICAL(&s_slot_lock);
    rtsp_conn_free(conn);
    close(slot->socket);
    slot->socket = -1;
    slot->task = NULL;
    vTaskDelete(NULL);
    return;
  }

  size_t buf_len = 0;

  // Socket timeout for stop signal responsiveness
  struct timeval tv = {.tv_sec = 1, .tv_usec = 0};
  setsockopt(slot->socket, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

  // Backstop for blocking writes. Replies also have a whole-message
  // deadline shared across partial sends and encrypted frames.
  struct timeval snd_tv = {.tv_sec = 0, .tv_usec = 300000};
  setsockopt(slot->socket, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));

  // Disable Nagle: RTSP control commands (volume, pause) are tiny and must
  // not wait for coalescing/delayed-ACK, which adds tens to hundreds of ms of
  // latency to every command on this connection.
  int nodelay = 1;
  setsockopt(slot->socket, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
  socket_utils_watch_peer(slot->socket);

  while (server_running && !slot->should_stop) {
    if (conn->encrypted_mode) {
      // Encrypted mode
      while (server_running && conn->encrypted_mode && !slot->should_stop) {
        if (buf_len >= buf_capacity - 1024) {
          size_t new_cap = buf_capacity < RTSP_BUFFER_LARGE ? RTSP_BUFFER_LARGE
                                                            : buf_capacity * 2;
          if (new_cap > RTSP_BUFFER_LARGE) {
            goto cleanup;
          }
          // process_rtsp_buffer temporarily terminates even an exactly full
          // message.
          uint8_t *new_buf =
              grow_buffer(buffer, buf_capacity, new_cap, buf_len);
          if (!new_buf) {
            goto cleanup;
          }
          buffer = new_buf;
          buf_capacity = new_cap;
        }

        // A blocking RTSP read would leave Wi-Fi buffers pinned on the
        // controller's idle event and data sockets.
        if (conn->remote_control_only &&
            !rtsp_remote_control_wait(slot->socket, conn, 1000))
          continue;
        int block_len = rtsp_crypto_read_block(
            slot->socket, conn, buffer + buf_len, buf_capacity - buf_len);
        if (block_len <= 0) {
          // The block reader absorbs receive timeouts itself; anything it
          // hands back as <= 0 is final: peer closed, socket shut down for
          // stop, or a decrypt/framing error.  (Earlier code re-checked
          // errno here and, since a peer close leaves the stale EAGAIN from
          // the last timeout in place, spun forever on the dead socket: no
          // "disconnected" log, the session and the audio output never
          // released, and the sender unable to come back.)
          ESP_LOGI(TAG, "sid=%" PRIu32 " encrypted read ended (%d, errno=%d)",
                   conn->sid, block_len, errno);
          goto cleanup;
        }

        buf_len += (size_t)block_len;
        process_rtsp_buffer(slot, buffer, &buf_len);
      }
      goto cleanup;
    }

    // Plain-text mode
    if (buf_len >= buf_capacity - 1024) {
      size_t new_cap = buf_capacity < RTSP_BUFFER_LARGE ? RTSP_BUFFER_LARGE
                                                        : buf_capacity * 2;
      if (new_cap > RTSP_BUFFER_LARGE) {
        break;
      }
      // process_rtsp_buffer temporarily terminates even an exactly full
      // message.
      uint8_t *new_buf = grow_buffer(buffer, buf_capacity, new_cap, buf_len);
      if (!new_buf) {
        break;
      }
      buffer = new_buf;
      buf_capacity = new_cap;
    }

    if (conn->remote_control_only &&
        !rtsp_remote_control_wait(slot->socket, conn, 1000))
      continue;
    ssize_t recv_len =
        recv(slot->socket, buffer + buf_len, buf_capacity - buf_len, 0);
    if (recv_len <= 0) {
      if (recv_len < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        continue;
      }
      break;
    }
    buf_len += (size_t)recv_len;
    process_rtsp_buffer(slot, buffer, &buf_len);
  }

cleanup:
  ESP_LOGI(TAG, "sid=%" PRIu32 " disconnected (slot %d, %s)", conn->sid,
           slot_idx,
           slot->is_old        ? "replaced by new client"
           : slot->should_stop ? "server stop"
                               : "peer closed");
  free(buffer);
  // Unpublish the descriptor before close can recycle it for a new owner.
  xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
  int sock = slot->socket;
  slot->socket = -1;
  xSemaphoreGive(s_slot_mutex);
  close(sock);

  if (!slot->claimed) {
    // No global cleanup for a probe or controller. Forget the map before
    // freeing its event keys or closing its private sockets.
    if (slot->remote_control)
      rtsp_relay_forget(conn);
    portENTER_CRITICAL(&s_slot_lock);
    slot->conn = NULL;
    portEXIT_CRITICAL(&s_slot_lock);
    rtsp_conn_free(conn);
    slot->should_stop = false;
    slot->is_old = false;
    slot->hold = AUDIO_HELD;
    slot->task = NULL;
    vTaskDelete(NULL);
    return;
  }

  const bool mine = begin_audio_cleanup(slot);
  if (mine) {
    stop_session_audio(conn->sid);
    // Flash writes must finish before the next client can start playback.
    settings_persist_volume();
    source_volume_store_persist();
  } else {
    ESP_LOGW(TAG, "sid=%" PRIu32 " audio already taken over", conn->sid);
  }
  xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
  if (!slot->is_old) {
    close_remote_controls();
    mdns_airplay_set_relay(false, NULL, false);
  }
  if (mine) {
    slot->hold = AUDIO_RELEASED;
  }
  xSemaphoreGive(s_slot_mutex);

  bool has_dacp_remote = conn && conn->protocol_version == 1 &&
                         conn->dacp_id[0] != '\0' &&
                         conn->active_remote[0] != '\0';

  // iOS v1 pause handling needs DACP to distinguish pause from disconnect.
  // Third-party RAOP clients often have no DACP remote; disconnect them
  // immediately instead of delaying slot cleanup with an iOS-only grace path.
  if (!mine) {
    // The DACP session and the "disconnected" event are the successor's too.
  } else if (has_dacp_remote) {
    if (!slot->should_stop) {
      s_resume_requested = false;
      rtsp_events_emit(RTSP_EVENT_PAUSED, NULL);

      // Phase 1: let mDNS settle (3 s), but exit early on resume or reconnect
      for (int i = 0; i < 6 && !slot->should_stop; i++) {
        vTaskDelay(pdMS_TO_TICKS(500));
        if (s_resume_requested) {
          ESP_LOGI(TAG,
                   "Resume requested during Phase 1 — skipping to Phase 2");
          break;
        }
      }

      // Phase 2: wait for reconnect as long as DACP service is advertised.
      // Re-probe every ~5 s. The phone unadvertises the service when the
      // user switches away, so disappearance = genuine disconnect.
      if (!slot->should_stop) {
        bool stay = dacp_probe_service() || s_resume_requested;
        if (s_resume_requested) {
          s_resume_requested = false;
          ESP_LOGI(TAG, "Resume requested via button — waiting for reconnect");
          stay = true;
        }
        if (stay) {
          ESP_LOGI(TAG, "DACP still advertised — waiting for reconnect");
        }
        while (stay && !slot->should_stop) {
          // Wait 5 s between probes (10 × 500 ms), checking flags each tick
          for (int i = 0; i < 10 && !slot->should_stop; i++) {
            vTaskDelay(pdMS_TO_TICKS(500));
            if (s_resume_requested) {
              s_resume_requested = false;
              ESP_LOGI(TAG,
                       "Resume requested via button — extending grace period");
            }
          }
          if (slot->should_stop) {
            break;
          }
          // Re-probe: still advertised?
          stay = dacp_probe_service();
          if (stay) {
            ESP_LOGD(TAG, "DACP still advertised — continuing wait");
          } else {
            ESP_LOGI(TAG, "DACP service gone — genuine disconnect");
          }
        }
      }

      if (slot->is_old) {
        // New client connected during grace period — treat as reconnect
        ESP_LOGI(TAG, "Client reconnected during grace period");
      } else {
        ESP_LOGI(TAG, "Grace period expired — full disconnect");
        dacp_clear_session();
        rtsp_events_emit(RTSP_EVENT_DISCONNECTED, NULL);
      }
    } else {
      // Forcefully stopped (server shutdown or replaced by new client)
      dacp_clear_session();
      rtsp_events_emit(RTSP_EVENT_DISCONNECTED, NULL);
    }
  } else {
    // v2 / unknown — no grace period, clear immediately.
    dacp_clear_session();
    rtsp_events_emit(RTSP_EVENT_DISCONNECTED, NULL);
  }

  // A replacement session may already have its own event port.
  if (!slot->is_old) {
    rtsp_stop_event_port_task();
  } else if (rtsp_event_port_listen_socket() >= 0 &&
             rtsp_event_port_listen_socket() == conn->event_socket) {
    // Old task still using our socket — stop it before closing
    rtsp_stop_event_port_task();
  }

  if (conn->event_socket >= 0) {
    close(conn->event_socket);
    conn->event_socket = -1;
  }

  // Detach from the slot BEFORE freeing so a concurrent status read cannot
  // follow a dangling pointer.
  portENTER_CRITICAL(&s_slot_lock);
  slot->conn = NULL;
  portEXIT_CRITICAL(&s_slot_lock);
  rtsp_conn_free(conn);

  slot->socket = -1;
  slot->should_stop = false;
  slot->is_old = false;
  slot->hold = AUDIO_HELD;
  slot->claimed = false;
  slot->task = NULL;

  vTaskDelete(NULL);
}

// Signal old client to stop (non-blocking)
static void signal_old_client_stop(int old_slot) {
  client_slot_t *old = &clients[old_slot];
  if (old->task == NULL) {
    return;
  }

  ESP_LOGI(TAG, "Signaling old client to stop");
  old->is_old = true;
  old->should_stop = true;
  portENTER_CRITICAL(&s_slot_lock);
  if (old->conn) {
    old->conn->retired = true;
  }
  portEXIT_CRITICAL(&s_slot_lock);

  // Shutdown socket to unblock recv
  if (old->socket >= 0) {
    shutdown(old->socket, SHUT_RDWR);
  }
  // Task will clean itself up
}

static void server_task(void *pvParameters) {
  (void)pvParameters;

  struct sockaddr_in server_addr, client_addr;
  socklen_t client_addr_len = sizeof(client_addr);

  if (s_slot_mutex == NULL) {
    s_slot_mutex = xSemaphoreCreateMutex();
    if (s_slot_mutex == NULL) {
      ESP_LOGE(TAG, "Failed to create slot mutex");
      server_task_active = false;
      return;
    }
  }

  // Initialize slots
  for (int i = 0; i < RTSP_MAX_CLIENTS; i++) {
    // After a restart an old client may still be cleaning up. It frees its
    // slot itself.
    if (clients[i].task)
      continue;
    clients[i].socket = -1;
    clients[i].conn = NULL;
    clients[i].task = NULL;
    clients[i].should_stop = false;
    clients[i].is_old = false;
    clients[i].claimed = false;
    clients[i].remote_control = false;
  }

  server_socket = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (server_socket < 0) {
    ESP_LOGE(TAG, "Failed to create socket: %d", errno);
    server_task_active = false;
    return;
  }

  int opt = 1;
  setsockopt(server_socket, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

  memset(&server_addr, 0, sizeof(server_addr));
  server_addr.sin_family = AF_INET;
  server_addr.sin_addr.s_addr = htonl(INADDR_ANY);
  server_addr.sin_port = htons(RTSP_PORT);

  if (bind(server_socket, (struct sockaddr *)&server_addr,
           sizeof(server_addr)) < 0) {
    ESP_LOGE(TAG, "Failed to bind: %d", errno);
    close(server_socket);
    server_socket = -1;
    server_task_active = false;
    return;
  }

  if (listen(server_socket, 5) < 0) {
    ESP_LOGE(TAG, "Failed to listen: %d", errno);
    close(server_socket);
    server_socket = -1;
    server_task_active = false;
    return;
  }

  ESP_LOGI(TAG, "RTSP server listening on port %d", RTSP_PORT);
  server_running = true;

  while (server_running) {
    int new_socket = accept(server_socket, (struct sockaddr *)&client_addr,
                            &client_addr_len);
    if (new_socket < 0) {
      if (server_running) {
        ESP_LOGE(TAG, "Failed to accept: %d", errno);
      }
      continue;
    }

    ESP_LOGI(TAG, "New client connected");

    // The previous session is not stopped here but in claim_session(), once
    // the new connection sends a request that drives audio.
    xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
    int new_slot = pick_slot_for_new_client();
    bool busy = clients[new_slot].task != NULL;
    if (busy) {
      // Its should_stop also keeps it from claiming the session meanwhile.
      clients[new_slot].should_stop = true;
      if (clients[new_slot].socket >= 0) {
        shutdown(clients[new_slot].socket, SHUT_RDWR);
      }
    }
    xSemaphoreGive(s_slot_mutex);

    // A slot's task must be gone before the slot is reused.
    if (busy) {
      int timeout = SLOT_EXIT_TIMEOUT;
      while (clients[new_slot].task != NULL && timeout > 0) {
        vTaskDelay(pdMS_TO_TICKS(SLOT_EXIT_POLL_MS));
        timeout--;
      }
      if (clients[new_slot].task != NULL) {
        ESP_LOGE(TAG, "Slot %d task did not exit in time", new_slot);
        close(new_socket);
        continue;
      }
    }

    xSemaphoreTake(s_slot_mutex, portMAX_DELAY);
    clients[new_slot].socket = new_socket;
    clients[new_slot].should_stop = false;
    clients[new_slot].is_old = false;
    clients[new_slot].hold = AUDIO_HELD;
    clients[new_slot].claimed = false;
    clients[new_slot].remote_control = false;

    // Start new client task immediately.
    clients[new_slot].task = NULL;
    BaseType_t task_ret =
        xTaskCreate(client_task, "rtsp_client", CLIENT_STACK_SIZE,
                    (void *)(intptr_t)new_slot, 5, &clients[new_slot].task);
    if (task_ret != pdPASS || clients[new_slot].task == NULL) {
      ESP_LOGE(TAG, "Failed to create client task");
      close(new_socket);
      clients[new_slot].socket = -1;
    }
    // The new task blocks on the mutex if it claims before this point.
    xSemaphoreGive(s_slot_mutex);
  }

  // Stop all clients
  for (int i = 0; i < RTSP_MAX_CLIENTS; i++) {
    if (clients[i].task != NULL) {
      clients[i].should_stop = true;
      if (clients[i].socket >= 0) {
        shutdown(clients[i].socket, SHUT_RDWR);
      }
    }
  }

  vTaskDelay(pdMS_TO_TICKS(500));

  if (server_socket >= 0) {
    close(server_socket);
    server_socket = -1;
  }

  server_task_active = false;
}

#define LISTEN_TIMEOUT_MS 2000

static bool rtsp_server_wait_for_task_stopped(int timeout_ticks) {
  while (server_task_active && timeout_ticks-- > 0) {
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  return !server_task_active;
}

bool rtsp_server_is_running(void) {
  return server_task_active && server_running;
}

esp_err_t rtsp_server_start(void) {
  if (server_task_active) {
    if (server_running) {
      return ESP_ERR_INVALID_STATE;
    }
    ESP_LOGW(TAG, "RTSP server task still stopping, waiting");
    if (!rtsp_server_wait_for_task_stopped(40)) {
      ESP_LOGE(TAG, "Previous RTSP server task did not stop");
      return ESP_ERR_INVALID_STATE;
    }
  }

  mrp_local_init();
  if (!rtsp_relay_init())
    return ESP_ERR_NO_MEM;
  server_task_active = true;
  static spiram_worker_t worker;
  if (!spiram_worker_run(&worker, server_task, "rtsp_server", SERVER_STACK_SIZE,
                         NULL, 5)) {
    server_task_active = false;
    return ESP_FAIL;
  }

  // The task opens the port itself. Without this wait a failure there left
  // the caller believing that AirPlay was up.
  for (int ms = 0; server_task_active && !server_running; ms += 10) {
    if (ms >= LISTEN_TIMEOUT_MS) {
      ESP_LOGE(TAG, "RTSP server is not listening after %d ms", ms);
      return ESP_ERR_TIMEOUT;
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
  return server_running ? ESP_OK : ESP_FAIL;
}

void rtsp_server_stop(void) {
  server_running = false;

  if (server_socket >= 0) {
    shutdown(server_socket, SHUT_RDWR);
    close(server_socket);
    server_socket = -1;
  }

  if (server_task_active) {
    if (!rtsp_server_wait_for_task_stopped(40)) {
      ESP_LOGW(TAG, "RTSP server task did not exit within timeout");
    }
  }
}
