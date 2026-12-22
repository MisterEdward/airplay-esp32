# Fable — working guide for future sessions

Read this before touching the audio path.  It records what this firmware
does, why the seek fix of 2026-09-23 works, how to measure instead of guess,
and what is still broken.  `docs/FABLE.md` covers the feature set (USB
speaker, PC wake, diagnostics pages); this file covers the AirPlay 2
buffered path and the way of working that finally fixed it.

Reply to Edward in Romanian.  He tests with his ears and his iPhone; you
read the journal.

---

## 1. Where things stand

**Update 2026-12-13: the receive engine changed.**  `main` is `5a191d2`, the
port of upstream v0.3.0's engine v2 (`audio_engine_v2`, `audio_scheduler`,
`audio_timeline`, `audio_decode_worker`, `rtp_resend`; see that commit's
message), and the board has run it since 2026-11-16: `/api/status` `timing`
has the scheduler's fields (`state`, `drift_ppm`, `conceal_events`) and the
journal tag is `audio_v2`.  Edward moved to it because the old engine was
unstable for him.  The render task (fades, EQ, USB source, arbiter), RTSP,
pairing and status are still this fork's.

Most of §3, §4, §5 and §7 describes the **old** engine, kept as tag
`archive/engine-v1` (`e72d5e7`, the last `main` before the port).  Read
them for what the senders do and why; check every mechanism against v2
before relying on it.  What engine v2 does not have, to re-check one by one:

- A1 restores measurements on the diagnostics branch, see §5 for the
  v2 schema. The original November image lacks these events and the stall
  endpoint. Check for `timing.dropout_count` before a new run.
- A data socket that goes quiet while playing: the old engine waited
  forever, because closing it was measured to kill the session for good
  (the sender does not reopen); the November v2 closed it after 30 s. B7 keeps it open.
- Post-seek burst: the old engine sized its pool at 900 slots (~21 s) after
  two seek deadlocks; v2 has a 2048-packet decode queue and a 200 ms
  enqueue timeout.  Not tested against that burst.
- The no-anchor fallback, quick start, the stuck and implausible anchor
  guards, the "PTP not locked, local timeline latched" path.
- `005fba3` (accept within a tick) and `f2dceb6` (keep the packet pool)
  lived in the old buffered stream: v2 polls `accept()` every 100 ms again.
- Three fixes made on the old engine after `e72d5e7`, never on `main`, kept
  as tag `archive/engine-v1-fixes` (`f38ad25`): the empty packet that opens
  a position no longer reaches the AAC decoder; no sound while paused from
  the no-anchor fallback; the old track's last packet cut at the track
  boundary (not flashed).  Their commit messages hold the measurements.
- `0ac2b57` (warm PTP re-lock) is still only in
  `archive/perf-session-start-rtsp-path`.

Licence: since 2026-12-13 this repository is GPL-3.0-or-later with
`LICENSE-EXCEPTION` for Espressif's binaries, as upstream since 2026-09-20
(`1946cb1`); the engine v2 files carry SPDX headers saying so.

**Update 2026-09-28: everything below is on `main` (4fbd9f8) and on the
board.**  Stress-test report: https://claude.ai/artifact/RTLNSYFthtMgFKNcWSFdwe.

| Commit | What changed | Verified |
|---|---|---|
| 36eaced | No click on play after a plain pause: resampler history reset when the pause fade ends, silence forced while the envelope is shut | mic: HF peak at play 27-38 dB -> 2-6 dB, 0/8 pops; Edward on the iPhone |
| 81d7d12 | PTP accepts a grandmaster relayed by the source it tracks (§7) | group runs Mac+TV: `relayed by tracked source … keeping it`, every anchor `domain=ptp` |
| 4835c3c | Transient pair-setup ~0.15 s instead of ~1.6 s (SRP: 256-bit private exponent, Barrett reduction on the MPI unit, precomputed M1 key pool) | host KAT tests; iPhone pairing M1 71 us, M3 141 ms; click->first sample 3.61 -> 1.73 s (TCL TV: 2.23 s) |
| 32c6402 | WiFi: clean deauth before every restart; watchdog (no IP 180 s -> restart, again -> deep sleep 1 s) | rejoined alone after every later OTA |
| 5274cf2 | PTP multicast re-join after 5 s of silence in a session (`ptp.rejoins`) | after a 2.4 GHz collapse PTP came back without reboot |
| db2f0ac, 34da543, 0838870, 227943e, 4fbd9f8 | USB capture of what the DAC plays + DAC mute (debug; env `esp32s3-capture` only) | 4 h soak recorded on the wire |
| 73ab243 | Stress harness, capture recorder, report generator (`scripts/fable/stress/`) | used for all numbers here |

Measured: 4 h soak on the wire (Mac Music, a seek a minute, a storm every
15 min): 0 resets, 0 gaps, 0 underruns, every anchor PTP, |err| p50 126 us,
seek median 0.68 s, internal heap stable (~95-107 KB free while streaming,
largest block ~31 KB).  Still open: see §7 "Fade cut at seek" and "Short
dropouts with the iPhone".

Board on 2026-09-28: on a plain 5 V USB charger (not the PS5), running the
capture build of 4fbd9f8 with capture and mute off.  Before it goes back
behind the PS5, OTA the normal build (`pio run -e esp32s3`).  Ping on the
charger: 0 % loss, but a regular 75-90 ms spike every 15 s while an iPhone
session is active (4-9 ms between spikes); not investigated.

Earlier findings that still hold:
- The "phantom session" (Music shows playing, no sound) is Music.app's own
  idle-timeout disconnect (§7).  Not firmware.
- The 2.4 GHz link collapses at times when the board is powered from the PS5
  (ping ~85 ms, 20 % loss, RSSI unchanged); on the Mac's or a charger's power
  it stays fine.

`main` is the only branch.  It is `55cfa44` (the build whose multiroom sync
Edward confirmed as instant) plus the fixes below.  Everything older is kept
as tags, not branches:

| Tag | What it was |
|---|---|
| `archive/main-0.1.20` | upstream 0.1.20, the old `main` of this fork |
| `archive/fable-5.1` | the first Fable line; its later commits broke sync (see §8) |
| `archive/baseline-55cfa44` | 55cfa44 + the 2026-09-07 attempts, up to `b198d85` |
| `archive/codex-*`, `archive/feat-dual-airplay-v1-v2` | older experiments |

Measured on the iPhone 12 mini with Apple Music, Bedroom Speakers + the
MacBook as a multiroom group, after the fix:

- seek: sound 0.41-0.91 s after FLUSHBUFFERED, 0 frames lost (resumes at
  the chosen verse), first sample 6-38 µs from the anchor schedule;
- pause/resume: ring kept, sound when the sender schedules it (~0.6 s);
- whole session: `gaps=0 under=0`, no slow RTSP handler.

Definition of done, in Edward's words: sync as impressive as 55cfa44, seek
under a second, resume at the verse, no silent "playing" dead time, no
pops — "behave like an Apple product".

### Handover — start the next session here (as of 2026-12-13)

1. **The board runs `main`** (`5a191d2`, engine v2, flashed 2026-11-16).
   `main` is the only branch.  Unmerged work lives in tags: the old engine
   (`archive/engine-v1`) and its last fixes (`archive/engine-v1-fixes`),
   `archive/perf-session-start-rtsp-path`, `archive/diag-bass-meter`,
   `archive/ci-fix`, `archive/proto-fast-pairing`.
2. **Next work, in order**: (a) make engine v2 measurable again (the lines
   and tools listed above), then take a baseline of seek, session start
   and multiroom sync against the old engine's numbers in this section;
   (b) re-check the old engine's hardening on v2 (quiet socket, post-seek
   burst, no-anchor cases) and port what still applies, one change at a
   time; (c) the open problems: dropouts where the sender stops sending
   (2026-11-10 journal: `ptp_gap` jumps of seconds while the PCM ring
   drains), the fade cut at seek, the iPhone's short dropouts (§7).
   Anything that touches sync needs Edward's ear in a group with the Mac.
   Ideas beyond these, with the reason for each: `docs/ROADMAP.md`.
3. **Hardware plans discussed** (not started): Seeed XIAO ESP32-S3 Plus with
   an external antenna (same code, new pin map in a
   `config/sdkconfig.user.*`); longer term, wired Ethernet (W5500 on the S3
   is already supported) or 5 GHz.  The CPU was never the bottleneck: the
   decoder uses ~9 % of a core; the link was.  Options weighed:
   ESP32-C5 (5 GHz, but single core and no USB OTG, so no PC speaker),
   ESP32-P4 + C5/C6 companion (everything, most complex), ESP32-S31
   (dual RISC-V 320 MHz, Gigabit Ethernet MAC, USB HS, BT Classic back,
   but 2.4 GHz only; new silicon: needs a recent ESP-IDF and a
   `esp_audio_codec` AAC build for it — check both before buying).

