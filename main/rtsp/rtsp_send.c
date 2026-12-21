// SPDX-License-Identifier: GPL-3.0-or-later
#include "rtsp_send.h"

#include <errno.h>
#include <sys/select.h>
#include <sys/socket.h>

#include "audio_receiver.h"
#include "esp_timer.h"

// Whole-reply ceiling. An audio sender was measured recovering after 8.8 to
// 10.7 s without reading (d82a26b), so ending it sooner would cut playback
// that comes back by itself.
#define SEND_CEILING_US 12000000LL
// Other peers are given up after this long without accepting a byte. Not a
// limit on the whole reply: 41 KB of artwork has taken 2.2 s on a live link.
#define SEND_STALL_US 2000000LL

static bool short_limit = true;

bool rtsp_send_short_limit(void) {
  return __atomic_load_n(&short_limit, __ATOMIC_RELAXED);
}

void rtsp_send_set_short_limit(bool enabled) {
  __atomic_store_n(&short_limit, enabled, __ATOMIC_RELAXED);
}

int64_t rtsp_send_deadline(void) {
  return esp_timer_get_time() + SEND_CEILING_US;
}

int rtsp_send_until(int fd, const uint8_t *data, size_t len, int64_t deadline,
                    bool audio_owner) {
  const bool limit_stall = !audio_owner && rtsp_send_short_limit();
  int64_t blocked_since = 0;
  bool reported = false;
  int failure = 0;
  while (len) {
    if (esp_timer_get_time() >= deadline) {
      failure = ETIMEDOUT;
      break;
    }
    // A socket send timeout alone restarts on every partial write.
    ssize_t n = send(fd, data, len, MSG_DONTWAIT);
    if (n > 0) {
      data += n;
      len -= (size_t)n;
      blocked_since = 0;
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (!n || (errno != EAGAIN && errno != EWOULDBLOCK)) {
      failure = !n ? EPIPE : errno;
      break;
    }

    int64_t now = esp_timer_get_time();
    if (!blocked_since)
      blocked_since = now;
    if (audio_owner && !reported && now - blocked_since >= 300000) {
      reported = true;
      audio_receiver_note_sender_unresponsive();
    }
    int64_t give_up = deadline;
    if (limit_stall && blocked_since + SEND_STALL_US < give_up)
      give_up = blocked_since + SEND_STALL_US;
    if (now >= give_up) {
      failure = ETIMEDOUT;
      break;
    }
    int64_t wait_us = give_up - now;
    if (wait_us > 300000)
      wait_us = 300000;
    struct timeval tv = {.tv_usec = (suseconds_t)wait_us};
    fd_set writable;
    FD_ZERO(&writable);
    FD_SET(fd, &writable);
    if (select(fd + 1, NULL, &writable, NULL, &tv) < 0 && errno != EINTR) {
      failure = errno;
      break;
    }
  }
  if (reported)
    audio_receiver_note_sender_responsive();
  if (failure) {
    // The peer may have only part of a frame. Its owner closes the fd.
    shutdown(fd, SHUT_RDWR);
    errno = failure;
    return -1;
  }
  return 0;
}
