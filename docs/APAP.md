# Buffered APAP: what is known

Research notes for a possible Fable APAP receiver. Nothing here is wired into
the firmware yet. The codec in `main/audio/audio_apap.[ch]` is pure and only
host-tested (`tests/host/run.sh`, plus `tests/host/apap_sodium.sh` for real
decryption).

Background and the decision record are in `~/fable-runs/apap-study-1217/report.md`.
APAP is the transport iOS picks for a solo HomePod or Mac receiver. The
receiver chooses the network anchor, which removes most of the ~300 ms the
sender otherwise schedules ahead. Senders use it only when every receiver
in the session supports it.

## Sources and method

Established 17 Dec 2026 on macOS 27.2.1 (26B131) from the system's own
`AirPlaySupport.framework` and `APTransport.framework`, for interoperability:

1. Disassembly of the exported codec functions (`APSAPAPEncodeUIntV`,
   `APSAPAPDecodeUIntV`, `APSAPAPEncodeHeader`, `APSAPAPDecodeHeader`,
   `APSAPAPEncode/Decode`, `APSAPAPEncode/DecodeExtension`,
   `APSAPAPGetEncodeSize`, `APSEncryptedAPAPBBufCreateWithAPAPBBuf`,
   `APTransportPackageBufferedAPAPGetHeaderSize/GetPayloadSize`) using lldb
   on a process that only `dlopen`s the framework.
2. Oracles that call the system functions with chosen inputs and compare the
   output with an independent implementation (`scripts/apap/`):
   - `varint.c`: `APSAPAPEncodeUIntV` / `APSAPAPDecodeUIntV` round trips.
   - `oracle.c`: `APSCryptorChaCha20Poly1305Create` with a known key, then
     `APSEncryptedAPAPBBufCreateWithAPAPBBuf` on a known record. The result is
     decrypted with libsodium.

   Build `oracle.c` with a host libsodium (see `tests/host/apap_sodium.sh`):
   `cc -w oracle.c -I <libsodium>/src/libsodium/include/sodium -I <libsodium>/src/libsodium/include -I <build>/src/libsodium/include <build>/src/libsodium/.libs/libsodium.a -framework CoreFoundation -framework CoreMedia`.

The same observations appear independently in
[shairport-sync#2303](https://github.com/mikebrady/shairport-sync/issues/2303):
a 4-byte length, a 15-byte header, a 24-bit sequence and media time.

## Record format (confirmed by oracle)

| Part | Bytes | Encoding |
|---|---:|---|
| Frame length | 4 | u32 big-endian, counts itself. APTransport rejects values ≤ 3. |
| Media time value | 8 | i64 big-endian (CMTime value) |
| Media time scale | 4 | u32 big-endian (CMTime timescale; must give a valid CMTime) |
| Sequence | 3 | u24 big-endian; the encoder rejects ≥ 2²⁴ |
| Sealed body | n | ChaCha20-Poly1305 ciphertext of the plain body |
| Tag | 16 | Poly1305 |
| Nonce counter | 8 | u64 little-endian; present when the cryptor is created with its Boolean set |

AEAD parameters (oracle, both records decrypt with libsodium IETF):
- AAD = header bytes 0..11 (media time value and scale). The sequence is *not* authenticated.
- Nonce = `00 00 00 00` followed by the 8 counter bytes. The counter starts at 0 and increments by 1 per record from one cryptor.
- With the Boolean clear, the trailer is omitted. Record 0 still decrypts with a zero counter and later records do not, so the counter is presumably implicit (inferred).

This mirrors the existing AirPlay 2 buffered RTP scheme. There the AAD is RTP header bytes 4..11, and the trailer is tag + 8-byte nonce. `audio_crypto.c` already handles that case.

Plain body:
- A list of extension items. Each item is varint type (≠ 0), varint length, then that many bytes. A varint `0` ends the list (`APSAPAPGetEncodeSize` = extensions + media + 16, i.e. 15 header bytes + 1 terminator).
- The media data follows: one AAC access unit. A record may carry extensions only.
- Varint encoding: big-endian base-128, with the high bit set on every byte except the last. 128 is `81 00`; 2⁶⁴−1 takes 10 bytes.
- Unknown extension types can be skipped by their length. The decoder in AirPlaySupport does exactly that.

Extension items seen in symbol names: TrimAtStart and TrimAtEnd (durations), loudness and SoundCheck info, media kind, and an sbuf tracer. Their type numbers are not mapped yet.

## Still unknown

- **Key.** The SETUP entry `streamConnectionKeyUseStreamEncryptionKey = true` very likely means the type-103 stream key (`shk`) that Fable already receives. Not yet confirmed on a live session.
- **Extension type numbers.** Only TrimAtStart/TrimAtEnd matter for gapless and seek.
- **SETUP reply schema** for `streamConnections`, and the listener/port fields.
- **Media Data Control channel.** Probably a DataStream (`DataStream-Salt` + seed, `DataStream-Input/Output-Encryption-Key`, plist messages with a 64-bit sequence), and the `born`, `magc`, `strt`, `anch`, `srat`, `fshb` and `amsm` payloads. Not touched yet. The same oracle approach applies: `APMediaDataControlServer*` is exported.

## Live check (2026-12-17, iPhone → MacBook solo)

A 90 s `tcpdump` on the Mac (receiver) while Edward played, paused,
seeked, skipped and went back from the iPhone.  `scripts/apap/pcap_apap.py`
reassembles the TCP flows and walks the frames without any key.

Data stream: one TCP connection, iPhone → Mac port 63850, 18.6 MB, kept
open across every pause, seek and track change.
- 26,774 consecutive APAP frames from byte 0. No prefix and no other
  framing. Only the last partial frame is left at the capture's end.
- Timescale **48000** on every frame. The time advances by 1024 per frame.
  AAC frames are 690 bytes median, i.e. about 256 kbit/s.
- **The 8-byte trailer is present**: the in-packet nonce mode.
  `counter == seq - first_seq` on every frame, counter 0 on the first.
- At each event the sequence and the counter jump forward together (by 1 to
  582). Records the sender encoded but dropped before sending still consume
  a counter value, so a receiver must take the nonce from the trailer and
  never count it itself.
- Each discontinuity starts with one or two **marker records of 44 bytes**:
  a 1-byte encrypted body (no media) with a new time base. Audio follows at
  that base plus an offset (33–173 s here; probably the play position).
- The sender bursts ahead. 9–34 s of audio arrives in the first second after
  each event, and 470 s of audio was sent in 52 s, so the receiver's TCP
  window paces it.

Side channels.  Both are TCP connections from the iPhone to ports the Mac
picked:
- **56331.** The Mac writes 506 bytes first and the iPhone answers with 93.
- **56332.** Probably Media Data Control. Every event is the same exchange:
  - iPhone sends 5 messages of 103, 185, 114, 177 and 149 bytes;
  - Mac replies 170, 92, 92, 92 and 258 bytes;
  - marker records go out on the data stream between the 3rd and 4th
    iPhone message;
  - new audio follows right after the 4th.

  The framing on both is HAP-style: a 2-byte LE length, the encrypted
  payload, and a 16-byte tag (e.g. `9f 00` → 159 + 18 = 177 bytes), so the
  keys come from the pairing/DataStream derivation.

Connection order on start (relative to the first audio byte):
- RTSP on 7000 at −1.29 s;
- 56331 at −1.03 s;
- 56332 at −0.04 s;
- data stream at 0.
