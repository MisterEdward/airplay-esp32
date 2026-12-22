// SPDX-License-Identifier: GPL-3.0-or-later
#include "apap_time.h"
#include "bplist_stream_reply.h"
#include "mdc_apap.h"
#include "mdc_codec.h"
#include "plist.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void) {
  uint32_t sample;
  assert(!apap_sample(1, 0, 44100, &sample));
  assert(!apap_sample(1, -1, 44100, &sample));
  assert(!apap_sample(1, INT64_MAX, 48000, &sample));
  assert(apap_sample(-1, 44100, 44100, &sample) && sample == UINT32_MAX);
  assert(apap_sample(INT64_MIN, 1, 44100, &sample) && sample == 0);
  for (int sr = 44100; sr <= 48000; sr += 3900) {
    for (int64_t n = 4294963200LL; n < 4295987200LL; n += 1024) {
      int64_t ns = (n * 1000000000LL + sr / 2) / sr;
      assert(apap_sample(ns, 1000000000, sr, &sample) && sample == (uint32_t)n);
    }
  }

  uint8_t buf[512], reply[512];
  const char *keys[] = {"rate",
                        "mediaTimeValue",
                        "mediaTimeScale",
                        "networkTimeSecs",
                        "networkTimeFrac",
                        "networkTimeTimelineID"};
  // Receiver log on 17 Dec. The start position is in nanoseconds.
  int64_t values[] = {1, 5132124269169LL, 1000000000, 123, INT64_MIN, -77};
  size_t len = bplist_build_int_dict(buf, sizeof(buf), keys, values, 3);
  assert(len > 0);
  uint32_t strt = MDC_FOURCC('s', 't', 'r', 't');
  uint32_t srat = MDC_FOURCC('s', 'r', 'a', 't');
  uint32_t anch = MDC_FOURCC('a', 'n', 'c', 'h');
  mdc_apap_t state = {.sample_rate = 48000};
  assert(mdc_apap_get_local_lead_ms() == 150); // default
  mdc_apap_set_local_lead_ms(120);             // the lead of the 17 Dec log
  assert(mdc_apap_command(&state, anch, NULL, 0, 0, 0, &sample) ==
         APAP_INVALID);
  assert(mdc_apap_command(&state, strt, buf, len, 0, 0, &sample) ==
         APAP_NEED_CLOCK);
  assert(mdc_apap_command(&state, srat, buf, len, 5, 7000000000ULL, &sample) ==
         APAP_INVALID);
  assert(!state.running);
  assert(mdc_apap_command(&state, strt, buf, len, 5, 7380000000ULL, &sample) ==
         APAP_PLAY);
  assert(state.running && state.network_ns == 7500000000ULL &&
         sample == 246341965);
  assert(mdc_apap_command(&state, anch, NULL, 0, 5, 8000000000ULL, &sample) ==
         APAP_QUERY);
  size_t n = mdc_apap_reply(&state, reply, sizeof(reply));
  assert(n && !mdc_apap_reply(&state, buf, n - 1));
  int64_t v;
  int64_t expected[] = {0, values[1], values[2], 7, INT64_MIN, 5};
  for (int i = 1; i <= 5; i++)
    assert(bplist_find_int(reply, n, keys[i], &v) && v == expected[i]);
  assert(bplist_find_int(reply, n, "networkTimeFlags", &v) && v == 0);
  assert(!bplist_find_int(reply, n, "rtpTime", &v));
  // The audio came 5 s late, then the sender left out 2 s of it. A pause
  // 1 s after that is 1 s into the audio, and later news changes nothing.
  mdc_apap_t late = state;
  mdc_apap_shift(&late, 5000000000LL);
  mdc_apap_shift(&late, 5000000000LL);
  assert(late.network_ns == 12500000000ULL);
  mdc_apap_shift(&late, 3000000000LL);
  assert(late.network_ns == 10500000000ULL);
  values[0] = 0;
  len = bplist_build_int_dict(buf, sizeof(buf), keys, values, 1);
  assert(mdc_apap_command(&late, strt, buf, len, 5, 11500000000ULL, &sample) ==
         APAP_PAUSE);
  assert(late.value == values[1] + 1000000000LL);
  mdc_apap_shift(&late, 9000000000LL);
  assert(late.network_ns == 11500000000ULL);
  assert(mdc_apap_command(&state, strt, buf, len, 5, 8500000000ULL, &sample) ==
         APAP_PAUSE);
  assert(!state.running && state.value == values[1] + 1000000000LL);
  assert(mdc_apap_command(&state, strt, buf, len, 5, 9500000000ULL, &sample) ==
         APAP_PAUSE);
  assert(state.value == values[1] + 1000000000LL);
  values[0] = 1;
  values[1] = 0;
  len = bplist_build_int_dict(buf, sizeof(buf), keys, values, 6);
  assert(mdc_apap_command(&state, srat, buf, len, 5, 9000000000ULL, &sample) ==
         APAP_PLAY);
  assert(sample == 0 && state.clock_id == (uint64_t)-77 &&
         state.network_ns == 123500000000ULL);
  values[2] = 0;
  len = bplist_build_int_dict(buf, sizeof(buf), keys, values, 6);
  assert(mdc_apap_command(&state, strt, buf, len, 7, 1111, &sample) ==
         APAP_INVALID);
  assert(state.clock_id == (uint64_t)-77);
  puts("APAP media time, local and sender anchors passed");
}
