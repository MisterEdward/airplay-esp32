#include "rtsp_mdc.h"

#include <errno.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "bplist_dump.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hap_internal.h"
#include "mdc_codec.h"
#include "socket_utils.h"
#include "spiram_worker.h"
#include "sodium.h"
#include "srp.h"

static const char *TAG = "mdc";

#define MDC_MSG_MAX           (32 * 1024)
#define MDC_DUMP_BYTES        6144
#define MDC_ACCEPT_TIMEOUT_MS 20000
#define MDC_STACK             8192

typedef struct {
  rtsp_conn_t *conn;
  uint32_t sid;
  int listen_fd;
  int fd;
  volatile bool stop;
  volatile bool running;
  /* Key candidates: the full SRP key (transient pairing) and the 32-byte
   * shared secret. */
  uint8_t ikm[2][64];
  size_t ikm_len[2];
  int n_ikm;
  char salt[48];
  size_t salt_len;
  uint8_t read_key[MDC_KEY_BYTES];
  uint8_t write_key[MDC_KEY_BYTES];
  bool keyed;
  uint64_t rctr;
  uint64_t wctr;
  uint32_t messages;
} mdc_state_t;

static mdc_state_t s_mdc = {.listen_fd = -1, .fd = -1};

static void *mdc_alloc(size_t n) {
  void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : malloc(n);
}

/* Read exactly n bytes; false on close, error or stop. */
static bool read_exact(mdc_state_t *m, uint8_t *buf, size_t n) {
  size_t got = 0;
  while (got < n) {
    if (m->stop) {
      return false;
    }
    ssize_t r = recv(m->fd, buf + got, n - got, 0);
    if (r > 0) {
      got += (size_t)r;
    } else if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      continue; /* receive timeout: re-check stop */
    } else {
      return false;
    }
  }
  return true;
}

static bool send_exact(int fd, const uint8_t *buf, size_t n) {
  while (n > 0) {
    ssize_t w = send(fd, buf, n, 0);
    if (w <= 0) {
      return false;
    }
    buf += w;
    n -= (size_t)w;
  }
  return true;
}

static void derive(const mdc_state_t *m, int ikm, const char *info,
                   uint8_t out[MDC_KEY_BYTES]) {
  hap_hkdf_sha512((const uint8_t *)m->salt, m->salt_len, m->ikm[ikm],
                  m->ikm_len[ikm], (const uint8_t *)info, strlen(info), out,
                  MDC_KEY_BYTES);
}

static bool open_block(const uint8_t *key, uint64_t ctr, const uint8_t len[2],
                       const uint8_t *ct, size_t ct_len, uint8_t *pt) {
  uint8_t nonce[12];
  unsigned long long pt_len = 0;
  mdc_nonce(ctr, nonce);
  return crypto_aead_chacha20poly1305_ietf_decrypt(
             pt, &pt_len, NULL, ct, ct_len, len, 2, nonce, key) == 0;
}

/* First block: find which ikm and which direction authenticate. */
static bool select_keys(mdc_state_t *m, const uint8_t len[2], const uint8_t *ct,
                        size_t ct_len, uint8_t *pt) {
  static const char *out_info = "DataStream-Output-Encryption-Key";
  static const char *in_info = "DataStream-Input-Encryption-Key";
  for (int i = 0; i < m->n_ikm; i++) {
    uint8_t out_key[MDC_KEY_BYTES];
    uint8_t in_key[MDC_KEY_BYTES];
    derive(m, i, out_info, out_key);
    derive(m, i, in_info, in_key);
    for (int dir = 0; dir < 2; dir++) {
      const uint8_t *rk = dir == 0 ? out_key : in_key;
      if (open_block(rk, 0, len, ct, ct_len, pt)) {
        memcpy(m->read_key, rk, MDC_KEY_BYTES);
        memcpy(m->write_key, dir == 0 ? in_key : out_key, MDC_KEY_BYTES);
        ESP_LOGI(TAG,
                 "sid=%" PRIu32 " keys: ikm %zu bytes, reads with %s, writes "
                 "with %s",
                 m->sid, m->ikm_len[i], dir == 0 ? "Output" : "Input",
                 dir == 0 ? "Input" : "Output");
        sodium_memzero(out_key, sizeof(out_key));
        sodium_memzero(in_key, sizeof(in_key));
        return true;
      }
    }
    sodium_memzero(out_key, sizeof(out_key));
    sodium_memzero(in_key, sizeof(in_key));
  }
  return false;
}