---

## 2. The board

- ESP32-S3 + PCM5102A, "Bedroom Speakers", **192.168.68.104**.  `.103` is
  a smart-home device: never touch it.
- Build: `~/.platformio/penv/bin/pio run -e esp32s3`.  In a fresh worktree
  run `git submodule update --init --recursive` first (u8g2), and delete
  `sdkconfig.esp32s3` after changing any `sdkconfig.defaults*` file.
- OTA (the normal path):
  `curl -X POST --data-binary @.pio/build/esp32s3/firmware.bin http://192.168.68.104/api/ota/update`
  then poll `/api/status` until it answers.
- The bootloader on the board is currently **Sol's** (flashed by cable on
  2026-09-07), which has no rollback: `ota_state` shows `new`/`undefined`
  and a broken image will not roll back.  A full cable flash of this repo
  (`pio run -e esp32s3 -t upload` + `-t uploadfs`) restores Fable's
  bootloader and web pages; the SPIFFS pages on the board are also Sol's.
- Cable flashing: native USB port only; hold BOOT, tap RESET, release BOOT.
  If GPIO0 stays low it re-enters download mode on every reset: ask Edward
  to release BOOT and press RESET.  No serial console by design.
- Power: a sleeping PC's USB port browned it out (2026-09-07).  It now runs
  from the PS5's USB and boots reliably.  If anything behaves inexplicably,
  check `reset_reason` in `/api/system/info` first.
- RF: its 2.4 GHz link is weak where it sits (behind/under the TV stand with
  the PS5).  Ping to it measured 38 ms quiet and 0.1-2 s while a PS5 game
  ran, while other 2.4 GHz devices stayed at ~40 ms.  Check
  `ping 192.168.68.104` before trusting any timing measurement.  Edward
  plans to move to a Seeed ESP32-S3 (16 MB flash / 8 MB PSRAM) with an
  external antenna; its pin map will need a `config/sdkconfig.user.*`.

Logs: `curl http://192.168.68.104/api/logs/download` (the PSRAM journal,
1 MiB target, 192 KiB or 16 KiB fallback).  Per-tag level: `POST /api/logs/level {"tag":"audio_time","level":"debug"}`.
Never set `*` to debug.

---

## 3. How the AirPlay 2 buffered path works

```
sender ──TCP──▶ reader task (prio 5)          audio_stream_buffered.c
                  │ parse seq/rtp; drop old backlog at the socket
                  ▼
               900 compressed slots in PSRAM (~20 s)
                  ▼
               decoder task (prio 4, core 1)   hold until anchor, RTP gates,
                  │                             decrypt, AAC decode
                  ▼
               PCM ring (~7 s, "buffered=900")  audio_buffer.c
                  ▼
               timing engine                    audio_timing.c: anchor →
                  │                             exact silence/trim, servo
                  ▼
               render task (prio 9, core 1)     audio_output.c: envelope,
                                                resample 44.1→48 k, I2S
```

The RTSP side (`rtsp_handlers.c`) drives it:

- **SETUP** advertises `audioBufferSize`.  The sender keeps that many bytes
  of lead in flight.
- **SETRATEANCHORTIME** rate=1 carries the anchor: "rtp X plays at PTP time
  T" on timeline `networkTimeTimelineID`.  rate=0 is pause (fade out).
- **FLUSHBUFFERED immediate** (no `flushFrom*`): a seek or skip.  It always
  carries `flushUntilSeq`/`flushUntilTS`; the first packet of the new
  position has `seq == flushUntilSeq` (a 36-byte odd one), real audio
  starts at `until+1`.
- **FLUSHBUFFERED deferred** (`flushFrom*` + `flushUntil*`): "discard the
  packets in [fromSeq, untilSeq)".  Sent on pause (and alongside the
  immediate flush of a seek).  Measured on the iPhone: the range starts
  exactly at the end of the current track (from - playhead = the time left
  in it) and covers packets the phone **never sends** — it just skips those
  sequence numbers, and the next track arrives at `untilSeq` with
  `rtp == flushFromTS`, contiguous.  After a resume it may send one or two
  more tiny ranges with the same `from`.  Applied by sequence number (§4,
  fix 5).  All raw seq values from RTSP carry bit 23: mask with `0x7FFFFF`.

After an immediate flush: `audio_receiver_seek_flush_until()` bumps the slot
generation (queued packets become stale), resets timing, and arms
`discard_all_until_anchor` + `flush_until_seq`.  The reader drops packets
below `flushUntilSeq` and hands the rest to the decoder, which holds them
until the anchor arrives, then releases them through the RTP gates.  The
timing engine places the first sample exactly on the anchor's schedule
(`Acquired: err=…`).

---

## 4. The seek fix, and why it works

### What was wrong

For weeks the symptom was: after a seek the speaker stayed silent for
seconds (sometimes tens of seconds), then came back late or out of sync.
Holding post-seek packets "made the anchor late"; dropping them "fixed" it
but started ~0.5-1 s past the chosen point and popped.  That trade-off was
a symptom.  The cause, measured on 2026-09-23:

**We advertised `audioBufferSize` = 1 MiB (~32 s of AAC) but can hold only
~28 s.**  So the reader back-pressured forever, the TCP window stayed
closed, and the surplus waited in the *sender's* socket.  Polling the Mac's
`netstat -anp tcp` Send-Q towards the speaker's data port showed
129-131 KB queued for the whole session.  After every seek those ~4 s of
old audio had to cross our tiny TCP window (5760 bytes) before a single
packet of the new position could arrive.  With the Mac as sender: 135-183
old packets first, the first new one 1.5-2.1 s after the flush, sound at
2.5 s, 1.5 s of the new position skipped to stay in sync.

On the phone this was most likely worse, because the phone writes its
post-flush burst before it sends SETRATEANCHORTIME, so the anchor itself
waits for the drain.  That fits the old "anchor 10-12 s late,
lead=-12001 ms" captures (not re-measured at 1 MiB on the phone, but gone
on the phone with the fix).  None of the earlier suspects held up: the hold
queue's rate or size, the recycle delay, a deaf sender, the RTP gate.

### The fixes

1. **`fix(airplay): seek resumes at the chosen point in under a second`**
   - `audioBufferSize` 512 KiB (~16 s, fits): the sender's Send-Q stays 0.
   - Immediate flush passes `flushUntilSeq` down; the reader drops only
     packets below it (old backlog), at the socket, and **holds** the new
     position until the anchor (seek hold mode 1, the default).  Resume is
     at the exact chosen sample and the sender's lead is kept, so the ring
     refills to 900 in ~4 s with no sawtooth and no 23 ms holes.
   - The decoder's hold loop used `vTaskDelay(pdMS_TO_TICKS(2))`, which is
     0 ticks at 100 Hz: a busy spin at priority 6.  Now ≥ 1 tick.
   - Diagnostics: the seek trace log lines and `/api/debug/seek_mode`.
2. **`perf(net): 24 KiB TCP window; decoder yields to RTSP while refilling`**
   - `CONFIG_LWIP_TCP_WND_DEFAULT=24576`, `TCP_RECVMBOX_SIZE=24`,
     `ESP_WIFI_DYNAMIC_RX_BUFFER_NUM=48` (S3 defaults only).  Throughput is
     window / RTT; at 0.5-0.9 s RTT the old window gave 12-21 KB/s, less
     than the music needs (~32 KB/s).  A second seek within the post-seek
     burst used to find 160-190 old packets; now none.
   - The faster pipe made the decoder decode ~900 packets back to back at
     priority 6, starving the RTSP task (a SETRATEANCHORTIME handler stalled
     1.35 s mid-log line).  Decoder now at priority 4: it needs ~9 % of a
     core and the ring holds 7 s.
3. **`fix(airplay): resume after a long pause no longer throws the buffer away`**
   - Pause ends on the render task's fade path, `audio_receiver_pause()`,
     which never took the pause snapshot.  On resume, "Path B" estimated
     the pause position from the wall clock *including the pause*, so any
     pause > 5 s looked like a seek and flushed 7 s of audio the sender
     never resends: 7.6 s of silence.  Now routed through
     `audio_receiver_set_playing(false)`.

