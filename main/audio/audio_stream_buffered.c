// SPDX-FileCopyrightText: 2026 airplay-esp32 contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <errno.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "audio_buffered_read.h"
#include "audio_apap_open.h"
#include "apap_time.h"
#include "audio_receiver_internal.h"

#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "audio_trace.h"

#include "audio_crypto.h"
#include "network/socket_utils.h"

#define BUFFERED_AUDIO_PACKET_SIZE 8192
#define AUDIO_BUFFERED_STACK_SIZE  4096
// Bounded hand-off to the decode worker.  Long enough to ride out a decode
// hiccup, short enough that a wedged decoder cannot block stream teardown.
#define BUFFERED_ENQUEUE_TIMEOUT_MS 200U
// The lwIP core; core 1 is reserved for decode and I2S playback.
#define AUDIO_BUFFERED_TASK_CORE 0

static const char *TAG = "audio_buf";

// Only the reader closes accepted sockets. Stop may wake a blocked recv,
// but it must finish shutdown before the reader can recycle the descriptor.
// The single receiver starts streams serially. No lock on the packet path.
static StaticSemaphore_t socket_lock_storage;
static SemaphoreHandle_t socket_lock;

static bool reader_running(audio_stream_t *stream) {
  return __atomic_load_n(&stream->running, __ATOMIC_ACQUIRE);
}

static bool publish_client(audio_stream_t *stream, int fd) {
  xSemaphoreTake(socket_lock, portMAX_DELAY);
  bool running = reader_running(stream);
  if (running)
    audio_stream_state(stream)->buffered_client_socket = fd;
  xSemaphoreGive(socket_lock);
  return running;
}

static void close_client(audio_receiver_state_t *state, int fd) {
  xSemaphoreTake(socket_lock, portMAX_DELAY);
  state->buffered_client_socket = -1;
  xSemaphoreGive(socket_lock);
  close(fd);
}

// Only the reader sleeps. A new request replaces the old one; cancellation
// and stream shutdown are observed within one tick, even during a long test.
static uint32_t stall_request;
static uint32_t stall_serial;

void audio_receiver_debug_stall(uint32_t ms) {
  uint32_t serial = __atomic_add_fetch(&stall_serial, 1, __ATOMIC_RELAXED);
  __atomic_store_n(&stall_request, (serial << 16) | ms, __ATOMIC_RELEASE);
}

static void stall_reader(audio_stream_t *stream) {
  uint32_t request = __atomic_load_n(&stall_request, __ATOMIC_ACQUIRE);
  if (!(request & 0xffffU))
    return;
  int64_t start = esp_timer_get_time();
  int64_t until = start + (request & 0xffffU) * 1000LL;
  ESP_LOGI(TAG, "stall: start ms=%u", (unsigned)(request & 0xffffU));
  while (reader_running(stream) && esp_timer_get_time() < until &&
         __atomic_load_n(&stall_request, __ATOMIC_ACQUIRE) == request)
    vTaskDelay(1);
  ESP_LOGI(TAG, "stall: end elapsed_ms=%lld",
           (long long)((esp_timer_get_time() - start) / 1000));
  __atomic_compare_exchange_n(&stall_request, &request, 0, false,
                              __ATOMIC_RELAXED, __ATOMIC_RELAXED);
}

static bool keep_open = true;

void audio_receiver_set_keep_open(bool enable) {
  __atomic_store_n(&keep_open, enable, __ATOMIC_RELAXED);
}

bool audio_receiver_get_keep_open(void) {
  return __atomic_load_n(&keep_open, __ATOMIC_RELAXED);
}

// Keep the partial header or packet across timeouts until stop or peer EOF.
// Returns: positive = bytes read, 0 = connection closed, -1 = error
static ssize_t read_exact(audio_stream_t *stream, audio_receiver_state_t *state,
                          int sock, uint8_t *buf, size_t len) {
  size_t total = 0;
  while (total < len && reader_running(stream)) {
    stall_reader(stream);
    if (!reader_running(stream))
      break;
    ssize_t n = recv(sock, buf + total, len - total, 0);
    if (n > 0) {
      total += (size_t)n;
    } else if (n == 0) {
      // Connection closed by peer
      ESP_LOGI(TAG, "Buffered audio connection closed by peer");
      return 0;
    } else {
      const int error = errno;
      const bool playing = state->timing.playing;
      if (audio_buffered_retry(error, playing,
                               audio_receiver_get_keep_open())) {
        if (playing) {
          ESP_LOGW(TAG, "Quiet buffered socket, waiting for data");
        }
        vTaskDelay(pdMS_TO_TICKS(100));
        continue;
      }
      ESP_LOGE(TAG, "Buffered audio recv error: %d", error);
      return -1;
    }
  }
  return reader_running(stream) ? (ssize_t)total : -1;
}