static bool send_message(mdc_state_t *m, const uint8_t *msg, size_t len) {
  uint8_t block[2 + MDC_BLOCK_MAX + MDC_TAG_BYTES];
  while (len > 0) {
    size_t n = len > MDC_BLOCK_MAX ? MDC_BLOCK_MAX : len;
    uint8_t nonce[12];
    unsigned long long ct_len = 0;
    block[0] = (uint8_t)(n & 0xff);
    block[1] = (uint8_t)(n >> 8);
    mdc_nonce(m->wctr++, nonce);
    crypto_aead_chacha20poly1305_ietf_encrypt(block + 2, &ct_len, msg, n, block,
                                              2, NULL, nonce, m->write_key);
    if (!send_exact(m->fd, block, 2 + (size_t)ct_len)) {
      return false;
    }
    msg += n;
    len -= n;
  }
  return true;
}

static volatile bool s_verbose;

void rtsp_mdc_set_verbose(bool verbose) {
  s_verbose = verbose;
}

bool rtsp_mdc_get_verbose(void) {
  return s_verbose;
}

static void log_message(mdc_state_t *m, const mdc_header_t *h,
                        const uint8_t *msg, char *dump) {
  char kind[5];
  char cmd[5];
  mdc_fourcc_str(h->kind, kind);
  mdc_fourcc_str(h->command, cmd);
  ESP_LOGI(TAG,
           "sid=%" PRIu32 " #%" PRIu32 " %s %s id=%" PRIu64
           " param=0x%016" PRIx64 " status=%" PRId32 " len=%" PRIu32,
           m->sid, m->messages, kind, cmd, h->request_id, h->param, h->status,
           h->total_len);
  size_t body = h->total_len - MDC_HEADER_BYTES;
  if (body == 0 || !s_verbose) {
    return;
  }
  bplist_dump_sanitized(msg + MDC_HEADER_BYTES, body, dump, MDC_DUMP_BYTES);
  for (const char *line = dump; *line;) {
    const char *nl = strchr(line, '\n');
    size_t n = nl ? (size_t)(nl - line) : strlen(line);
    ESP_LOGI(TAG, "| %.*s", (int)n, line);
    line += n + (nl ? 1 : 0);
  }
}

static void handle_message(mdc_state_t *m, const uint8_t *msg,
                           const mdc_header_t *h, char *dump) {
  m->messages++;
  log_message(m, h, msg, dump);
  size_t written = 0;
  // The log dump is no longer needed. Reuse its PSRAM for the plist reply.
  if (h->kind == MDC_KIND_SYNC || h->kind == MDC_KIND_ASYN) {
    (void)rtsp_mdc_apply(m->conn, h->command, msg + MDC_HEADER_BYTES,
                         h->total_len - MDC_HEADER_BYTES, &m->stop,
                         (uint8_t *)dump, 512, &written);
  }
  if (h->kind != MDC_KIND_SYNC) {
    return;
  }
  uint8_t reply[MDC_HEADER_BYTES + 512];
  size_t n =
      mdc_build_reply(reply, sizeof(reply), h->param, h->request_id, 0,
                      written ? (const uint8_t *)dump : mdc_empty_dict_plist,
                      written ? written : sizeof(mdc_empty_dict_plist));
  if (n == 0 || !send_message(m, reply, n)) {
    ESP_LOGW(TAG, "sid=%" PRIu32 " reply to id=%" PRIu64 " failed", m->sid,
             h->request_id);
  }
}

static bool accept_client(mdc_state_t *m) {
  int64_t waited = 0;
  while (!m->stop && waited < MDC_ACCEPT_TIMEOUT_MS) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(m->listen_fd, &rfds);
    struct timeval tv = {.tv_sec = 0, .tv_usec = 200000};
    int r = select(m->listen_fd + 1, &rfds, NULL, NULL, &tv);
    waited += 200;
    if (r > 0) {
      m->fd = accept(m->listen_fd, NULL, NULL);
      return m->fd >= 0;
    }
    if (r < 0) {
      return false;
    }
  }
  return false;
}