4. **`fix(buffered): the flushUntilSeq gate never outlives its flush`**
   - Fix 1's gate stayed armed when a session ended right after a seek; the
     next session's packets all compared "below" it and were dropped: a
     reconnect played nothing.  Cleared on every flush and stream start;
     anything more than 16384 below `until` disarms it.
5. **`fix(airplay): deferred FLUSHBUFFERED drops its sequence range, nothing else`**
   - The timing engine used to empty the whole ring when a frame reached
     `flushUntilTS`: ~7 s of silence plus a click at the start of the next
     song after a pause near a track's end.  Now up to four ranges, dropped
     by sequence number in the reader (and the decoder for queued ones), as
     shairport-sync does; an immediate flush cancels them.  Verified on the
     iPhone: pause 44 s before the end, three ranges, `dropped 0 packets`,
     clean transition.
6. **`fix(ptp): follow a master timescale step instead of rejecting it forever`**
   - **While paused, the iPhone's PTP timescale does not advance normally:
     it jumps back in steps of ~2-6 s every ~10-12 s** (16 steps in a
     4.5-minute pause).  The 50 ms outlier gate rejected every sample after
     the first jump and kept the old offset, so after resume every anchor
     looked 11.4 s in the past: ~14 s dropped as late, stuttering, while the
     Mac followed.  A run of ≥ 12 samples over ≥ 1.5 s, ≥ 1 s away and
     agreeing within 30 ms, is now followed.  Host test in
     `tests/host/test_ptp.c`; `ptp.steps` in `/api/status`.  Verified: after
     a 4.5-minute pause the resume anchor had `lead=-17 ms`, `err=+0 us`.

The timing engine's alignment, envelope, servo and anchor judging are
unchanged.  That is deliberate: those are what make 55cfa44's sync instant.

---

## 5. How to measure (do this, not theories)

**Before a run**, check `arp -n 192.168.68.104` against
`a4:cb:8f:f8:2f:14`. Run `scripts/fable/board.sh` before any write.
Wait at least ten minutes after boot and check `ping -c 20 192.168.68.104`.
Keep the journal immediately after each test. The next OTA clears it.

**Mac Music** can select a multiroom group and seek without a microphone.
The scripts use the first track of “Replay All Time” and leave volume alone.

```bash
export MAC_OUTPUT="Edward’s MacBook Pro"
scripts/fable/seektest.sh mytag          # 4 seeks, 11 s apart
scripts/fable/seektest.sh myrapid rapid  # pairs 3 s apart
python3 scripts/fable/seeksummary.py /tmp/fable-tests/mytag.log
/usr/bin/python3 scripts/fable/sstart.py mystart 6
scripts/fable/stalltest.sh mystall 3000 15000
```

`seektest.sh` saves the full journal and a slice for this run, plus the
Mac's Send-Q (`sendq-mytag.txt`). A sustained backlog before a flush can
delay the first packet of the new position. In v2, `/api/debug/seek_mode`
accepts `kb` for the next SETUP and the following volatile switches.

- `holdover=1` (default) keeps an already playing buffered
  stream on its last locked PTP offset during an announced grandmaster
  change. It requires a known timeline and an accepted sample at most
  375 ms old. The projection expires 1250 ms after that sample. No new
  start uses it. At full lock the `handover:` line reports projected and
  muted source frames, and the cursor error **before** correction. A hold
  or an absolute error above 100 µs requests normal re-acquisition. Include
  the recovery block in the total silence. A hold is outside the scheduler,
  so `dropout_ms` alone misses that part. Toggle before the group change.
  `holdover=0` goes back to silence until the new lock (~0.8 s).
  It also carries a playing stream for up to 30 s when Sync stops.
- `blend=1` (default) replaces that re-acquisition, for errors from 100 µs
  to 25 ms on a clean locked handover, with a 256-frame (5.8 ms at
  44.1 kHz) crossfade from the old cursor to the new position: no silent
  render. The `handover:` line then says `action=blend` with the residual
  error. Seeks, pauses, flushes, new anchors or missing PCM during it fall
  back to the exact re-acquisition. `blend=0` restores the 8 ms silent
  re-acquisition.
- `fast=1` (default) lets an armed buffered start play
  before the PTP lock: on holdover when the anchor is in the grandmaster
  just left, or on a provisional offset of the new one once 3 accepted
  samples agree within 10 ms. The first full lock then runs the handover
  decision (continue, `blend` crossfade or re-acquisition). Aimed at group
  starts, where the MacBook becomes grandmaster at the start and Fable
  waited for a fresh lock (measured 160-665 ms behind the MacBook; with
  fast=1, 2-7 ms in 5 of 6 starts and 82 ms on very noisy samples).
  `fast=0` waits for the full lock again.
- `apap=5` (default) advertises the receiver-chosen anchor profile: bits
  59/60, extended bits 68 and 72 (`fex` in TXT and `featuresEx` in /info)
  and source version 450.1.  Senders then open a Media Data Control
  channel and send APAP media.  A solo buffered start or seek uses `strt`:
  Fable picks the anchor `lead` ms ahead (default 150) instead of waiting
  for the sender's ~300 ms `srat` anchor.  Measured 2026-12-18 with Mac
  Music: starts ~175 ms and seeks ~140 ms faster, same sync.  Groups still
  use `srat`.  `apap=0` restores the stock profile (senders may cache the
  old one until they rediscover the speaker); 1-4 are the discovery steps.
- `lead=<ms>` (20-1000) and `preroll=<ms>` tune the `strt` start.  Below
  ~150 ms lead the first audio was sometimes cut.
- `late=1` (default) holds a `strt` start whose audio is over 250 ms overdue
  until the audio is in, instead of skipping what arrived late. The log says
  `late start: anchor=… moved by … ms`. `late=0` restores the old behaviour.
- `gapfade=1` (default) fades the audio out over 128 frames (~3 ms) before a
  missing block and back in after it. `gapfade=0` restores the hard cuts.
- `home=2` (default) makes Fable usable from Apple Home and Siri: a pairing
  identity (`pi`) derived from the MAC, the HomePod mini model, and answers
  to the Home app's `/pair-add`, `/pair-list`, `/pair-remove` and
  `/configure` (controllers saved to NVS on idle). Home lists the speaker under
  Add Accessory with `home=1` (model `Fable1,1`): use that to add it, then
  go back to 2 for the HomePod icon.  `home=0` is the old identity, hidden
  from Home.
- `pairauth=1` (default) lets only a verified, still paired admin change the
  Home pairings or access level once one exists. Set `verify=1` before removing
  the speaker or changing access in Home, otherwise Home may use a transient
  session and be refused. `pairauth=0` restores the old behaviour.