static void buffered_audio_task(void *pvParameters) {
  audio_stream_t *stream = (audio_stream_t *)pvParameters;
  audio_receiver_state_t *state = audio_stream_state(stream);

  while (reader_running(stream)) {
    struct sockaddr_in client_addr;
    socklen_t addr_len = sizeof(client_addr);

    int client_sock = accept(state->buffered_listen_socket,
                             (struct sockaddr *)&client_addr, &addr_len);
    if (client_sock < 0) {
      if (errno != EAGAIN && errno != EWOULDBLOCK && reader_running(stream)) {
        ESP_LOGE(TAG, "Buffered audio accept error: %d", errno);
      }
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }

    if (!publish_client(stream, client_sock)) {
      close(client_sock);
      break;
    }
    audio_trace_data();

    struct timeval tv = {.tv_sec = 30, .tv_usec = 0};
    setsockopt(client_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    // Socket receive buffer: match lwIP's TCP receive window so the kernel
    // buffer can hold exactly what the TCP window allows in flight.  A larger
    // SO_RCVBUF (e.g. the old 65536) accumulates stale audio data that must
    // drain through the RTP gates on every track skip, adding transition
    // latency.  Keeping it at TCP_WND ties both knobs to a single sdkconfig
    // value (CONFIG_LWIP_TCP_WND_DEFAULT).
    int rcvbuf = CONFIG_LWIP_TCP_WND_DEFAULT;
    setsockopt(client_sock, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    uint8_t *packet = state->buffered_recv_buffer;
    if (!packet) {
      packet = heap_caps_malloc(BUFFERED_AUDIO_PACKET_SIZE,
                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (!packet) {
        packet = malloc(BUFFERED_AUDIO_PACKET_SIZE);
      }
      if (!packet) {
        ESP_LOGE(TAG, "Failed to allocate buffered audio packet buffer");
        close_client(state, client_sock);
        continue;
      }
      state->buffered_recv_buffer = packet;
    }

    const bool apap = stream->apap;
    bool logged_unit = false;
    unsigned markers = 0;
    while (reader_running(stream)) {
      // Back-pressure: with the decode queue nearly full, pause reading and
      // let TCP flow control slow the sender.  Only the queue counts: the
      // decoder waits on the timeline behind it, and the queue is deep enough
      // to take a sender's whole send-ahead beyond the timeline, so the socket
      // stays drained.  Segments left unread would pin Wi-Fi RX buffers for
      // as long as a pause lasts, and the receive window is many of them wide.
      while (reader_running(stream) &&
             audio_decode_worker_is_nearly_full(state->decode_worker)) {
        vTaskDelay(pdMS_TO_TICKS(10));
      }

      uint8_t len_buf[APAP_LENGTH_BYTES];
      const size_t prefix = apap ? APAP_LENGTH_BYTES : 2;
      if (read_exact(stream, state, client_sock, len_buf, prefix) !=
          (ssize_t)prefix)
        break;
      size_t data_len = ((size_t)len_buf[0] << 8) | len_buf[1];
      if (apap && apap_frame_length(len_buf, prefix, BUFFERED_AUDIO_PACKET_SIZE,
                                    &data_len) != APAP_OK) {
        ESP_LOGW(TAG, "Invalid APAP frame length");
        break;
      }
      if (data_len < prefix || data_len > BUFFERED_AUDIO_PACKET_SIZE) {
        ESP_LOGW(TAG, "Invalid buffered audio packet length: %zu", data_len);
        break;
      }
      size_t packet_len = data_len - prefix;
      if (read_exact(stream, state, client_sock, packet, packet_len) !=
          (ssize_t)packet_len) {
        break;
      }

      audio_trace_packet();
      state->stats.packets_received++;

      if (packet_len < 12) {
        state->stats.packets_dropped++;
        continue;
      }
      uint32_t seq_no, timestamp;
      const uint8_t *media = NULL;
      size_t media_len = 0;
      if (apap) {
        // Authenticate before changing any gate. Markers have a time but
        // no access unit and must not consume the first post-seek slot.
        apap_header_t h;
        int rc = apap_open_record(
            packet, packet_len, stream->encrypt.key, state->decrypt_buffer,
            state->decrypt_buffer_size, &h, &media, &media_len);
        if (rc != APAP_OK) {
          if (rc == APAP_ERR_AUTH)
            state->stats.decrypt_errors++;
          if (state->stats.packets_dropped++ < 3)
            ESP_LOGW(TAG, "APAP rejected rc=%d bytes=%zu", rc, packet_len);
          continue;
        }
        if (!media_len) {
          if (++markers <= 4)
            ESP_LOGI(TAG, "APAP marker seq=%lu", (unsigned long)h.seq);
          logged_unit = false;
          continue;
        }
        seq_no = h.seq;
        if (!apap_sample(h.time_value, h.time_scale, stream->format.sample_rate,
                         &timestamp)) {
          state->stats.packets_dropped++;
          continue;
        }
        if (!logged_unit) {
          ESP_LOGI(TAG, "APAP AAC seq=%lu time=%lld/%lu sample=%lu bytes=%zu",
                   (unsigned long)seq_no, (long long)h.time_value,
                   (unsigned long)h.time_scale, (unsigned long)timestamp,
                   media_len);
          logged_unit = true;
        }
      } else {
        seq_no = (packet[1] << 16) | (packet[2] << 8) | packet[3];
        timestamp = ((uint32_t)packet[4] << 24) | (packet[5] << 16) |
                    (packet[6] << 8) | packet[7];
      }

      // Snapshot the epoch before the gate so a seek that lands between the
      // gate and the decode invalidates this packet rather than letting it
      // reach the timeline of the new segment.
      uint32_t epoch;
      audio_seek_result_t result;
      do {
        epoch = audio_epoch_get(&state->engine_v2.epoch);
        result = audio_seek_packet(&state->seek_gate, seq_no);
        if (result == SEEK_RETRY) {
          vTaskDelay(1);
        }
      } while (result == SEEK_RETRY && reader_running(stream));
      if (!reader_running(stream)) {
        break;
      }
      (void)__atomic_add_fetch(&state->engine_v2.diag_rx_packets, 1U,
                               __ATOMIC_RELAXED);

      // Drop stale pre-seek/old-track packets before AES and AAC work.  The
      // bytes still have to be drained from TCP (done above), but they no
      // longer consume decoder time or enter the PCM ring buffer.
      if (result == SEEK_OLD) {
        state->seek_backlog_dropped++;
      }
      if (result == SEEK_OLD ||
          (!audio_seek_ordered(&state->seek_gate) &&
           !audio_stream_accept_timestamp(state, timestamp))) {
        state->stats.packets_dropped++;
        (void)__atomic_add_fetch(&state->engine_v2.diag_gate_drops, 1U,
                                 __ATOMIC_RELAXED);
        continue;
      }

      if (!apap) {
        uint8_t *decrypted = state->decrypt_buffer;
        size_t decrypt_capacity = state->decrypt_buffer_size;
        if (!decrypted) {
          decrypted = packet + 12;
          decrypt_capacity = packet_len > 12 ? packet_len - 12 : 0;
        }

        int decrypted_len = audio_crypto_decrypt_buffered(
            &stream->encrypt, packet, packet_len, decrypted, decrypt_capacity);
        if (decrypted_len < 0) {
          state->stats.decrypt_errors++;
          state->stats.packets_dropped++;
          continue;
        }

        media = decrypted;
        media_len = (size_t)decrypted_len;
      }

      state->stats.last_seq = (uint16_t)(seq_no & 0xFFFF);
      state->stats.last_timestamp = timestamp;
      if (result == SEEK_FIRST || result == SEEK_RENUMBERED) {
        state->seek_backlog_ended = true;
        ESP_LOGI(TAG,
                 "Seek: seq=%" PRIu32 " rtp=%" PRIu32 " backlog=%" PRIu32 "%s",
                 seq_no & SEEK_SEQ_MASK, timestamp, state->seek_backlog_dropped,
                 result == SEEK_RENUMBERED ? " renumbered" : "");
      }

      state->blocks_read++;
      state->blocks_read_in_sequence++;

      // Hand the access unit to the decode worker.  Decoding on this task
      // would stall the TCP reader for the duration of every AAC frame, which
      // is what previously turned a transient decode hiccup into dropped
      // packets and a visible gap.
      const audio_encoded_packet_t encoded = {
          .epoch = epoch,
          .rtp_timestamp = timestamp,
          .payload = media,
          .payload_len = media_len,
          .prime_mute = audio_stream_aac_prime_mute_wanted(state),
      };

      const audio_decode_enqueue_result_t enq = audio_decode_worker_enqueue(
          state->decode_worker, &encoded, BUFFERED_ENQUEUE_TIMEOUT_MS);
      if (enq == AUDIO_DECODE_ENQUEUE_OK) {
        (void)__atomic_add_fetch(&state->engine_v2.diag_enqueue_ok, 1U,
                                 __ATOMIC_RELAXED);
      } else {
        state->stats.packets_dropped++;
        (void)__atomic_add_fetch(enq == AUDIO_DECODE_ENQUEUE_RETRY
                                     ? &state->engine_v2.diag_enqueue_retries
                                     : &state->engine_v2.diag_queue_drops,
                                 1U, __ATOMIC_RELAXED);
      }
    }

    audio_receiver_debug_stall(0);
    close_client(state, client_sock);
  }

  // Last access to the stream and receiver before signalling completion.
  __atomic_store_n(&state->buffered_reader_live, false, __ATOMIC_RELEASE);
  vTaskDelete(NULL);
}

static bool reader_live(audio_receiver_state_t *state) {
  return __atomic_load_n(&state->buffered_reader_live, __ATOMIC_ACQUIRE);
}

static esp_err_t buffered_start(audio_stream_t *stream, uint16_t port) {
  audio_receiver_state_t *state = audio_stream_state(stream);
  if (reader_running(stream)) {
    ESP_LOGI(TAG, "Buffered audio already running, continuing");
    return ESP_OK;
  }
  if (reader_live(state))
    return ESP_ERR_INVALID_STATE;
  if (!socket_lock)
    socket_lock = xSemaphoreCreateMutexStatic(&socket_lock_storage);
  if (!socket_lock)
    return ESP_ERR_NO_MEM;

  uint16_t bound_port = port;
  state->buffered_listen_socket =
      socket_utils_bind_tcp_listener(port, 1, true, &bound_port);
  if (state->buffered_listen_socket < 0) {
    return ESP_FAIL;
  }
  state->buffered_port = bound_port;

  __atomic_store_n(&stream->running, true, __ATOMIC_RELEASE);

  __atomic_store_n(&state->buffered_reader_live, true, __ATOMIC_RELEASE);
  // Kept on the lwIP core so it does not migrate onto core 1 and compete with
  // the decoder and the I2S playback task.
  BaseType_t task_ret = xTaskCreatePinnedToCore(
      buffered_audio_task, "buff_audio",
      AUDIO_BUFFERED_STACK_SIZE + (stream->apap ? 1024 : 0), stream, 5,
      NULL, AUDIO_BUFFERED_TASK_CORE);
  if (task_ret != pdPASS) {
    __atomic_store_n(&state->buffered_reader_live, false, __ATOMIC_RELEASE);
    state->buffered_port = 0;
    ESP_LOGE(TAG, "Failed to create buffered audio task");
    close(state->buffered_listen_socket);
    state->buffered_listen_socket = -1;
    __atomic_store_n(&stream->running, false, __ATOMIC_RELEASE);
    return ESP_FAIL;
  }

  // Worst-case memory snapshot: buffered streaming is the heaviest concurrent
  // load (WiFi + lwip + decoder + PCM ring, plus BT controller resident on
  // squeezeamp-bt).  Use this to size WiFi/TCP buffers without risking OOM.
  ESP_LOGI(TAG,
           "Buffered start: free heap %lu DRAM (largest block %lu), "
           "%lu SPIRAM",
           (unsigned long)heap_caps_get_free_size(AUDIO_DRAM_CAPS),
           (unsigned long)heap_caps_get_largest_free_block(AUDIO_DRAM_CAPS),
           (unsigned long)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

  return ESP_OK;
}

static void buffered_stop(audio_stream_t *stream) {
  audio_receiver_state_t *state = audio_stream_state(stream);
  if (!reader_running(stream) && !reader_live(state))
    return;

  xSemaphoreTake(socket_lock, portMAX_DELAY);
  __atomic_store_n(&stream->running, false, __ATOMIC_RELEASE);
  if (state->buffered_client_socket >= 0)
    shutdown(state->buffered_client_socket, SHUT_RDWR);
  xSemaphoreGive(socket_lock);
  audio_receiver_debug_stall(0);

  // The listener is nonblocking. Keep it valid through the last accept.
  // A slow reader retains ownership even if the next RTSP claim times out.
  for (unsigned waits = 0; reader_live(state); ++waits) {
    if (waits == 20)
      ESP_LOGW(TAG, "Waiting for buffered reader before releasing audio");
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  if (state->buffered_listen_socket >= 0) {
    close(state->buffered_listen_socket);
    state->buffered_listen_socket = -1;
  }

  if (state->buffered_recv_buffer) {
    heap_caps_free(state->buffered_recv_buffer);
    state->buffered_recv_buffer = NULL;
  }

  state->buffered_port = 0;
}

static uint16_t buffered_get_port(audio_stream_t *stream) {
  audio_receiver_state_t *state = audio_stream_state(stream);
  return state->buffered_port;
}

static bool buffered_is_running(audio_stream_t *stream) {
  return reader_running(stream);
}

static void buffered_destroy(audio_stream_t *stream) {
  if (!stream) {
    return;
  }

  buffered_stop(stream);
  free(stream);
}

const audio_stream_ops_t audio_stream_buffered_ops = {
    .start = buffered_start,
    .stop = buffered_stop,
    .receive_packet = NULL,
    .decrypt_payload = NULL,
    .get_port = buffered_get_port,
    .is_running = buffered_is_running,
    .destroy = buffered_destroy};
