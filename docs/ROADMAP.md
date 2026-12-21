# Roadmap

Ideas, not commitments, as of 2026-12-13.  Each one says why it is worth
doing and what it improves.  Before any of them, read `docs/FABLE-GUIDE.md`:
the rules in §6 apply to all of it (one change at a time, multiroom sync
must not regress, Edward's ear for anything that touches timing, no NVS
writes during playback).

The goal is Edward's: behave like an Apple product.  Sync as good as in a
group with the MacBook, seek under a second, resume at the verse, no silent
"playing" time, no pops.

Order matters: section A makes everything after it measurable.

## Current playback tasks (2026-12-21)

- [ ] **Native lyrics in iPhone Music.** Start with the
  [MediaRemote comparison and test plan](FABLE-LYRICS.md). Keep the Mac
  as the AirPlay source and the iPhone as the controller.
- [ ] **YouTube in Safari, after lyrics.** Edward reports that selecting
  Bedroom Speakers from the YouTube player's AirPlay menu limits video
  quality to 360p. His screenshot shows Auto selected and 360p as the
  only explicit resolution. Reproduce with the same HD video before and
  after connecting. Compare the player's AirPlay button with system audio
  routing. Check the available resolutions and actual playback resolution,
  then verify that HD video and speaker audio work together.
  *2026-12-21 finding:* this is YouTube's web player, and it does the same
  with Apple TV as the target ([Apple Community](https://discussions.apple.com/thread/255956942),
  [Brave](https://community.brave.app/t/youtube-airplay-video-quality-bug-issue/610014)).
  Once the page's AirPlay button picks a target, YouTube offers only its
  AirPlay sources (360p and Auto). Fable advertises no video feature bits
  (`features=0x405FC800,0x1801C340`, bits 0 and 4 clear), so Safari cannot
  hand the video to it. Firmware cannot change this. Workaround to confirm
  on hardware: leave the page's AirPlay button alone and pick Bedroom
  Speakers as the system sound output (Control Center), then check that
  the quality menu lists HD and that lip sync holds.

## A. Foundation: make it measurable

1. **Diagnostics for engine v2.**  Bring back per-second playout lines,
   acquisition and seek lines, dropout fields in `/api/status` and a debug
   knob that simulates a network stall, then port the scripts that parse
   them (`scripts/fable/seeksummary.py`, `stress/`, `sstart.py`, `watch.py`,
   `stalltest.sh`).  *Why:* engine v2 removed all of them, so today nobody
   can show that sync and seek are still good.  *Improves:* every later
   change gets numbers before and after; regressions are caught before
   Edward hears them.
2. **The firmware reports its commit.**  Git commit and build time in
   `/api/status` and on the home page.  *Why:* on 2026-12-13 what ran on the
   board had to be inferred from status fields and build timestamps.
   *Improves:* certainty about what is flashed; safe rollbacks.
3. **Long-term dropout log.**  A compact record of every dropout (time,
   length, likely cause: sender quiet, PTP jump, decoder, underrun), kept for
   days and shown on the web page.  *Why:* the original 192 KiB journal held ~16 min on boot 103 and
   dropouts happen at random while nobody is watching.  *Improves:* every
   dropout gets explained without Edward noting the time.
4. **Retained crash log and reset tally.**  Exists in `archive/fable-5.1`.
   *Why:* an unexpected reboot leaves no trace today.  *Improves:* the cause
   of every reset, for the "random" bugs.

## B. Stability

5. **Automatic recovery after a stall.**  When audio comes back after the
   link or the sender paused, play again by itself, in sync, with a fade-in.
   *Why:* sometimes the speaker stays silent until pause and play
   (2026-11-10 journal: PTP jumps of seconds while the ring drained).
   *Improves:* removes the most annoying bug, the one that needs a tap.
6. **"Playing but silent" watchdog.**  If the session says playing and no
   sound has left for N seconds, recover inside the receiver.  *Why:* a
   safety net for the cases nobody predicted.  *Improves:* no unexplained
   minute of silence.
7. **The old engine's hardening, on engine v2.**  Do not close a quiet data
   socket while the session lives (v2 closes after 30 s; the old engine
   measured that the sender never reopens); room for the sender's post-seek
   burst; the no-anchor cases.  See `archive/engine-v1` and the guide's
   2026-12-13 update.  *Why:* each of these once fixed a "silent for good"
   bug.  *Improves:* solved bugs stay solved.
8. **A sturdier link.**  Track link quality (RSSI, retries, ping) over time;
   find out why the router refuses the speaker for minutes after a reboot;
   longer term, the XIAO ESP32-S3 Plus with an external antenna, or W5500
   Ethernet (already supported).  *Why:* 2.4 GHz is the main cause of
   stalls.  *Improves:* fewer dropouts at the source, not just better
   recovery.
9. **No clicks at gaps.**  A few-millisecond fade into and out of every gap
   that engine v2 conceals.  *Improves:* a micro-gap sounds like a dip, not
   a pop.

## C. Speed

10. **Faster session start.**  Port again what engine v2 lost (`005fba3`:
    accept the data connection within a tick; `f2dceb6`: keep the packet
    pool) and evaluate `0ac2b57` (warm PTP re-lock, in
    `archive/perf-session-start-rtsp-path`; touches sync).  *Improves:*
    click-to-sound under 1 s (1.73 s measured on the old engine).
    On 13 Dec, six v2 Music starts took a median 2,422 ms from click
    to first sample. From SETUP reply to data accept the median was
    136 ms, up from 25–30 ms in November (guide §7). The buffered
    accept loop polls every 100 ms again. Time it separately in C10
    before attributing the full regression to polling.
11. **Smooth, fast seek.**  A fade-out instead of the hard cut (guide §7)
    and a target under 0.6 s to sound (median 0.68 s on the old engine).
    *Improves:* seek feels like a HomePod's.
    The 13 Dec baseline across all three A1 runs and the B7 control
    is 790 ms from immediate flush to nonzero PCM (16 seeks, range
    638–1,082 ms, two over 1 s). The seek overlapping a deliberate
    3 s reader stall took 2,518 ms. Including it gives 806 ms over
    17 seeks. These are pre-gain measurements, before DAC output.
12. **Remembered pairing.**  Keep the phone as a known controller so a
    reconnect skips pair-setup; prototype in `archive/proto-fast-pairing`.
    *Improves:* near-instant reconnects.

## D. Sound quality

13. **32-bit output.**  Volume and EQ computed in 32 bits down to the DAC
    (plan in the guide).  *Why:* at low volume, with the EQ preamp of
    -3.3 dB, the int16 path loses resolution.  *Improves:* quiet listening
    sounds as clean as loud.
14. **Volume curve and TV level match.**  More resolution at the bottom of
    the slider; the iPhone's usual position as loud as the TV on the same
    speakers.  *Improves:* no level jump between TV and phone.
15. **Loudness compensation.**  A gentle bass and treble lift at low volume.
    *Why:* the ear hears less bass when quiet.  *Improves:* full sound at
    night.
16. **Sturdier room EQ.**  Average measurements from several points around
    the listening position (`scripts/fable/measure/`).  *Improves:* the
    correction works on the whole sofa, not one spot.

## E. Product polish

17. **OTA with rollback.**  A bootloader with rollback, one cable flash
    (guide §2), so a broken image reverts by itself.  *Improves:* updates
    without risk or trips with a cable.
18. **Authentication on the web API.**  *Why:* anyone on the LAN can OTA the
    speaker today.  *Improves:* basic safety.
19. **One home page.**  Now playing, volume, EQ preset, link health, recent
    dropouts, firmware version.  *Improves:* one glance says whether all is
    well.
20. **Working CI.**  Build and host tests on every push.  *Improves:* `main`
    always builds and passes.
21. **Ambitious: the speaker in the Home app.**  Full HomeKit pairing, as
    real AirPlay 2 speakers have.  *Improves:* room assignment, control from
    Home and Siri.

## F. ESP32-S3 specific, targeted (not rewrites)

Rewriting core systems is not worth it now:

- Measure CPU and link load independently. In two warm four-second
  snapshots on v2 (`c8e1a9a`, Music, Warm + air), `audio_play` used
  62.94% and 65.02% of a core. `audio_decode` used 15.90% and 16.44%.
  The old decoder measurement and EQ estimate do not establish which
  resource limits this build.
- A rewrite resets months of measured sync behaviour.  The engine v2 port
  showed the cost: diagnostics and hardening were lost.
- Staying close to upstream (now GPL-3.0, same licence) keeps its future
  fixes cheap to port.

What is worth it is small, measured changes that use the S3:

22. **An audio path that survives flash writes.**  `CONFIG_I2S_ISR_IRAM_SAFE`
    is off, so a flash write (NVS, OTA, SPIFFS upload) stalls the audio
    interrupt and the render task; on 2026-10-24 that stepped the playout
    ~20 ms.  Make the I2S ISR and the render hot path IRAM-safe, and check
    flash auto-suspend for this chip.  *Improves:* removes a whole class of
    bugs instead of avoiding writes one caller at a time.
23. **Measure the CPU first.** A4 enabled 64-bit FreeRTOS runtime stats.
    Use successive `/api/tasks` snapshots (guide §5) to isolate EQ and
    tracing costs at the same sample rate and source position. Measure
    both cores, including idle, before changing priorities or DSP code.
24. **Core and priority layout.**  Decide on purpose which core runs Wi-Fi
    and lwIP and which runs render, decode and PTP, and document the
    priorities.  *Improves:* less jitter while the network bursts.
25. **SIMD DSP (esp-dsp, PIE) for the EQ and the resampler.**  Only once 32-bit
    output, loudness or more EQ bands need the cycles.  *Improves:* headroom
    for the sound-quality features.
26. **Memory layout.**  Keep hot buffers in internal RAM and bulk in PSRAM;
    watch internal headroom (~127 KB free at boot in October, largest block
    ~53 KB), which 32-bit DMA will need.  Leave the cache sizes alone: the
    2026-09 attempt broke booting (guide §8).  *Improves:* room for 13 and
    25 without surprises.
27. **Wi-Fi and lwIP buffer tuning** (AMPDU windows, RX buffers, TCP window
    24 KB), measured against the stall log of A3.  *Improves:* bursts after
    a seek or a stall absorbed faster.