- MediaRemote relay (airplay-esp32 PR #252, protocol from Shairport Sync).
  Home matches the new uppercase `psi` case-sensitively (Shairport Sync
  55cd3832). If the tile stays stale during AirPlay, remove Bedroom
  Speakers from Home on the iPhone. Disconnect AirPlay, check the board
  with `scripts/fable/board.sh`, then use
  `http://192.168.68.104/api/debug/seek_mode?home=1`. If
  `/api/status` still reports old controllers, run
  `curl -X POST http://192.168.68.104/api/homekit/reset`.
  Only use this on a trusted LAN. The endpoint has no authentication.
  It requires the temporary profile, an empty non-browser POST and no
  AirPlay owner. It clears all Home controllers and restores access defaults.
  The device identity, Wi-Fi and audio settings stay intact. HTTP 202
  means the change is queued. Wait for `homekit.count=0` and
  `homekit.dirty=false` before pairing again via Add Accessory → More
  Options. Wait for at least one saved controller, then switch back to
  `home=2` and test with active AirPlay from a second device.
  In all modes the sender must offer `senderSupportsRelay` for flag 0x800,
  `isGroupLeader=0` and its group to appear. Otherwise `gid` falls back to
  the advertised `pi` and `gcgl=0`. Check with
  `dns-sd -L "Bedroom Speakers" _airplay._tcp local.`
  Set just `mrp_relay` to DEBUG before connecting Music. Watch `/ws/logs`
  for sender SETUP, `isRemoteControlOnly=true`, a session opening and both
  stream directions while testing Home and Control Center. Verify artwork
  separately on each device. The web card uses a different path.
- `prime=1` arms a one-shot experiment for the next encrypted PTP SETUP
  from a Mac advertising senderSupportsRelay. `prime=0` cancels before
  SETUP. Off at boot. This leaves the iPhone-as-source path unchanged.
  The event task waits until at least four seconds after RECORD and
  opens its own receiver stream, following Shairport Sync development
  321d017 (ap2_event_receiver.c and mrp/mrp_relay.c). It sends DEVICE_INFO,
  SET_CONNECTION_STATE and CLIENT_UPDATES_CONFIG. The subscription uses
  SETUP's osBuildVersion and sessionCorrelationUUID when present. Its
  responses are counted separately from the controller streams.
  On 8c6423f all three messages got 2xx but Music on this Mac logged
  a missing delegate or method for all three and sent no MRP reply.
  Check for a "Mac receiver reply" line separately from "accepted=1".
  The optional session did not enable iPhone Music controls or lyrics.
  Leave it off for everyday playback.
- `mrp=1` (default) enables the Mac fallback in addition to the native
  relay. When a Mac offers relay but leaves the initial MediaRemote
  greeting unanswered for 500 ms, Fable serves the current track from
  its web card and forwards playback commands to the Mac. Volume changes
  use the speaker's per-sender level. Only the current track is exposed.
  For tracks with a duration, Control Center can scrub. Fable converts
  MediaRemote command 45 and its position in seconds to event command 24
  for Music. Progress follows the sender's position reports and excludes
  time paused. To verify a drag, look for `mrp_relay: sid=… seek` at DEBUG,
  then `FLUSHBUFFERED`, `Progress` and `audio_v2: seek:` on the audio session.
  A successful command response alone cannot confirm the jump. Check
  `/api/dropouts` for gaps after the seek. A native reply takes priority
  before the fallback starts. Other senders always use the native relay.
  On the S3 HiFi build the controller tasks share one 320 px preview per
  artwork sequence for 512 px JPEGs over 48 KiB. Check the debug log for
  one `preview seq=` line and multiple `queue` replies with the same size
  across controllers. The cache validates against the current artwork
  even on hits. A clear or a sequence change during conversion invalidates
  the result. Unsupported formats and failed conversions use the original.
  The web card and native relay always keep the original.

  **Catalog experiment.** Only a DMAP `aeSI` tag supplies a store song ID.
  Do not reinterpret `mper` or the item's generated UUID as a catalog ID.
  To replay a verified Apple Music subscription item from a native trace,
  POST JSON to `/api/now-playing/catalog` with the current `artwork_seq`,
  `title`, `artist`, `album` from `/api/status` → `now_playing`, a positive
  numeric `store_id`, and the boolean `lyrics_available`. Use true only for
  a confirmed subscription track with lyrics. This optional LAN test
  endpoint is unauthenticated like the rest of the web API. It refuses
  stale artwork sequences, mismatched text and conflicting IDs. The hint
  is RAM-only and is cleared when title, artist or album changes or on
  disconnect. No background search, downloads or song-specific mappings.
  In the Mac fallback verify fields 24, 54, 55 and 104 on a metadata reply.
  On macOS 27.2.1 the MediaRemote encoder and decoder identify field 104
  as lyricsAdamID (int64). Using the song ID there is experimental. The
  older pyatv schema does not expose this field.
  An artwork-only completion must still have empty metadata. With
  `mrp_relay` at DEBUG look for `requested lyrics` on a type 32 request
  with field 6 set. The test only supplies metadata. It does not supply
  lyrics text or timed data. Neither the three-field test nor the
  four-field test enabled the native Lyrics button on this iPhone.
  A macOS MediaPlayer check reported hasLyrics=1. A separate local
  synthetic text in ContentItem field 7 did not survive MRContentItem
  conversion on this Mac. This does not establish an iOS restriction.
  Queue requests can also specify repeated contentItemIdentifiers
  (field 12). Send the current item once if selected. Return an empty
  completion when a request arrives after a skip for an old identifier.
  In DEBUG logs check by_id, match, lyrics_available and requested lyrics
  independently. A positive flag is not proof of an iOS UI result.

  The by-ID build also left Lyrics disabled. The iPhone requested the
  cover by ID and metadata by range. Full lyrics were accessible from
  the album. No request had includeLyrics. Do not infer this is a
  permanent platform restriction. Recheck on a known working remote
  session before adding fields or advertising queue editing support.

  **Music vs Control Center.** For a short test set both rtsp_handlers
  and mrp_relay to DEBUG. Keep one controller session open. Match each
  sid and request number for POST /command with local type 1 (transport)
  or 32 (queue). Exclude periodic /feedback and restore both to INFO
  afterwards. In the iPhone Music test all three /command POSTs were
  metadata lookups, even after pressing pause. Control Center sent
  commands 2 and 1 and both were reflected in set_playing. Command 58
  (PrepareForSetQueue) at launch is unsupported. Whether that affects
  controls or lyrics is unknown. A response to it must not falsely
  claim the Mac can accept a new playback queue.

  **Listening room lyrics.** Tap Lyrics below the progress bar on the
  speaker web page. Only while the panel is open and visible, the browser
  sends artist, title, album and duration to LRCLIB for each song. An
  alternate edition search uses artist and title and checks duration.
  Text and timestamps stay in the browser. Closing the panel cancels
  requests and stops extra polling. One result is reused in memory.
  Timed lines follow now_playing.playhead_s (seconds including fractional
  RTP position and elapsed playback, excluding pauses). The browser
  interpolates locally and checks status about once a second. Scroll to
  read ahead, tap Follow lyrics to return. Minus delays, plus advances in
  0.5 s steps. Tap the number to reset. With a remote-capable AirPlay 2
  sender, tap a timed line to seek to its timestamp minus the offset.
  The highlight follows the reported playhead. Plain lyrics have no timing.
  Listen and Lyrics share a speaker-level slider. Release to commit.
  The next volume command from the source can override this level.
  Both controls require airplay.web_controls and a matching session ID.
  POST JSON to /api/remote?cmd=volume with sid and integer value (0–100).
  For cmd=seek, value is seconds. Include title, artist and album from
  now_playing to reject late taps after a track change.
  Test acoustic alignment separately from UI clock and recording
  timestamp accuracy. Run tests/web/lyrics.cjs
  with Node and Playwright against synthetic data (FABLE_BROWSER=webkit
  for WebKit, Chromium by default). For updates,
  back up the installed page and use /api/fs/upload with the path
  /spiffs/www/index.html while idle. Compare the GET / response to
  data/www/index.html after upload. Firmware OTA alone leaves SPIFFS
  unchanged.

  Open `http://192.168.68.104/api/debug/seek_mode?mrp=0` to turn off
  local replies for this boot. Active local controllers disconnect,
  audio keeps playing. Use `mrp=1` to enable it for new controller
  streams. No Home changes or new pairing are needed for this switch.
- `mdclog=1` dumps every SETUP plist and MDC message.  Off by default: it
  fills the journal within a few sessions.
- `seq=1` (default) uses the **latest** immediate `flushUntilSeq`, modulo
  2^23. The reader drains older packets before decryption. The worker holds
  new AAC in the decode queue until the next anchor, then applies the RTP
  gates in decode order. An anchor cannot clear an unread boundary. A new
  stream or plain flush clears it. A backward jump of 16384 or more starts
  a new numbering space. Look for `Seek: seq=… rtp=… backlog=…`. With
  `seq=0` or no usable boundary the old first-RTP-break heuristic applies.
  Deferred flushes retain the measured iPhone behavior in §3.
- `guard=1` (default) checks queued PCM at the anchor and again at publication
  until the first matching block. It allows the entire decode queue and
  timeline plus 10 s of headroom. `guard=0` restores the one-sided trim.
- On I2S, `ramp=1` (boot default since the 17 Dec 2026 blind group test
  with the MacBook) uses 25 ms in and 6 ms out on AirPlay, the lengths
  measured on a MacBook AirPlay receiver. `ramp=0` restores 150 ms in and
  100 ms out. The next start, pause or
  reversal samples the switch. Play during a pause reverses from the current
  gain. The render task snapshots the cursor at the end of the pull that
  finishes the pause, so a short pause can complete before a seek flush.
  An immediate flush still tapers the held block with `fade_tail`. The
  first media after a flush or a history resume gets one selected fade-in.
  USB, live handovers in both directions, and volume slew are unchanged.
  Taking over idle USB at connect counts as an ordinary AirPlay start.
  For a blind group check keep `fade=1`, `cut=1`, `history=1`, EQ and volume
  fixed. Compare the final bass note and first syllable with the MacBook.
- On the I2S output, `fade=1` (default) holds the AirPlay fade at
  zero until the first media block with a nonzero sample after resampling
  and EQ, for at most 50 ms of silent media (2400 frames at 48 kHz). Longer
  silent passages spend the ramp starting exactly at that limit. Scheduled
  silence does not count. A cut, flush or completed pause clears the wait.
  `fade=0` starts on the first media block, including AAC priming zeros.
  Both modes render the same frames. An open envelope stays open across
  a mid-track RTP step. The seek trace detects PCM before output gain.
- On I2S, `cut=1` (boot default) checks for a flush again after the pull and
  EQ, tapers the last held media block into silence and clears non-media
  filter tails. `cut=0` restores the original outgoing transition. A short
  wait preserves the envelope position. Replay from history is media.
  Silence concealed inside a scheduled media block takes the ordinary path.
  Keep `fade`, `history`, volume and EQ fixed when comparing outgoing cuts.
  Listen for a click leaving a loud passage and for a dip on the next beat.
- `history=1` (boot default) saves up to 45,056 consumed stereo PCM frames
  for buffered AirPlay (1.022 s at 44.1 kHz) in a separate circular window.
  Only a same-epoch pause snapshot and a resume anchor inside that window
  can expose it. The scheduler still asks for the exact RTP, and all 192
  live AAC slots remain available.
  A flush, phase change, hole or disable invalidates the window. Receiver
  init reserves 176 KiB of PSRAM until reboot. On failure it logs a warning
  and starts with history off. An explicit enable retries the allocation
  and returns HTTP 500 on failure with all switches unchanged. `history=0`
  uses the live ring alone. No setting is saved.
  Switch during ordinary playback between trials, let at least two seconds
  play, then pause and resume. Allow the replay to finish before switching
  again. Compare anchor-to-acquire time, error, gaps and the verse by ear.
  Each buffered resume anchor logs one `history:` decision. In `/api/status`,
  `timing.history` counts `armed`, `miss_disabled`, `miss_epoch` (including
  invalid base), `miss_snapshot`, `miss_discontinuity` and `miss_window` in RAM.
  A discontinuity means a hole or skipped read shortened the available run
  since the previous resume. A full refill clears that indication. Check
  `last`, `past_frames`, `available_frames` and `served_frames` after playback
  resumes. Arming alone does not establish that any PCM was replayed. A
  deadline later than the anchor can consume less than the requested suffix.

For the pop test, set and verify the mode before each trial. First try
10 seeks to the same sustained bass passage with `fade=0`. Require at
least three pops, otherwise try a different passage. If none qualifies,
report an inconclusive test. Exclude pilots from the blind comparison.
Randomize 20 seeks per mode in the qualifying passage, then 10 skips per
mode. Keep assignments hidden until all individual responses are recorded.
Report all trials, counts and two-sided exact randomization probabilities
by action. Finish with a group sync check by ear with the Mac.

Change one switch at a time between tests. Confirm alignment by ear with an
iPhone sending to Bedroom Speakers and the Mac together.

**Raw pipe:** `curl -X POST --data-binary @1mb.bin http://192.168.68.104/api/speedtest/upload -w '%{speed_upload}'`.

**Stress harness and capture (2026-09-27):** `scripts/fable/stress/`
(README there).  Mic-based or, better, on the wire: the capture firmware makes
the board a USB input ("Bedroom Speakers Audio") carrying exactly what goes to
the DAC, and can mute the DAC (`GET /api/debug/capture?on=1&mute=1`, off at
boot).  Mac-side AirPlay logs: `/usr/bin/log stream --level debug` on
AirPlayXPCHelper (debug lines are not persisted, stream them live).
Plugging the board into the Mac once left it in ROM download mode
(303a:1001, `boot:0x0`): press RESET.

**Resets.** `/api/system/info` includes `info.boots` with total, abnormal,
since_abnormal, last_abnormal and by_reason. The previous boot's final
3 KiB of log data appear at the top of `/api/logs/download` after a soft
reset. Retained lines begin with `| ` so A1 skips their old timestamps.
The tally, tail and histories below live in RTC memory. Power loss clears
them. No NVS writes are involved.

- `info.boots.recent` lists the last eight boots, newest first. `reset`
  is the hardware or SDK reason. `initiator` identifies the previous
  firmware request (`web_restart`, `wifi_config`, `ota_update`,
  `ota_verify_timeout`, `wifi_watchdog`, `wifi_watchdog_sleep`). An
  unmarked or mismatched reset reports `unknown`, including the first
  update from firmware without this history. A marked reset includes
  `previous_uptime_s`. Watchdog entries include `down_s` and `attempts`.
- `info.boots.wifi_disconnects` holds the last 16 groups of station
  disconnects with the numeric ESP-IDF reason, boot number, first and last
  uptime in seconds, number of repeats including the first event, and
  last attempt in the outage. Consecutive identical reasons coalesce
  until the station gets an IP. Intentional shutdown is excluded.
  For a watchdog on boot N, inspect disconnects on boot N−1.

**Task CPU.** The first `GET /api/tasks` after boot sets the baseline
and returns null percentages. Sample again after a few seconds. Each
`cpu_percent` covers the interval since the last snapshot on this server,
including requests by other clients. One busy core is 100%. With idle
tasks included the S3 total is near 200%. The counters and
`cpu_interval_us` are in microseconds on the S3.

**Diagnostic windows (D10).** Check the boot journal line for allocated
bytes. `firmware.log_journal_kb` measures occupied space. On boot 103 the
old 192 KiB ring retained about 16 minutes of playback. The new cadence
keeps one-second reports for 30 s from acquisition, concealment or a step.
After that, a trim, a raw error of at least 1 ms or ten elapsed seconds
produces a line. Each printed rate still covers the latest one-second
sample. Consecutive lines can be irregular. Compare the cumulative counters
and actual timestamps. MRP starts at INFO and can still be enabled per tag.

In `timing`, setup_ms, ready_ms, data_ms (first TCP accept), anchor_ms and
startup_ms (first scheduled sample) measure from RTSP connect. The first
four report -1 if unavailable. The legacy startup_ms stays zero until
acquisition. Use ready_to_sample_ms for the delay from stream readiness to
the first sample (-1 until both are known). These fields restart on each
stream SETUP, including a reused connection. Seek and resume leave completed
milestones intact. The journal keeps one session summary per connection.
`output.external_empty` includes idle USB pulls. `output.source_starved`
counts empty AirPlay pulls. Neither is a DMA underrun count.

**Dropouts.** `/usr/bin/python3 scripts/fable/watch.py --also PHONE_IP` keeps the
journal, ping, status snapshots and a compact `timing.tsv` under
`$FABLE_RUNS/watch-*`. In `/api/status`, `timing.last_packet_age_ms` is
time since a complete audio packet, `timing.last_pcm_age_ms` is time since
a PCM publication and `ptp.last_sample_age_ms` is time since an offset
measurement (including outliers). Missing ages are -1. `timing.dropout_count`
and `timing.dropout_ms` span this boot and include the open event, if any.
`timing.dropout_cause` is empty after recovery. Check `timing.trace_lost`
before trusting a count of journal lines.

`GET /api/dropouts` returns the last 320 events in RAM, newest first,
including an ongoing gap. Each entry has a per-boot `id`, `start_ms`
since boot, `duration_ms`, likely `cause` and an `ongoing` flag. The
page estimates local time from the browser clock and the response's
`uptime_ms`. The ring survives journal wrap and lost trace lines. Save
it before restarting or flashing the speaker. No NVS writes are involved.

The four main views share a document. **Listen** is the default.
Open **Sound** for speaker tuning, **Device** for configuration and
**Activity** for interruptions, timing, task samples, logs and network
tests. The /peq bookmark redirects to /#sound. When updating SPIFFS,
install index.html first, then peq.html. Switching tabs preserves drafts.
Refreshing the document discards unapplied changes. Expanding an event shows its session, epoch, transport, buffered
blocks and packet, decode and PTP ages at detection. Ages saturate at
32767 ms and -1 means unavailable. These are clues to the likely cause.
A silent recording still counts as media. `resumed` means media actually
returned before the session paused, reset or ended. It does not establish
that a particular retry fixed the problem.

The random `boot` token distinguishes reused IDs. Diagnostics saves up to
600 observed events locally in this browser, expiring old records on reads
after seven days. It can only save events fetched while the page is open.
An archived open event has an unknown outcome and a lower bound for its
duration. Export JSON includes the selected rows, playback counters and a
small clock summary. Device identity, track metadata and network settings
are excluded. Storage denial leaves the live RAM view usable.

**Clock recovery.** A valid local `strt` repeatedly waiting for PTP, or a
playing stream blocked on an unusable clock without holdover, can request
recovery after 3 s. The clock task refreshes multicast membership for PTP
or schedules three rapid NTP probes. Requests are at least 10 s apart,
with at most three per gap. The pre-existing PTP silence check still
operates separately. A healthy clock can suppress a queued retry.
Repeated attempts share one history record (`attempts`, `retry`).
`ptp_wait` and `ntp_wait` distinguish clock waits from missing packets.
The scheduler retains buffered audio and the sender's anchor. A missing
sender, an intentional pause or an idle connection never authorizes a
forced play command. Test an idle transition with
`scripts/fable/test_raop_handoff.py` and simulated clock loss with
`tests/host/run.sh`.

**RTP steps by part of a frame.** At a track change the RTP steps by part of a
1024-sample frame, without a new epoch: the next track starts inside the old
one's last block, or up to 0.75 s before the end of what was sent (AutoMix).
`audio_splice.c` cuts the old track there, crossfades the first new frame with
it and puts the new frames on the ring's existing grid. `seek_mode?trackcut=0`,
or less than 90 ms queued ahead of the cut, keeps the audio already queued and
drops the overlap instead. `audio_splice: cut` or `join` in the
journal marks one. `seek_mode?splice=0` restores the old wait, and only then do
the next two causes normally appear. `seek_mode?step=N` shifts the RTP of all
later frames of the current epoch by N samples to fake a step; playback stays
off by N until the next seek, so do not use it in a group.

`track_phase` means the next decoded AAC packet matched a deferred
`flushFromTS` and was blocked by the outgoing track's 1024-sample grid.
Only a gap at the end of the last published block qualifies. This evidence
takes precedence over packet age because a full decode queue can stop TCP
reads while the new audio is already on the receiver.

`phase_wait` records other confirmed AAC grid conflicts at the same
boundary, including backward RTP steps. `hole` means concealed samples
with more than eight blocks still buffered. For a dry TCP ring, a recent
half-second loss of at least twelve blocks down to 32 or fewer, with no
packets for half a second, can change an otherwise unexplained underrun
to `tcp` for one second. This is a clue about input, not proof of RF loss.
A refill above 32, pause, recovery or a new epoch clears that evidence.

A `START STALL` while playing with a mapped anchor and no acquisition
for 3 s opens a single `start_stall` event. Its start time includes the
initial wait from the anchor. Packet and decoder ages are sampled at
detection. Repeated watchdog reports do not count again. The event ends
at scheduled media, pause or a new epoch. Idle waiting without a play request,
normal preroll below 3 s and silence encoded in music do not count.

`GET /api/debug/ptp_trace` lists `[ms, raw_us, filtered_us]` for the first 20 s
of PTP samples after a filter reset. `seek_mode?settle=0` restores the PTP
filter from before b857d3d.
`watch=0` turns off TCP keepalive for new connections, and `auth=0` lets
unpaired connections take the session again.

`GET /api/debug/stall?ms=N` stops buffered reads for 0–60000 ms (0 cancels).
Add `&ptp=N` to drop every clock message for N ms (`ms=0&ptp=12000`: clock only).
`GET /api/debug/netloss?n=N` drops about 1 in N incoming TCP data segments (0 stops,
at most 2 min). Without `n` it reports how many it dropped.
It starts before the next recv, possibly after the current recv returns.
Use the logged start and end. The TCP connection can still receive bytes
until its window fills. This does **not** make a blocking recv time out.
A stall only becomes a dropout once the PCM timeline (192 AAC blocks, about
4.46 s) and the compressed queue run out. Try a longer stall if needed.
The diagnostic never closes the socket or sends a pause/play command.
B7 preserves partial reads across 30 s receive timeouts until the session
stops, the peer closes, or a socket error occurs. For a live comparison,
`/api/debug/stall?ms=0&keep_open=0` restores the November close on timeout
while playing. Set `keep_open=1` or reboot to restore the default. Test a
real timeout with a silent sender, separate from a reader stall.

**The Mac as a receiver logs its own sync (2026-11-10).**  When the iPhone
plays to the Mac and the speaker, the Mac's AirPlay receiver (process
ControlCenter, subsystem `com.apple.airplay`, persisted, so `log show` works
afterwards) logs `New anchor data: net … media … wall …` for every anchor,
once a second `Network Time … SynchronizerTime …`, and
`Drift from remote timebase exceeded by X secs` once it is more than 15 ms
off.  `media` is rtp/44100, so it compares directly with the speaker's
`Anchor set:` and `acquire: … rtp=` lines (map the journal to wall time with
`firmware.log_ms` in watch.py's status.jsonl).  In a 35-minute session the
Mac drifted steadily to -49 ms (about 1.4 ms a minute, never corrected until
the next anchor) while the speaker stayed within +0.8..+2.5 ms of the same
anchor.  Check this before blaming the speaker for an echo in a group.

**Speaker response:** `scripts/fable/measure/` (README there) measures at the
listening position with the MacBook mic and fits filters for `/peq`.

**Log lines that matter** (engine v2, A1)

| Line | Interpretation |
|---|---|
| `rtsp_handlers: sid=N start #k … sender … handled in …` | Per-request network/sender gap and receiver handling time up to the first anchor. |
| `audio_v2: session: sid=… setup_ms=… ready_ms=… data_ms=… anchor_ms=… sample_ms=…` | Milestones from RTSP connect, once per connection. Data is TCP accept. Missing steps are -1. Use sstart.py for click-to-sample. |
| `rtsp_handlers: … FLUSHBUFFERED immediate` | A new position. A deferred flush is logged only. |
| `audio_time: Anchor set: rtp=… lead=… ptp_locked=…` | Repeated realtime anchors are DEBUG. Check the domain at acquisition. |
| `audio_v2: acquire: … at_ms=… rtp=… err_us=… domain=… buffered=…` | First scheduled sample after start, seek, resume or re-preroll. Positive error means late. Expect PTP in a group. |
| `audio_v2: seek: … sample_ms=… sound_ms=… dropped=… trimmed=… old=…` | Immediate flush to scheduled media and first nonzero PCM. Full frames skipped and residual samples from the new PCM run, plus old backlog packets discarded. A replaced or unanswered flush has no completed seek. |
| `audio_v2: playout: raw=… ms span=… us filt=… ms … drift=… ppm trims=… steps=… buffered=… concealed=… holes=… domain=…` | Sampled each second. Quiet intervals may skip up to nine lines. Use equally sampled intervals for comparisons. Positive raw means early. Holes count affected blocks, concealed counts samples, both reset per epoch. |
| `audio_buf: stall: start ms=…`, `stall: end elapsed_ms=…` | Actual reader sleep. |
| `audio_v2: dropout: start` / `dropout: end` | One pair per continuous loss of scheduled media, including concealment. Both report PCM blocks and input ages. Duration is measured at render-block granularity (about 8 ms). Pause or flush ends an open event. |
| `ptp_clock: ptp_jump: delta_us=… steps=…` | Applied offset change of at least 5 ms, including accepted master steps. Rejected outliers do not count. |
| `audio_v2: START STALL:`, `PIPELINE:` | Still waiting 3 s after a valid anchor. Check ingress, decode and preroll. |

Use `at_ms` on queued events. Their log prefixes are when the broadcaster
printed them. Sample and sound times use the existing DAC pipeline estimate.
PCM is measured before gain, EQ and fades. A capture or listening test is
needed for audible onset and pops. Silence in the music is not a dropout.
The cause is a clue at the first missing block. Recent PTP jump takes
priority, then missing PTP samples (1 s), quiet TCP/UDP (500 ms), stalled
PCM publication (250 ms with fresh input), then underrun. Correlate with
Send-Q and watch.py before attributing blame to a sender.

---

## 6. Rules of engagement (learned the hard way)

- **One change at a time**, flashed and listened to before the next.  Six
  changes flashed together on 2026-09-07 lost the sync and cost a day.
- **Multiroom sync must not regress.**  Anything touching `audio_timing.c`,
  the envelope, the anchor or PTP needs Edward's ear immediately.
- **Measure the sender too.**  The breakthrough came from looking at the
  Mac's Send-Q, i.e. from outside the firmware.  The firmware's logs alone
  had supported five wrong theories.
- Check the network (ping) and the power (`reset_reason`) before blaming
  code.
- Keep A/B knobs for risky behaviour so the comparison needs no reflash.
- Don't shorten the anchor fallback to "fix" silence: starting unscheduled
  is by definition out of sync with the other speaker.
- A phone that went through a deadlocked session can stay wonky until
  airplane mode on/off; ask for that before blaming a new build.

---

## 7. Known bugs, not fixed yet

### PTP: the anchor names a grandmaster that only reaches us relayed

**Fixed in 81d7d12** (on `main`, exercised in the Mac+TV group runs: the
journal shows `PTP timeline … is relayed by tracked source …: keeping it`).
Kept here for the analysis.  Seen twice: with the Mac as sender and the iPhone around, and with the
iPhone as sender after an airplane-mode reset made another device
(`cc6146fffefc2f15`) the group's grandmaster; the phone kept sending Sync,
now carrying that clock's time (a 43 h timescale jump the step detector
followed), the anchors named `cc6146…`, and every seek played
`domain=local`, 1.3-5 s to sound.  The original analysis:


