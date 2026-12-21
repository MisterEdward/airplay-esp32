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

static void stalled_reader(bool owner) {
  int fd[2];
  open_pair(fd);
  int64_t start = esp_timer_get_time();
  int64_t deadline = rtsp_send_deadline();
  assert(deadline - start >= 2000000 && deadline - start < 2050000);
  if (!owner)
    deadline = start + 450000;
  // Simulate an encrypted frame header and payload sharing one deadline.
  assert(!rtsp_send_until(fd[0], bytes, 2, deadline, owner));
  assert(rtsp_send_until(fd[0], bytes + 2, sizeof(bytes) - 2, deadline,
                         owner) == -1);
  assert(errno == ETIMEDOUT);
  int64_t end = esp_timer_get_time();
  assert(end >= deadline && end < deadline + 500000);
  assert(send(fd[0], bytes, 1, MSG_DONTWAIT) < 0);
  assert(stalled == 1 && cleared == 1);
  printf("Unresponsive %s shut down after %lld ms\n",
         owner ? "sender" : "probe", (long long)((end - start) / 1000));
  close(fd[0]);
  close(fd[1]);
}

int main(void) {
  alarm(10);
  signal(SIGPIPE, SIG_IGN);
  for (size_t i = 0; i < sizeof(bytes); ++i)
    bytes[i] = (uint8_t)i;
  assert(rtsp_send_short_limit());
  stalled_reader(true);
  stalled_reader(false);
  rtsp_send_set_short_limit(false);
  assert(rtsp_send_deadline() - esp_timer_get_time() > 11900000);
  rtsp_send_set_short_limit(true);

  int fd[2];
  open_pair(fd);
  pthread_t reader;
  assert(!pthread_create(&reader, NULL, slow_reader, &fd[1]));
  assert(!rtsp_send_until(fd[0], bytes, sizeof(bytes), rtsp_send_deadline(),
                          true));
  assert(!pthread_join(reader, NULL));
  assert(stalled >= 2 && cleared == stalled);
  close(fd[0]);
  close(fd[1]);
  puts("RTSP partial writes and recovery passed");
  return 0;
}
