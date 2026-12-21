# AirPlay fork comparison, 2026-12-21

We followed leads from the [fork survey](FABLE-LYRICS.md#fork-survey)
and upstream history. This compares code and published measurements.
Only Fable ran on Bedroom Speakers. The 343 branches in the inventory
include shared histories and branches unrelated to playback.

## Seek

[Upstream PR 180](https://github.com/rbouteiller/airplay-esp32/pull/180)
[reports](https://github.com/rbouteiller/airplay-esp32/commit/119f1e42277b197aa3a7a928fd3c661c3911793f)
150–300 ms **after the anchor**. It preserves new audio received before
the anchor and drops contiguous old audio until the RTP sequence breaks.
The same report describes a 2–3 second wait for the anchor in its test.

[Fable's iPhone runs](FABLE-GUIDE.md#iphone-seek-measurements-2026-12-20)
on 8c6423f measured from the **last immediate flush to first nonzero PCM**.
At 512 KiB the two medians were 690 and 514 ms. At 256 KiB the median
was 720 ms. From the start command to PCM, medians on resumes without
whole-frame skips were 215.5–218 ms. The latter is a subset with a
different start event. These numbers cannot rank gesture-to-sound delay.

Fable uses the [latest 23-bit boundary](../main/audio/audio_receiver.c#L1142)
when available and falls back to the RTP break. Multiple breaks in a single
backlog motivated this approach. The [cnadler86 fix/seek change](https://github.com/cnadler86/airplay-esp32/commit/fedb5f61dbe3ecba0ad595b581c3b220c7e39163)
reduces the startup threshold to one frame but risks discarding useful
pre-anchor packets. No comparable end-to-end timing was found.

**Priority for Fable.** On the two slowest resumes new packets arrived
1.16 and 1.88 seconds after the flush. Separate time waiting for those
packets from decoder and output time. Log flush receipt and response,
last old packet, first new packet, anchor and first PCM on the same clock.
Compare long seeks, short seeks and repeated scrubbing separately.

## Connectivity

[shynan](https://github.com/shynan/airplay-esp32/commit/ffbe29cdc9d33d24f2dd55c2ac015c21949d965a)
rebuilds mDNS when returning from Bluetooth to Wi-Fi. This S3 has no
A2DP handover. Its Espressif mDNS component uses the predefined STA
interface and handles Wi-Fi disconnect and IP acquisition events.
Measure fresh discovery of both AirPlay and RAOP after a real outage,
then connection time and first audio. A full rebuild would have to
preserve Fable's dynamic HomeKit advertisements.

## Stability

- [Upstream's RTSP restart guard](https://github.com/rbouteiller/airplay-esp32/commit/377b3549ff821fa8043338b20dada3de616f60ab)
  waits for client tasks to finish before reusing their slots. [Fable](../main/rtsp/rtsp_server.c#L785)
  waits 500 ms after signaling clients and checks only the server task
  before restarting. A live restart with slow clients is worth testing.
  The Bluetooth handover path is disabled here and successful OTA reboots.
  A failed OTA currently returns an error with RTSP stopped. If adding
  recovery there, drain all client slots before restarting the listener.
- [KabuSync](https://github.com/zxf5843029/airplay-esp32/commit/f094a65ced50024721cec572bb262462d29b0514)
  reports a four-hour three-device rotation with zero underruns and
  stable heap usage. It also documents transient short writes. Reuse
  its test method on Fable by alternating senders, counting successful
  reconnections, dropouts, heap low-water marks and task counts. Its
  group protocol and topology differ from a single S3 receiving AirPlay.
- [hsand's drift servo](https://github.com/hsand/airplay-esp32/commit/5c2fa47aa49f2447eb5f80a51edb2383e079c5c2)
  adds single-sample correction to an older playback path. Fable's
  scheduler already corrects drift. A comparison needs the same clock
  source, playback duration, offset readings and audible glitch counts.
