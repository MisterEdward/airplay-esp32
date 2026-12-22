// SPDX-License-Identifier: GPL-3.0-or-later
#include "mdc_apap.h"
#include "apap_time.h"
#include "bplist_stream_reply.h"
#include "mdc_codec.h"
#include "plist.h"

#define NS_PER_SEC 1000000000ULL
// Allow the first AAC burst and the existing output pipeline to fill.
// Only strt uses this lead. A sender's srat is never moved.
// Below ~150 ms the first audio after strt was sometimes cut (19-65 ms at
// 120 ms, measured 2026-12-18); 150 ms cut at most 7.6 ms.
#define LOCAL_LEAD_DEFAULT_MS 150U
static volatile uint32_t s_local_lead_ms = LOCAL_LEAD_DEFAULT_MS;

void mdc_apap_set_local_lead_ms(uint32_t ms) {
  if (ms >= 20 && ms <= 1000) {
    s_local_lead_ms = ms;
  }
}

uint32_t mdc_apap_get_local_lead_ms(void) {
  return s_local_lead_ms;
}

static bool get_rate(const uint8_t *p, size_t n, bool *play) {
  int64_t integer;
  double real;
  if (bplist_find_int(p, n, "rate", &integer)) {
    if (integer != 0 && integer != 1)
      return false;
    *play = integer != 0;
  } else if (bplist_find_real(p, n, "rate", &real) &&
             (real == 0 || real == 1)) {
    *play = real == 1;
  } else
    return false;
  return true;
}

void mdc_apap_shift(mdc_apap_t *s, int64_t shift_ns) {
  if (!s->running)
    return;
  s->network_ns += (uint64_t)(shift_ns - s->shift_ns);
  s->shift_ns = shift_ns;
}

apap_action_t mdc_apap_command(mdc_apap_t *s, uint32_t cmd, const uint8_t *p,
                               size_t n, uint64_t clock_id, uint64_t now,
                               uint32_t *sample) {
  if (cmd == MDC_FOURCC('a', 'n', 'c', 'h'))
    return s->scale ? APAP_QUERY : APAP_INVALID;
  bool local = cmd == MDC_FOURCC('s', 't', 'r', 't');
  if (!local && cmd != MDC_FOURCC('s', 'r', 'a', 't'))
    return APAP_NO_CHANGE;
  bool play;
  if (!p || !get_rate(p, n, &play))
    return APAP_INVALID;
  if (!play) {
    // Freeze at the media position implied by our last anchor, without
    // using the TCP high-water mark (often many seconds ahead).
    if (s->running && clock_id == s->clock_id && now >= s->network_ns) {
      uint64_t dt = now - s->network_ns;
      uint64_t frames = (dt / NS_PER_SEC) * s->scale +
                        (dt % NS_PER_SEC) * s->scale / NS_PER_SEC;
      if (dt / NS_PER_SEC <= INT32_MAX && frames <= INT64_MAX &&
          s->value <= INT64_MAX - (int64_t)frames) {
        s->value += (int64_t)frames;
        s->network_ns = now;
      }
    }
    s->running = false;
    return APAP_PAUSE;
  }
  int64_t v, scale;
  if (!bplist_find_int(p, n, "mediaTimeValue", &v) ||
      !bplist_find_int(p, n, "mediaTimeScale", &scale) ||
      !apap_sample(v, scale, s->sample_rate, sample))
    return APAP_INVALID;
  uint64_t ns;
  if (local) {
    const uint64_t lead_ns = (uint64_t)s_local_lead_ms * 1000000ULL;
    if (!now || !clock_id)
      return APAP_NEED_CLOCK;
    if (now > INT64_MAX - lead_ns)
      return APAP_INVALID;
    ns = now + lead_ns;
  } else {
    int64_t sec, frac, id;
    if (!bplist_find_int(p, n, "networkTimeSecs", &sec) ||
        !bplist_find_int(p, n, "networkTimeFrac", &frac) ||
        !bplist_find_int(p, n, "networkTimeTimelineID", &id) || !id ||
        sec < 0 || sec > UINT32_MAX)
      return APAP_INVALID;
    clock_id = (uint64_t)id;
    ns = (uint64_t)sec * NS_PER_SEC +
         ((((uint64_t)frac >> 32) * NS_PER_SEC) >> 32);
  }
  s->value = v;
  s->scale = (uint32_t)scale;
  s->clock_id = clock_id;
  s->network_ns = ns;
  s->shift_ns = 0;
  s->running = true;
  return APAP_PLAY;
}

size_t mdc_apap_reply(const mdc_apap_t *s, uint8_t *out, size_t cap) {
  if (!s->scale || !s->clock_id)
    return 0;
  // Convert the nanosecond remainder to a binary fraction in two halves.
  const uint64_t num = (s->network_ns % NS_PER_SEC) << 32;
  const uint64_t frac =
      ((num / NS_PER_SEC) << 32) | (((num % NS_PER_SEC) << 32) / NS_PER_SEC);
  const char *keys[] = {"mediaTimeValue",        "mediaTimeScale",
                        "networkTimeSecs",       "networkTimeFrac",
                        "networkTimeTimelineID", "networkTimeFlags"};
  const int64_t vals[] = {s->value,
                          s->scale,
                          (int64_t)(s->network_ns / NS_PER_SEC),
                          (int64_t)frac,
                          (int64_t)s->clock_id,
                          0};
  return bplist_build_int_dict(out, cap, keys, vals, 6);
}
