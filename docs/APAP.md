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
- **Which nonce mode live senders use.** In-packet is expected, as in buffered RTP. A Mac packet capture would show it: the trailer counter is plaintext.
- **Extension type numbers.** Only TrimAtStart/TrimAtEnd matter for gapless and seek.
- **SETUP reply schema** for `streamConnections`, and the listener/port fields.
- **Media Data Control channel.** Probably a DataStream (`DataStream-Salt` + seed, `DataStream-Input/Output-Encryption-Key`, plist messages with a 64-bit sequence), and the `born`, `magc`, `strt`, `anch`, `srat`, `fshb` and `amsm` payloads. Not touched yet. The same oracle approach applies: `APMediaDataControlServer*` is exported.

## Live check without keys

The header and the nonce counter are plaintext, so an iPhone → MacBook solo
session captured on the Mac is enough to confirm the following:
- frame lengths;
- media time and timescale (expect 44100 or 48000, steps of 1024);
- the sequence, incrementing per record;
- the trailer counter, incrementing from 0.

Capturing requires `sudo tcpdump` on the Mac (Edward).
