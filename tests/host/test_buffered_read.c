// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_buffered_read.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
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