The anchor names the phone's clock (`a8817e25…`) as timeline, but on the
wire only the Mac (`3c06307f…`) sends Sync, relaying the phone's time as a
boundary clock.  `ptp_clock_set_master_clock_id()` switches to the named
clock, never gets samples from it, and after 1.5 s the timing engine
latches the local timeline: `PTP not locked … local timeline latched`.
`ptp_clock.c` counts Announce messages but ignores `grandmasterIdentity`
(offset 53 in the Announce body).  Fix: remember each source's announced
grandmaster and treat "anchor names X, tracked source announces X as GM"
as a lock.  iPhone-as-sender is unaffected (the phone sends its own Sync).
This touches sync: listening test mandatory.

### Fade cut at seek

17 of 21 Mac seeks recorded on the wire (capture, post-envelope) keep full
level until the last ~10 ms and then drop to zero: no 100 ms fade-out.  A
plain pause fades perfectly.  On the wire the sender sends rate=0 at +15 ms and
`FLUSHBUFFERED immediate` at +65..145 ms.  Lead: `rtsp_handlers.c` ~1848 ->
`audio_receiver_seek_flush_until` -> `audio_receiver_flush()` empties the PCM
ring from the RTSP task; the render loop then has no media and cuts the
envelope.  But even the 50-130 ms between rate=0 and the flush shows no ramp,
so check first whether the pause fade starts at all on a seek.  Fix idea: let
the fade finish on audio already held before emptying the ring.  Touches the
envelope: ear test.