static void mdc_task(void *arg) {
  mdc_state_t *m = (mdc_state_t *)arg;
  uint8_t *block = mdc_alloc(MDC_BLOCK_MAX + MDC_TAG_BYTES);
  uint8_t *msg = mdc_alloc(MDC_MSG_MAX);
  char *dump = mdc_alloc(MDC_DUMP_BYTES);
  size_t have = 0;

  if (!block || !msg || !dump) {
    ESP_LOGE(TAG, "sid=%" PRIu32 " out of memory", m->sid);
    goto out;
  }
  if (!accept_client(m)) {
    ESP_LOGW(TAG, "sid=%" PRIu32 " no MDC connection", m->sid);
    goto out;
  }
  ESP_LOGI(TAG, "sid=%" PRIu32 " MDC connected", m->sid);
  struct timeval tv = {.tv_sec = 0, .tv_usec = 500000};
  setsockopt(m->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  int one = 1;
  setsockopt(m->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  socket_utils_watch_peer(m->fd);

  for (;;) {
    uint8_t len[2];
    if (!read_exact(m, len, 2)) {
      break;
    }
    size_t n = (size_t)len[0] | ((size_t)len[1] << 8);
    if (n == 0 || n > MDC_BLOCK_MAX ||
        !read_exact(m, block, n + MDC_TAG_BYTES)) {
      ESP_LOGW(TAG, "sid=%" PRIu32 " bad block length %zu", m->sid, n);
      break;
    }
    if (have + n > MDC_MSG_MAX) {
      ESP_LOGW(TAG, "sid=%" PRIu32 " message over %d bytes", m->sid,
               MDC_MSG_MAX);
      break;
    }
    bool ok = m->keyed
                  ? open_block(m->read_key, m->rctr, len, block,
                               n + MDC_TAG_BYTES, msg + have)
                  : select_keys(m, len, block, n + MDC_TAG_BYTES, msg + have);
    if (!ok) {
      ESP_LOGW(TAG,
               "sid=%" PRIu32 " block %" PRIu64 " (%zu bytes) did not "
               "authenticate%s",
               m->sid, m->rctr, n, m->keyed ? "" : " with any key candidate");
      break;
    }
    m->keyed = true;
    m->rctr++;
    have += n;
    while (have >= MDC_HEADER_BYTES) {
      mdc_header_t h;
      if (!mdc_parse_header(msg, have, MDC_MSG_MAX, &h)) {
        ESP_LOGW(TAG, "sid=%" PRIu32 " bad message header", m->sid);
        goto out;
      }
      if (have < h.total_len) {
        break;
      }
      handle_message(m, msg, &h, dump);
      memmove(msg, msg + h.total_len, have - h.total_len);
      have -= h.total_len;
    }
  }
  ESP_LOGI(TAG, "sid=%" PRIu32 " MDC closed after %" PRIu32 " messages", m->sid,
           m->messages);

out:
  if (m->fd >= 0) {
    close(m->fd);
    m->fd = -1;
  }
  if (m->listen_fd >= 0) {
    close(m->listen_fd);
    m->listen_fd = -1;
  }
  free(block);
  free(msg);
  free(dump);
  sodium_memzero(m->ikm, sizeof(m->ikm));
  sodium_memzero(m->read_key, sizeof(m->read_key));
  sodium_memzero(m->write_key, sizeof(m->write_key));
  m->running = false; // rtsp_mdc_start may reuse *m from here on
}

void rtsp_mdc_stop(uint32_t sid) {
  if (!s_mdc.running || (sid != 0 && s_mdc.sid != sid)) {
    return;
  }
  s_mdc.stop = true;
  /* The task polls the flag at least every 500 ms. */
  for (int i = 0; i < 40 && s_mdc.running; i++) {
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  if (s_mdc.running) {
    ESP_LOGW(TAG, "sid=%" PRIu32 " MDC task did not stop", s_mdc.sid);
  }
}

esp_err_t rtsp_mdc_start(rtsp_conn_t *conn, uint32_t sid,
                         const hap_session_t *hap, uint64_t seed,
                         uint16_t *port) {
  rtsp_mdc_stop(0);
  if (s_mdc.running) {
    return ESP_ERR_INVALID_STATE;
  }
  if (!hap || !hap->session_established) {
    return ESP_ERR_INVALID_STATE;
  }
  mdc_state_t *m = &s_mdc;
  memset(m, 0, sizeof(*m));
  m->listen_fd = -1;
  m->fd = -1;
  m->conn = conn;
  m->sid = sid;
  m->salt_len = mdc_salt(seed, m->salt, sizeof(m->salt));

  if (hap->pair_setup_transient && hap->srp) {
    size_t key_len = 0;
    const uint8_t *key = srp_get_session_key(hap->srp, &key_len);
    if (key && key_len > 0 && key_len <= sizeof(m->ikm[0])) {
      memcpy(m->ikm[m->n_ikm], key, key_len);
      m->ikm_len[m->n_ikm++] = key_len;
    }
  }
  memcpy(m->ikm[m->n_ikm], hap->shared_secret, sizeof(hap->shared_secret));
  m->ikm_len[m->n_ikm++] = sizeof(hap->shared_secret);

  uint16_t bound = 0;
  m->listen_fd = socket_utils_bind_tcp_listener(0, 1, false, &bound);
  if (m->listen_fd < 0) {
    sodium_memzero(m->ikm, sizeof(m->ikm));
    return ESP_FAIL;
  }
  m->running = true;
  static spiram_worker_t worker;
  if (!spiram_worker_run(&worker, mdc_task, "mdc", MDC_STACK, m, 5)) {
    close(m->listen_fd);
    m->listen_fd = -1;
    m->running = false;
    sodium_memzero(m->ikm, sizeof(m->ikm));
    return ESP_ERR_NO_MEM;
  }
  *port = bound;
  ESP_LOGI(TAG, "sid=%" PRIu32 " MDC listening on %u (%d key candidates)", sid,
           bound, m->n_ikm);
  return ESP_OK;
}
