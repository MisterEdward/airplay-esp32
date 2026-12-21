// SPDX-License-Identifier: GPL-3.0-or-later
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "audio_receiver.h"
#include "esp_timer.h"
#include "rtsp_send.h"

static unsigned stalled, cleared;
static uint8_t bytes[131072];

void audio_receiver_note_sender_unresponsive(void) {
  ++stalled;
}
void audio_receiver_note_sender_responsive(void) {
  ++cleared;
}

static void open_pair(int fd[2]) {
  int size = 4096;
  assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
  // Darwin AF_UNIX can block a large write despite MSG_DONTWAIT.
  // Match lwIP TCP, which passes NETCONN_DONTBLOCK to netconn_write_partly.
  assert(!fcntl(fd[0], F_SETFL, fcntl(fd[0], F_GETFL) | O_NONBLOCK));
  assert(!setsockopt(fd[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)));
}

static void *slow_reader(void *arg) {
  int fd = *(int *)arg;
  struct timespec pause = {.tv_nsec = 400000000};
  nanosleep(&pause, NULL);
  uint8_t buf[4096];
  size_t offset = 0;
  while (offset < sizeof(bytes)) {
    ssize_t n = recv(fd, buf, sizeof(buf), 0);
    assert(n > 0 && (size_t)n <= sizeof(bytes) - offset);
    assert(!memcmp(buf, bytes + offset, (size_t)n));
    offset += (size_t)n;
  }
  return NULL;
}

// Reads all the time, but needs longer than the stall limit in total, like
// the 41 KB artwork reply that took 2.2 s on the speaker.
static void *steady_reader(void *arg) {
  int fd = *(int *)arg;
  uint8_t buf[1024];
  while (recv(fd, buf, sizeof(buf), 0) > 0) {
    struct timespec pause = {.tv_nsec = 65000000};
    nanosleep(&pause, NULL);
  }
  return NULL;
}

static void steady_transfer(void) {
  int fd[2];
  open_pair(fd);
  pthread_t reader;
  assert(!pthread_create(&reader, NULL, steady_reader, &fd[1]));
  int64_t start = esp_timer_get_time();
  assert(
      !rtsp_send_until(fd[0], bytes, 48 * 1024, rtsp_send_deadline(), false));
  int64_t took = esp_timer_get_time() - start;
  assert(took > 2200000);
  printf("Slow but steady probe kept for %lld ms\n", (long long)(took / 1000));
  close(fd[0]);
  assert(!pthread_join(reader, NULL));
  close(fd[1]);
}

static void stalled_reader(bool owner) {
  int fd[2];
  open_pair(fd);
  stalled = cleared = 0;
  int64_t start = esp_timer_get_time();
  // The owner only has the ceiling, shortened here but past the stall limit.
  int64_t deadline = owner ? start + 2600000 : rtsp_send_deadline();
  int64_t expected = owner ? deadline : start + 2000000;
  // Simulate an encrypted frame header and payload sharing one deadline.
  assert(!rtsp_send_until(fd[0], bytes, 2, deadline, owner));
  assert(rtsp_send_until(fd[0], bytes + 2, sizeof(bytes) - 2, deadline,
                         owner) == -1);
  assert(errno == ETIMEDOUT);
  int64_t end = esp_timer_get_time();
  assert(end >= expected && end < expected + 500000);
  assert(send(fd[0], bytes, 1, MSG_DONTWAIT) < 0);
  assert(stalled == owner && cleared == owner);
  printf("Unresponsive %s shut down after %lld ms\n",
         owner ? "sender" : "probe", (long long)((end - start) / 1000));
  close(fd[0]);
  close(fd[1]);
}

static void expired_deadline(void) {
  int fd[2];
  open_pair(fd);
  assert(rtsp_send_until(fd[0], bytes, 1, esp_timer_get_time() - 1, false) ==
         -1);
  assert(errno == ETIMEDOUT);
  close(fd[0]);
  close(fd[1]);
}

int main(void) {
  alarm(20);
  signal(SIGPIPE, SIG_IGN);
  for (size_t i = 0; i < sizeof(bytes); ++i)
    bytes[i] = (uint8_t)i;
  assert(rtsp_send_short_limit());
  stalled_reader(true);
  stalled_reader(false);
  steady_transfer();
  expired_deadline();
  assert(rtsp_send_deadline() - esp_timer_get_time() > 11900000);
  stalled = cleared = 0;

  int fd[2];
  open_pair(fd);
  pthread_t reader;
  assert(!pthread_create(&reader, NULL, slow_reader, &fd[1]));
  assert(!rtsp_send_until(fd[0], bytes, sizeof(bytes), rtsp_send_deadline(),
                          true));
  assert(!pthread_join(reader, NULL));
  assert(stalled == 1 && cleared == stalled);
  close(fd[0]);
  close(fd[1]);
  puts("RTSP partial writes and recovery passed");
  return 0;
}