### Short dropouts with the iPhone

60-70 ms holes of digital silence between audible audio, 3 in 2.5 min with the
iPhone as sender (capture run `phone2`), 0 in 20 Mac seeks.  One came ~110 ms
after a seek's `Acquired`, one ~1.2 s after a re-acquire.  Suspects: the AAC
decoder reset on the 36-byte packet at `untilSeq` (every seek logs one decode
error), or a quick start with only 1-2 frames buffered starving.  To capture:
board on the Mac's USB, `CAPTURE=1 python3 run.py phoneN esp listen30` while
Edward plays from the phone, then `python3 holes.py $FABLE_RUNS/phoneN`.

### Dropouts: silence while "playing" (open, 2026-11-10)

Edward's symptoms: (a) 1-3 s of silence that ends by itself, (b) silence
until pause/play.  One (b) is in the journal of 2026-11-10 (iPhone, sid=4,
86 407-86 468 s): PTP arrived 1.2-2.8 s late for 8 s, recovered, and from
then on the audio connection delivered ~3 packets a second (it needs 43), in
bursts ~4.7 s apart, for 54 s until TEARDOWN; `stalls=0`, no reader warning,
RTSP and PTP fine.  So the link came back and one TCP connection did not.
~5 s is also the period of the sender's zero-window probes (seen with
`/api/debug/stall`), which makes the TCP state between the phone and lwIP
the suspect (our side: no SACK, 4 out-of-order pbufs, 24-entry recv mbox).
Not proven: the next episode's `audio_rxmon` lines decide.

