<div align="center">

<img src="docs/logo_airplay_esp32.png" alt="Fable" width="320">

# Fable

**A ~$10 ESP32-S3 that joins your AirPlay 2 groups like a HomePod mini.**<br>
It plays in time with your other speakers and sounds good doing it.

[![License](https://img.shields.io/badge/license-GPL--3.0--or--later-blue?style=flat-square)](LICENSE)
[![ESP-IDF](https://img.shields.io/badge/ESP--IDF-5.5-red?style=flat-square)](https://docs.espressif.com/projects/esp-idf/)
[![Chip](https://img.shields.io/badge/chip-ESP32--S3-green?style=flat-square)](https://www.espressif.com/en/products/socs/esp32-s3)
[![Fork of](https://img.shields.io/badge/fork%20of-rbouteiller%2Fairplay--esp32-lightgrey?style=flat-square)](https://github.com/rbouteiller/airplay-esp32)

</div>

---

Fable is firmware for an ESP32-S3 with a PCM5102A DAC wired to a pair of
powered speakers. It started from
[rbouteiller/airplay-esp32](https://github.com/rbouteiller/airplay-esp32) v0.2.0.
Since then nearly every part you can hear has been rebuilt: the clock, the
transitions, the DSP, the volume curve and the web page. Every change was
checked against recordings and logs from the real speaker, not guesswork.

## What it does

### 🎶 Joins your AirPlay groups and stays in time
- **AirPlay 2 with PTP timing**, iPhone and Mac. In a group with a MacBook,
  Fable started together with it in five of six group starts (2–7 ms
  behind).
- **Keeps playing through hand-overs.** When a Mac leaves or rejoins an
  iPhone group, the clock master changes. Fable keeps going (0–8 ms gaps,
  where it used to fall silent for ~0.8 s) and blends the correction in with
  a 5.8 ms crossfade.
- **Seeks quickly:** sound 0.4–0.9 s after you scrub, picking up exactly
  where you asked.
- **Starts quickly:** 1.73 s from tapping the speaker to the first sample.
  A TCL TV takes 2.23 s.

### 🎚️ Sounds like a speaker, not a dev board
- **Float audio all the way to a 32-bit I²S output** at 48 kHz. Resampling,
  EQ, loudness, fades and channel mapping all run in floating point.
- **Room EQ:** up to 16 parametric filters per channel. Measure with the
  MacBook microphone at one or several seats, import REW filter files, and
  A/B against bypass without a click.
- **Dynamic Loudness** adds back bass and a little treble at low volume and
  fades out completely by 35% of the volume bar.
- **Fine volume** gives a gentler taper at the bottom of the range. The
  iPhone's volume steps are mapped onto a range measured in the room, and
  AirPlay and USB share it.
- **Smooth edges:** 25 ms fade-in and 6 ms fade-out on AirPlay, matched to
  how a Mac sounds in the same group. Seeks and track changes are protected
  against pops.

### 🔌 Plays from everything in the house
- **iPhone, iPad and Mac** over AirPlay 2, with the title, progress and
  album cover passed through to the speaker.
- **Apple Music on Windows** over classic AirPlay (RAOP), from the same
  speaker entry.
- **The Home app:** Fable answers Home's pairing requests and shows up with
  the HomePod mini icon. Siri can play on it.
- **USB speaker for a PC:** plug the native USB port into a computer and
  Fable becomes its sound card (UAC2, no drivers on Windows 11). AirPlay
  takes over while it is connected, and USB comes back 3 s after AirPlay
  leaves.
- **Wakes the PC** with USB remote wake-up from sleep, or Wake-on-LAN when
  the PC is off.

### 🌅 A listening room in the browser
Open the speaker's address in a browser. You'll see a quiet landscape with a
now-playing card that takes on the album cover's colours, with a slow fluid
glow behind it. The other tabs:
- **Sound:** EQ, loudness and fine volume.
- **Device:** Wi-Fi, firmware updates and the PC.
- **Activity:** health, dropouts, memory and a history of interruptions.

### 🛡️ Built to be debugged, and to recover
- **OTA with rollback.** A new image has to start serving AirPlay. If it
  doesn't reach the network, it restarts after 180 s and the bootloader
  goes back to the previous image.
- **A 192 KB log journal in PSRAM.** It survives a closed browser tab, shows
  live in `/logs` with the backlog and per-tag levels, and can be
  downloaded whole.
- **The `esp32s3-capture` build** adds a USB input that records exactly what
  the DAC plays, bit for bit. This is how the dropout and seek numbers were
  measured.

## Measured on the board

| | |
|---|---|
| ⏱️ 4 h soak (Mac Music, a seek every minute, a disturbance every 15 min) | 0 resets, 0 gaps, 0 underruns |
| 🎯 First sample against the sender's schedule | median 126 µs |
| ⏩ Seek to sound | 0.41–0.91 s, median 0.68 s |
| ⚡ Tap to first sample | 1.73 s |
| 👥 Group start next to a MacBook | 2–7 ms behind in 5 of 6 starts |

The details, and the problems still open, are in
[`docs/FABLE-GUIDE.md`](docs/FABLE-GUIDE.md).

## Get it running

```bash
git clone --recursive https://github.com/MisterEdward/airplay-esp32.git
cd airplay-esp32
pio run -e esp32s3 -t upload && pio run -e esp32s3 -t uploadfs
```

The first flash goes over USB, because the rollback lives in the bootloader.
On first boot, join the **ESP32-AirPlay-Setup** Wi-Fi and enter your
network. The speaker then appears in AirPlay.

After that, update over Wi-Fi. The web pages live in SPIFFS, which a
firmware OTA leaves alone, so upload any page you changed as well:

```bash
curl -X POST --data-binary @.pio/build/esp32s3/firmware.bin http://<speaker-ip>/api/ota/update
curl -X POST --data-binary @data/www/index.html "http://<speaker-ip>/api/fs/upload?path=/spiffs/www/index.html"
```

PlatformIO refuses project paths that contain spaces. After you change an
`sdkconfig.defaults*` file, delete `sdkconfig.esp32s3` so the new defaults
take effect.

## Hardware

<img src="docs/ESP_PCM_front.png" alt="ESP32-S3 with a PCM5102A DAC" width="220" align="right">

- ESP32-S3 dev board with 16 MB flash and 8 MB PSRAM
- PCM5102A I²S DAC board
- Powered speakers or an amplifier
- Optional: a USB cable to a PC, for the USB speaker and wake features

Wiring, other boards (SqueezeAMP, Esparagus), displays and buttons are
covered in the [original README](docs/UPSTREAM-README.md). Fable itself is
tuned and tested only on the S3 + PCM5102A combination.

<br clear="right">

## Further reading

| | |
|---|---|
| [`docs/FABLE.md`](docs/FABLE.md) | what changed versus upstream, flashing, USB speaker, EQ, diagnostics |
| [`docs/FABLE-GUIDE.md`](docs/FABLE-GUIDE.md) | how the AirPlay 2 path works, how to measure, known issues |
| [`scripts/fable/measure`](scripts/fable/measure) | measure the room with the MacBook mic and fit EQ filters |
| [`scripts/fable/stress`](scripts/fable/stress) | stress harness: scripted sender, USB capture, report |
| [`docs/UPSTREAM-README.md`](docs/UPSTREAM-README.md) | the original project's full documentation |

## Credits & license

Built on [airplay-esp32](https://github.com/rbouteiller/airplay-esp32) by **Rémi Bouteiller**
and its contributors, which in turn builds on [Shairport Sync](https://github.com/mikebrady/shairport-sync)
and [openairplay/airplay2-receiver](https://github.com/openairplay/airplay2-receiver).

Copyright © 2026 Rémi Bouteiller and the airplay-esp32 contributors. Licensed
under the GNU General Public License v3.0 or later (see [LICENSE](LICENSE)),
with an additional permission for Espressif's binary components (see
[LICENSE-EXCEPTION](LICENSE-EXCEPTION)), as upstream has had since 2026-09-20.
Other components keep their own licences: see
[THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).
Not affiliated with Apple Inc. AirPlay, HomePod and Siri are trademarks of
Apple Inc.
