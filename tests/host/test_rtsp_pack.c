// SPDX-License-Identifier: GPL-3.0-or-later
// Run the actual RTSP writer and retry loop against a bounded memory socket.
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>

#include "rtsp_crypto.h"

static uint8_t wire[4096];
static size_t used, calls, limit, fail_at;
static unsigned timeouts, stalled, recovered;

static void audio_receiver_note_sender_unresponsive(void) {
  stalled++;
}
static void audio_receiver_note_sender_responsive(void) {
  recovered++;
}

static ssize_t test_send(int fd, const void *buf, size_t n, int flags) {
  assert(fd == 42 && flags == 0 && n > 0);
  calls++;
  if (used == fail_at) {
    errno = EPIPE;
    return -1;
  }
  if (used && timeouts) {
    timeouts--;
    errno = EAGAIN;
    return -1;
  }
  if (n > limit) {
    n = limit;
  }
  assert(used + n <= sizeof(wire));
  memcpy(wire + used, buf, n);
  used += n;
  return (ssize_t)n;
}

#ifndef TEST_WITH_SODIUM
// Deterministic stand-in for the library. Encode the associated data and
// nonce in the tag so a change to either is visible in the byte comparison.
static int crypto_aead_chacha20poly1305_ietf_encrypt(
    uint8_t *out, unsigned long long *size, const uint8_t *in,
    unsigned long long len, const uint8_t *ad, unsigned long long adlen,
    const uint8_t *unused, const uint8_t *nonce, const uint8_t *key) {
  (void)unused;
  (void)key;
  assert(adlen == 2 && (ad[0] + 256U * ad[1]) == len);
  memcpy(out, in, len);
  memcpy(out + len, nonce, 12);
  memcpy(out + len + 12, ad, 2);
  memset(out + len + 14, 0x55, 2);
  *size = len + 16;
  return 0;
}
#define crypto_aead_chacha20poly1305_ietf_decrypt(buf, ...) ((void)(buf), -1)
#endif

#define ESP_LOGE(tag, ...) ((void)(tag))
#define send               test_send
#include "../../main/rtsp/rtsp_crypto.c"
#undef send

static uint8_t payload[2049], reference[sizeof(wire)];
static hap_session_t hap;
static rtsp_conn_t conn = {.encrypted_mode = true, .hap_session = &hap};

static void reset(int pack, int traced) {
  rtsp_crypto_set_pack(pack);
  assert(rtsp_crypto_get_pack() == !!pack);
  conn.start_traced = traced;
  hap.encrypt_nonce = 7;
  used = calls = timeouts = stalled = recovered = 0;
  limit = fail_at = SIZE_MAX;
}

static void check(size_t n) {
  const size_t blocks = (n + 1023) / 1024;
  reset(0, 0);
  assert(rtsp_crypto_write_frame(42, &conn, payload, n) == 0);
  assert(used == n + 18 * blocks && calls == 2 * blocks);
  assert(hap.encrypt_nonce == 7 + blocks);
  const size_t total = used;
  memcpy(reference, wire, total);
  for (int traced = 0; traced <= 1; traced++) {
    reset(1, traced);
    assert(rtsp_crypto_write_frame(42, &conn, payload, n) == 0);
    assert(calls == (traced ? 2 : 1) * blocks);
    assert(hap.encrypt_nonce == 7 + blocks);
    assert(used == total && !memcmp(reference, wire, total));
  }
  if (!n)
    return;

  // Stop halfway through the prefix, time out twice and make progress again.
  for (int pack = 0; pack <= 1; pack++) {
    reset(pack, 0);
    limit = 1;
    timeouts = 2;
    assert(rtsp_crypto_write_frame(42, &conn, payload, n) == 0);
    assert(used == total && !memcmp(reference, wire, total));
    assert(stalled == 1 && recovered == 1 && hap.encrypt_nonce == 7 + blocks);
    reset(pack, 0);
    limit = fail_at = 1;
    assert(rtsp_crypto_write_frame(42, &conn, payload, n) == -1);
    assert(used == 1 && hap.encrypt_nonce == 7);
  }
}

int main(void) {
  assert(!rtsp_crypto_get_pack());
  for (size_t i = 0; i < sizeof(payload); i++)
    payload[i] = (uint8_t)i;
  const size_t lengths[] = {0,   1,    56,   57,   123,  200, 257,
                            666, 1023, 1024, 1025, 2048, 2049};
  for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++)
    check(lengths[i]);
  puts("RTSP startup writes passed (bytes, calls, retry, failure, cutoff)");
}