Measured with `/api/debug/stall` and Music on the Mac (runs `stall-a2`,
`stall-a3`): when the reader stops for 27-28 s the ring is dry for 21-23 s
and the speaker plays again by itself 1.3-1.5 s after data returns
(`Gap: … concealing`, `dropped=757`, `Acquired … re-acquire`, `domain=ptp`).
But the re-acquire is not always exact: once on schedule (-36 us), once
14.7 ms late with 16 frames in the ring, and the servo needed 13.5 s and
617 trims to bring it back.  Starting with an almost empty ring while the
decoder is still catching up is the lead; the same may be behind the
iPhone's 60-70 ms holes above.

Also seen there: a pause from Music within ~2 s of a track change arrives as
`FLUSHBUFFERED immediate` plus 25 packets of the next track, with no rate=0
and no anchor.  Eight seconds later the anchor timeout plays those 0.6 s
unscheduled (`No anchor 8007 ms after the flush`, `domain=local`): sound
while paused.  And at a gapless track change the playout error stepped to
-15 ms and the servo engaged; the pause came 1.5 s later, so not followed up.

### Session start: where the time goes (2026-11-11)

`python3 scripts/fable/sstart.py TAG 6` (journal only, works at volume 0).
Mac Music, six sessions each, medians in ms:

| Build | SETUP handled | data connection | connect -> sound | TEARDOWN -> closed | event-port timeouts |
|---|---|---|---|---|---|
| before | 70 | 95 | 1430 | 1130 | 5 of 6 |
| + d6a2ca2 event port | 70 | 100 | 1490 | 240 | 0 |
| + f2dceb6 keep the pool | 10 | 90 | 1410 | 245 | 0 |
| + 005fba3 accept per tick | 10 | 30 | 1370 | 180 | 0 |
| + 21ce667 start trace | 10 | 25 | 1470 | 200 | 0 |

Stopping a session is ~0.9 s faster and the warning is gone.  Starting one
is not measurably faster: the trace (`sid=N start #k … sender S ms, handled
in H ms`) puts ~1.0 s of the 1.2 s from connect to the first anchor on the
sender (0.58 s between our reply to its last /command and its stream SETUP)
and ~0.19 s on us, of which 0.145 s is the pair-setup M3 modexp.  PTP locks
~0.75 s after "Tracking PTP source", about when the anchor arrives, and the
first frame is due 120-250 ms after the anchor, so no session waited for
the lock: `0ac2b57` (warm PTP re-lock, still only in the archive tag) would
have gained nothing here and risks a start on an offset up to 1.2 ms stale.
Not ported.

### Pair-setup failed once in ~128 connects (fixed 2026-11-11)

"Client proof verification failed": the sender hashes the salt whole and
pads A and B to 384 bytes in M1/M2, `srp.c` used the shortest form of all
three, and the two differ when one starts with a zero byte.  Proven with
`GET /api/debug/srp?force=1|2|3` (salt / B / both start with a zero byte;
0 = normal, the default): before 0 of 4 and 0 of 3 pair-setups from a Mac,
after 10 of 10.  A cannot be forced from our side; a fallback accepts its
short form and logs `matched the fallback encoding` if that ever happens.

### The router refused the speaker for ~5.5 min after a reboot (twice)

2026-11-10 23:55 and 2026-11-11 00:09, after the 7th and 8th OTA reboot of
the evening: every auth attempt failed (reasons 2, 205, 202, 4) for the
whole first boot, the Wi-Fi watchdog restarted after 180 s, and the second
boot joined at its 11th attempt, ~150 s in, both times.  The reboots before
and the one after joined in 13-43 s.  Looks like the access point holding
the station off; not investigated.  The watchdog did its job.

### Music's idle-timeout disconnect (sender side)

After some scripted seeks Music arms an idle timer that is not cancelled and
~73 s later disconnects the AirPlay device while playback continues; Music
then plays on the Mac's own speakers or shows "playing" with no session.
The AirPlay side of a fatal seek is identical to a good one.  Workaround in
tests: `scripts/fable/stress/guard.sh` reselects the speaker.

### Mac first, speaker added or removed: ~1 s of silence on the Mac (sender side)

Reported 2026-11-11 (iPhone as sender, the MacBook as an AirPlay receiver).
With the speaker first, adding or removing the Mac is seamless: the speaker
only gets a SETPEERS and keeps playing.  With the Mac first, adding or
removing the speaker makes the iPhone tear down the Mac's stream and set it
up again (twice), then re-anchor.  The Mac's own log shows it (`log show`,
subsystem `com.apple.airplay`, lines `Tearing down stream type 103`,
`Setting up stream`, `Updating hose state`): hose stopped 09:25:50.51,
started 09:25:51.52 at the join; stopped 09:25:44.71, started 09:25:45.70 at
the removal.  Alone, the Mac is driven with `SetRate ... get anchor` (it
picks its own anchor); in a group with `SetRateAndAnchorTime`, as the
speaker always is, so only the Mac changes mode.  At the join the speaker
sees the same shape (stream SETUP, TEARDOWN, SETUP, anchor) and spends
~60 ms of that second handling it; at the removal it is already gone.
Nothing to fix in the firmware.  Edward confirms the same gap, a little
shorter, with Apple receivers only (the Mac first, an AirPlay TV added).

