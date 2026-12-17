// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_buffered_read.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
  // The S3 runs at 100 Hz. The opt-in delay is one tick at any tick rate.
  assert(audio_buffered_accept_ticks(EAGAIN, false, 10) == 10);
  assert(audio_buffered_accept_ticks(EWOULDBLOCK, false, 10) == 10);
  assert(audio_buffered_accept_ticks(EAGAIN, true, 10) == 1);
  assert(audio_buffered_accept_ticks(EWOULDBLOCK, true, 10) == 1);
  assert(audio_buffered_accept_ticks(EAGAIN, true, 100) == 1);
  assert(audio_buffered_accept_ticks(ECONNABORTED, true, 10) == 10);
  assert(audio_buffered_accept_ticks(EBADF, true, 100) == 100);
  assert(audio_buffered_accept_ticks(EBADF, false, 100) == 100);

  assert(audio_buffered_retry(EAGAIN, true, true));
  assert(audio_buffered_retry(EWOULDBLOCK, true, true));
  assert(!audio_buffered_retry(EAGAIN, true, false));
  assert(audio_buffered_retry(EAGAIN, false, false));
  assert(audio_buffered_retry(EAGAIN, false, true));
  assert(!audio_buffered_retry(ECONNRESET, true, true));
  assert(!audio_buffered_retry(EBADF, false, true));
  puts("Buffered read tests passed");
  return 0;
}
