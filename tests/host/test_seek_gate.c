// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio_seek_gate.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
  audio_seek_gate_t gate = {0};
  assert(audio_seek_packet(&gate, 0) == SEEK_PASS);

  // Dec 14: two immediate flushes while the same TCP backlog is unread.
  // An RTP break at 2753278810 belongs to the intermediate position.
  // The second flush supersedes it, even with the high flag bit set.
  audio_seek_arm(&gate, true, 2217208);
  audio_seek_reset(&gate);
  assert(audio_seek_packet(&gate, 2217208) == SEEK_RETRY);
  audio_seek_arm(&gate, true, 2217753);
  for (uint32_t seq = 2217208 - 184; seq < 2217753; ++seq)
    assert(audio_seek_packet(&gate, seq | 0x800000U) == SEEK_OLD);
  assert(audio_seek_packet(&gate, 2217753) == SEEK_FIRST);
  assert(audio_seek_held(&gate));
  for (uint32_t i = 1; i < 355; ++i)
    assert(audio_seek_packet(&gate, 2217753 + i) == SEEK_PASS);
  audio_seek_release(&gate);
  assert(!audio_seek_held(&gate));

  assert(audio_seek_ordered(&gate));

  // An anchor can beat the backlog. A missing first packet is harmless.
  audio_seek_arm(&gate, true, 0x800001U);
  audio_seek_release(&gate);
  assert(!audio_seek_held(&gate));
  assert(audio_seek_packet(&gate, 0x7FFFFFU) == SEEK_OLD);
  assert(audio_seek_packet(&gate, 0) == SEEK_OLD);
  assert(audio_seek_packet(&gate, 2) == SEEK_FIRST);
  assert(!audio_seek_held(&gate));

  // A second flush can also replace a boundary the reader already met.
  audio_seek_arm(&gate, true, 500);
  assert(audio_seek_packet(&gate, 500) == SEEK_FIRST);
  audio_seek_reset(&gate);
  assert(audio_seek_held(&gate));
  audio_seek_arm(&gate, true, 550);
  assert(audio_seek_packet(&gate, 501) == SEEK_OLD);
  assert(audio_seek_packet(&gate, 550) == SEEK_FIRST);
  assert(audio_seek_held(&gate));

  audio_seek_arm(&gate, true, 0);
  assert(audio_seek_packet(&gate, 0xFFFFFFU) == SEEK_OLD);
  assert(audio_seek_packet(&gate, 0x800000U) == SEEK_FIRST);
  audio_seek_arm(&gate, true, 20000);
  assert(audio_seek_packet(&gate, 20000 - 16383) == SEEK_OLD);
  assert(audio_seek_packet(&gate, 20000 - 16384) == SEEK_RENUMBERED);
  assert(audio_seek_packet(&gate, 7) == SEEK_PASS);
  audio_seek_arm(&gate, true, 1000);
  audio_seek_arm(&gate, false, 0); // teardown, new stream or plain FLUSH
  assert(!audio_seek_ordered(&gate));
  assert(audio_seek_packet(&gate, 2) == SEEK_PASS);
  assert(!audio_seek_held(&gate));
  puts("Buffered flush sequence tests passed");
}