### WiFi 2.4 GHz collapse and PTP

See §1.  Firmware only mitigates: clean deauth before restarts, a watchdog
(no IP for 180 s -> restart, then deep sleep 1 s), and a PTP multicast re-join
after 5 s of silence during a session (`ptp.rejoins`).

### Step detection lag at resume

The PTP step detector needs ~1.5 s.  In the verified run the phone's last
step landed ~2.1 s before its resume anchor, so it was caught in time.  If
a phone ever anchors less than 1.5 s after its last step, that first anchor
is judged on the old offset and the next re-acquire corrects it (an audible
jump).  Watch for `Master timescale stepped` right *after* an `Anchor:`.

### Smaller

- Found by the 2026-09-26/27 stress campaign, all inaudible so far: the
  `gaps` counter can be bumped by a deferred-flush/seek race; every seek logs
  one AAC decode error on the 36-byte packet at `untilSeq` (may relate to the
  iPhone dropouts); a grandmaster change mid-play once gave `Anchor 12242 ms in
  the future`; the first acquisition after a rapid reconnect can be off by up
  to -7.7 ms (corrected by the next re-acquire).  (The ~1 s each disconnect
  blocked on the event port is fixed, 2026-11-11.)
- NVS writes that still happen at once, also during playback: LED
  brightness, the Wake-on-LAN MAC and the USB feedback mode (settings page).
  The channel mode is saved once the output is quiet (2026-11-11), like the
  EQ and the volume.
- A small click on play after a pause was reported once; the resume there
  re-acquired with `trimmed=116 dropped=2` (anchor 55 ms in the past).  The
  PCM5102A's own zero-data auto-mute is the other suspect.  Not isolated.
- One isolated ~8 ms render stall (three re-acquires within 110 ms) was
  seen once in a long session.  Not reproduced.

- On a bad 2.4 GHz link an RTSP reply can still sit in `send()` for
  seconds (`SETRATEANCHORTIME slow: … reply 4664 ms`); the next request
  waits behind it.  Network, but the RTSP task could be made to not block.
- `archive/fable-5.1` has later work that is **not** on `main`: TPDF
  dither and a constant-gain fast path, the O(1) PCM ring, the retained
  crash log and reset tally, task CPU stats, cache tuning (see its
  `docs/repairs/PROGRESS.md`).  Port them one at a time if wanted; §8 says
  which were suspected in the 2026-09-07 sync regression.

---

## 8. History, briefly

- `v0.2.0` upstream → Fable 5.1 (`archive/fable-5.1`): render task, exact
  alignment, tiered servo, PTP tracking, compressed hold queue, USB speaker.
- `55cfa44`: the build with instant multiroom sync; seek could go mute.
- After it, `c8fd852` (anchor fallback 10 s → 1.5 s), `de65dde` (anchor
  judged "projected to now"), `d7900d2`/`5e10db7` (dither, PCM ring) were
  flashed together and sync was lost; never isolated.  Suspects in that
  order.
- 2026-09-07 (`archive/baseline-55cfa44`): ten attempts at the seek on top
  of 55cfa44, ending with "drop pre-anchor packets at the socket" — seek
  worked but late and popping.  The brownout was found the same day.
- 2026-09-23: root cause measured from the sender's side; the six fixes
  of §4, each verified on the iPhone.

## 48 kHz listening controls and reconnection experiment

The Fable S3 build enables CONFIG_FABLE_HIFI with the external PCM5102A.
AirPlay and USB input remain 16-bit. Resampling, PEQ, listening compensation,
the envelope and channel mapping share floating-point samples. I2S uses
32-bit stereo slots at 48 kHz (3.072 MHz bit clock). The LED and capture tap
use a 16-bit monitor. Keep the 256-frame DMA descriptor length and count
frames in eight-byte units in both the DMA callback and writer.

Under Sound, Fine volume applies (g + g²)/2 to linear gain g. The sender
still displays its original volume. Dynamic Loudness blends two gentle
shelves according to effective gain, strongest through the lowest volume
step and tapering to flat at 35% of the shared sender bar. Both default off
and persist with the deferred EQ save. They are
independent of PEQ bypass. Use the same volume and disable both for sweeps.
See scripts/fable/measure/README.md for multi-position measurements.

The component uses S3 PIE for aligned stereo separation in the FIR input
and PEQ path after a channel-order check. Filter arithmetic stays on the
scalar FPU. The FIR bank and conversion scratch use PSRAM. Delay lines use
internal RAM. The Wi-Fi receive aggregation window grows from 6 to 10,
matching the static RX count. TCP stays at 24 KiB. Check Activity for
memory headroom, SIMD status, underruns, clock errors and interruptions.
Measure comparable warm playback sessions before drawing speed conclusions.

Device shows Prefer fast verification when Home has a saved controller.
This experimental switch is off on boot. It advertises the configured
status bit in discovery and /info while preserving the actual ACL, the
classic Windows record and the existing authentication paths. Sender
choice determines whether pair-verify replaces pair-setup. Compare cold
connections from a Home member and an unrelated guest, using the RTSP
journal. Disable the hint if either sender has difficulty discovering or
joining. It does not enroll anyone or change the Home access setting.

### Shared AirPlay and USB volume range

With Fine volume off, the first iPhone button step reproduces the selected
minimum (Q15 128, previously 6.25%). The last step reproduces the selected
maximum (Q15 17090, previously 72.22%). A touch below the first step holds
the minimum until mute. The 15 intervals are linear in the original slider
coordinate. The speaker still uses its existing squared gain law after that
mapping. Keep stored and reported volume in sender coordinates to avoid
mapping twice at reconnect. All AirPlay senders use this range, even before
identification. USB uses the same mapping for the UAC driver’s 0–100 value,
including a capped default before the first host command. The OS may apply
its own taper or attenuate the stream before sending it.

### Stereo performance checks

Run `/usr/bin/python3 scripts/fable/bench.py` during steady AirPlay playback.
Repeat on the same sender, track, EQ, codec and network. Task percentages are
per core. The report excludes idle samples from medians, but counts packet
and dropout deltas over the entire interval. Avoid other task monitors.

The steady EQ path splits and rejoins both channels once per chunk. The boot
self-test checks both PIE shuffles before enabling either. Preset changes
still use the crossfade path. Fixed stereo 44.1 to 48 kHz with 28 taps uses
147 ticks per output frame and 160 ticks per input frame, sharing one FIR
row between both float accumulators. The two delay lines now use 1792 bytes
in total. The PSRAM coefficient bank and network buffer sizes are unchanged.

### iPhone seek measurements, 2026-12-20

On 8c6423f (ESP32-S3, APAP profile 5, 150 ms lead, 180 ms preroll),
three manual series compared the SETUP buffer advertisement. Times below
are medians from the last immediate FLUSHBUFFERED to first nonzero PCM.
The PCM detector runs before gain, so it can miss short audible artifacts.
The pause-to-sound measurement starts at the preceding pause command.
Neither measurement includes the time from the phone gesture to the
first command received by the speaker.

| Series | Advertised buffer | Completed resumes | PCM median | Maximum | Over 1 s | Pause to PCM median |
|---|---|---:|---:|---:|---:|---:|
| A | 512 KiB | 10 | 690 ms | 2492 ms | 2 | 772.5 ms |
| B | 256 KiB | 12 | 720 ms | 866 ms | 0 | 816 ms |
| C | 512 KiB | 13 | 514 ms | 716 ms | 0 | 617 ms |

Keep 512 KiB and the 150 ms lead. The smaller advertisement did not
improve the median and the listener heard a brief doubling and a click
in series B. Series C sounded clean. All three post-test readings showed
zero dropouts, concealment events and DMA gaps. The manual series had
variable spacing and do not isolate radio conditions. Paired flushes
occurred in both buffer settings and are not separate resumes without
a PCM event.

For the two slow resumes in series A, new packets arrived at 1880 and
1160 ms after flush while the start commands arrived at 650 and 610 ms.
Recovery skipped 72 and 26 AAC frames respectively. On resumes without
whole-frame skips, start-command-to-PCM medians were 217.5, 215.5 and
218 ms across A, B and C. To investigate further, measure control-channel
response timing and old-packet arrival during slow seeks. A shorter lead
was not tested in this comparison.
