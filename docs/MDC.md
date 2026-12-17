# Media Data Control (MDC) channel

Research notes, 2026-12-17.  Sources:
- macOS 27.2.1 (26B131) `AirPlayReceiver.framework`, disassembled with lldb;
- an in-process oracle (`scripts/apap/mdc_oracle.c`) that runs Apple's own
  `APMediaDataControlServer` on loopback and talks to it with a libsodium
  client;
- a live iPhone → MacBook capture (`docs/APAP.md`, "Live check").

MDC is the control side of Buffered APAP. An iPhone playing to a MacBook
sends start, rate/anchor, flush and cookie commands over it instead of RTSP
`SETRATEANCHORTIME`/`FLUSHBUFFERED`.

## Setup

SETUP stream keys (strings in AirPlayReceiver):
- `streamConnections`, a dictionary keyed by type:
  - `streamConnectionTypeAPAP`
  - `streamConnectionTypeRTP`
  - `streamConnectionTypeRTCP`
  - `streamConnectionTypeAPAT`
  - `streamConnectionTypeMediaDataControl`
- Per connection:
  - `streamConnectionKeyEncryptionSeed` (u64)
  - `streamConnectionKeyUseStreamEncryptionKey`
  - `streamConnectionKeyTransportProtocol` (`QUIC` exists)
  - `streamConnectionKeyQoS`
  - `streamConnectionKeyNetworkInfo`
  - `streamConnectionKeyIPAddress`, `streamConnectionKeyMACAddress`
  - `streamConnectionKeyInterfaceType`, `streamConnectionKeyMulticastInterfaceType`
- `streamConnectionKeyPort` in the reply.
- Top level: `streamConnectionID`, `supportsDynamicStreamID`.

The exact SETUP reply schema is still unverified.

The receiver listens on an ephemeral TCP port and the sender connects. In the
capture: RTSP, then the 56331 channel, then MDC on 56332 about 40 ms before
the APAP data connection.

## Keys (`_GetDataStreamSecurityKeys`, confirmed by disassembly)

```
salt = sprintf("%s%llu", "DataStream-Salt", seed)      // decimal seed
out  = HKDF(ikm, salt, "DataStream-Output-Encryption-Key", 32)  // required
in   = HKDF(ikm, salt, "DataStream-Input-Encryption-Key", 32)   // optional
```

Inputs:
- `ikm` comes from the session's key holder (the pairing secret).
- `seed` is `streamConnectionKeyEncryptionSeed`.
- The derive goes through the key holder's vtable. HKDF-SHA512 is assumed,
  as in every other AirPlay 2 derivation.

The buffered hose passes the required key as `MDC::EncryptionReadKey` and the
optional one as `MDC::EncryptionWriteKey`, falling back to the read key when it
is absent. So the receiver **reads with the Output key and writes with the
Input key**, which matches pyatv's DataStream channel (the sender writes with
Output).

Still to confirm on a device:
- the ikm length for transient pairing (32 or 64 bytes of the SRP key);
- SHA512.

## Transport framing (confirmed by oracle)

HAP-style framing, the same as the HAP control channel:
- Each block is: u16 LE plaintext length n (at most 1024), n ciphertext
  bytes, then a 16-byte Poly1305 tag.
- ChaCha20-Poly1305 IETF.
- AAD is the 2 length bytes.
- The nonce is 4 zero bytes followed by a u64 LE block counter, starting at
  0, one counter per direction.

The oracle encrypted a request with the read key. Apple's server decrypted it
and delivered it to the delegate. Its reply decrypted with the write key.

## Message (confirmed by oracle)

32-byte big-endian header, then a binary plist dictionary:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 4 | total length, header included |
| 4 | 4 | kind: `sync` (wants a reply), `asyn` (no reply), `rply` |
| 8 | 8 | u64 parameter, passed to the handler and set by the replier |
| 16 | 4 | command FourCC (0 in replies) |
| 20 | 8 | request id. Echoed in the reply; `asyn` has none |
| 28 | 4 | status (OSStatus) in replies, 0 in requests |

An empty-dictionary reply is 32 + 42 = 74 bytes, or 92 bytes on the wire.
That is exactly the size of the Mac's repeated 92-byte replies in the
capture.

The server also raises a local `born` request (no id, empty dictionary) when
the sender connects. The buffered hose answers it by sending
`isMulticastReady` to the sender.

## Commands handled by the buffered-audio receiver

From the switch in `audioSessionBufferedHose_handleMediaDataControlRequest`.
Dictionary keys come from the same function; the key-to-command mapping is
by code position, so a few entries are best-effort.

| FourCC | Meaning | Keys |
|---|---|---|
| `strt` | set rate (start/stop) | `rate`, `rtpTime`, `mediaTimeValue/Scale` |
| `srat` | set rate and anchor time | `rate`, `rtpTime`, `mediaTimeValue/Scale`, `networkTimeSecs/Frac/TimelineID/Flags`, `firstAudibleRTPTime`, `firstAudibleMediaTimeValue/Scale` |
| `anch` | get the receiver's anchor (reply) | reply: `rtpTime`, `mediaTime*`, `networkTime*`, `renderStartNetworkTime*`, `firstAvailableSampleTS`, `firstAvailableMediaTime*`, `status` |
| `fshb` | flush buffered | `flushFromSeq/TS/MediaTimeValue/Scale`, `flushUntilSeq/TS/MediaTimeValue/Scale` |
| `magc` | set a magic cookie (ASC) by id | `magicCookieID`, `magicCookie` |
| `magb`, `borm`, `smfr`, `strs`, `upcj` | not mapped | |
| `smgi` | set multicast group info | |
| `smfs` | mute for stream | `MuteForStream` |
| `amsm` | audio mode | `audioMode` |
| `apvf` | apply volume fade | `fadeType`, `fadeDuration` |
| `mata` | Atmos playback | `matAtmosPlaybackEnabled` |
| `uppr`, `upck` | FairPlay PKD protector/cryptor key | `appCertificate`, `protocolVersionList`, `cryptorID`, `pkdEncryptionKey` |
| `trcc` | trigger diagnostics capture | `enableNANDataSessionIssueReport`, `reportIssue` |

## Live traffic, read with the above

Every pause, seek and skip was the same exchange of 5 `sync` requests:
- iPhone: plaintext 85, 167, 96, 159 and 131 bytes, so plists of 53, 135,
  64, 127 and 99 bytes;
- Mac replies: plists of 120, 42, 42, 42 and 208 bytes.

The three 42-byte replies are empty dictionaries. The 120- and 208-byte
replies carry data, most likely anchor/status (`anch` returns about ten
time fields).

The APAP marker records go out between requests 3 and 4, and new audio
follows request 4.

## What this means for Fable

MDC is the protocol half of what MacBook does faster than Fable on iPhone
solo starts. To use it Fable would need:
- the `streamConnections` SETUP path and a listener;
- this framing, which is small;
- a `strt`/`srat`/`anch`/`fshb`/`magc` state machine on top of the existing
  buffered engine.

The anchor and flush semantics map onto what the engine already does for
`SETRATEANCHORTIME` and `FLUSHBUFFERED`, plus media-time fields.

Unknown before writing code:
- the exact SETUP request/reply for MDC;
- the payloads of the 5 live messages (decrypting them needs the session
  keys, which only a receiver of ours would have);
- the remaining FourCCs;
- whether the sender switches to APAP+MDC only for receivers that advertise
  the full HomePod-like feature set.
