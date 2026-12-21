# Native lyrics in iPhone Music

Research snapshot, 2026-12-21. The Mac plays Apple Music over AirPlay to
Fable. The iPhone controls Bedroom Speakers from Music. Success means
tapping Lyrics in that remote player shows lines that follow the song,
including after a seek. The web player's LRCLIB view is a separate feature.

## Findings

**Fable on 9cd40e8.** After re-pairing, Edward confirmed transport controls
in iPhone Music. For “Live For Me” by Omar Apollo, the Mac sent no store ID
in the observed metadata. We supplied the [verified song ID](https://music.apple.com/us/song/1702966472)
and availability through the temporary catalog endpoint. The speaker sent
an updated state. The controller subscribed again and requested artwork
and metadata by item ID. Both matched the current item with
`lyrics_available=1`. No request set `includeLyrics`. Edward confirmed the
button stayed gray. See the [earlier tests](FABLE-GUIDE.md#5-how-to-measure-do-this-not-theories) and the
[extended metadata trial](https://github.com/MisterEdward/airplay-esp32/commit/f3eb2ee).
Sending more catalog IDs alone has already been tried.

**Independent hardware evidence.** A [test on AppleTV11,1](https://github.com/basmilius/apple-protocols/blob/d299753eb20dcd3e489086bab4e7dc3ea7bf686b/docs/lyrics-and-animated-artwork.md#L20-L33)
requested lyrics for Ghost's [Satanized](https://music.apple.com/us/song/1796483916).
The response included availability and the song ID in field 104, with
neither text nor URL. The same project [retrieved synchronized TTML from
the catalog separately](https://github.com/basmilius/apple-protocols/blob/d299753eb20dcd3e489086bab4e7dc3ea7bf686b/docs/lyrics-and-animated-artwork.md#L59-L69).
Its [queue reader](https://github.com/basmilius/apple-protocols/blob/3431c380baf37bf41b7369418b0e1e82c907cf5f/packages/devices/src/nowPlaying/nowPlaying.ts#L128-L149)
handles inline text, URL and catalog ID independently. These observations
make catalog resolution plausible. They do not identify the condition
that enables the iPhone button. An absent request for text cannot tell
us whether Music tried to use the catalog. Keep account tokens off Fable.

**Hardware roles matter.** Users describe remote lyrics with a
[HomePod](https://www.reddit.com/r/HomePod/comments/111imrr) and
[Apple TV](https://www.reddit.com/r/AppleMusic/comments/1mr2yls).
A device playing its own catalog queue and a Mac sending audio to a
receiver may expose different capabilities. Fable's local responder
describes the source as a Mac and its output as a HomePod-style speaker.
The native relay simply forwards messages when the sender answers.

## Fork survey

GitHub listed 148 direct forks and four second-level forks of
[rbouteiller/airplay-esp32](https://github.com/rbouteiller/airplay-esp32/forks).
The 343 branches resolved to 211 distinct tips. We checked up to 65 recent
commit headlines per tip (1,861 unique commits), listed the top level
of main, main/rtsp and data/www where present, and searched 107 distinct
C and header files selected by name for RTSP events, handlers, relay,
metadata, Now Playing, MRP and lyrics. Only Edward's
[controller branch](https://github.com/MisterEdward/airplay-esp32/tree/6b56bd048e61809a07fdef274a91926a74966751/main/rtsp)
had lyric matches in this selection. The scan omits other paths, older
history and unpublished work.

| Source | What can be reused |
| --- | --- |
| [luklieb, PR 252](https://github.com/rbouteiller/airplay-esp32/pull/252) | Relays control messages to an active source. Useful for comparing a native response with Fable's local Mac fallback. |
| [emlynmac, PR 228](https://github.com/rbouteiller/airplay-esp32/pull/228) and [mattistraessle-png, PR 226](https://github.com/rbouteiller/airplay-esp32/pull/226) | Home pairing and event-channel playback controls. Neither establishes lyric support. |
| [hsand](https://github.com/hsand/airplay-esp32/blob/8c09b703f0eeba8a29119712b6ec2c4ad1d16306/main/rtsp/rtsp_handlers.c#L920-L933) | Recognizes MediaRemote update types. This branch leaves the extended metadata mode off. |
| [KinDR007](https://github.com/KinDR007/airplay-esp32/blob/a0aef90a57c1d2323c5bacc977b90e104658ee90/main/rtsp/rtsp_handlers.c#L707-L770) | Separate repository outside the fork network. Reference for ingesting nested Now Playing metadata. |

## Fresh connection and item refresh, 2026-12-21

Used Omar Apollo's [Go Away](https://music.apple.com/us/song/1634059076)
because it was already queued on the Mac and showed timed lyrics there.
This kept the same recording and queue across both runs. The Mac streamed
to Bedroom Speakers. In each run the speaker fell back to its local
MediaRemote responder. We supplied the verified catalog hint in RAM
before selecting Bedroom Speakers in Music on iPhone.

| Firmware | What the speaker logged | iPhone Music |
| --- | --- | --- |
| 9cd40e8 | Session 48 had availability set from the first metadata request. Artwork requests matched the current item by ID. | Lyrics stayed disabled. |
| 3b8c542 | Session 11 sent a separate 376-byte UPDATE_CONTENT_ITEM (56) after the first artwork reply. All eight queue requests matched, four for artwork and four for metadata. | Lyrics stayed disabled while playing. Tapping did nothing. The menu recognized the favorite and opened the correct album. |

Neither run logged a queue request with `includeLyrics`. The second
session also received command 58 (PrepareForSetQueue). Its role remains
unknown. The log shows a successful send. It cannot confirm which fields
Music consumed or whether it queried Apple's catalog directly.

The [probe](../main/rtsp/mrp_local.c) sends an update for the same item
without repeating the JPEG. A [reference client](https://github.com/basmilius/apple-protocols/blob/3431c380baf37bf41b7369418b0e1e82c907cf5f/packages/airplay/src/mrp/player.ts#L333-L360)
merges such updates by identifier. The probe requires an explicit positive
catalog hint, a subscription and matching current artwork. Host tests cover
early and late hints. The hardware comparison above used early hints.
The native relay and ordinary playback do not need a catalog hint.
Restored the relay log level to INFO and returned Mac Music to local output.

## Speaker role profiles, 2026-12-21

Firmware e7f4a8a adds a volatile `pod` switch to `/api/debug/seek_mode` for the
local responder only. `pod=0` keeps the Mac profile and is the boot
default. `pod=1` sets `canAccessAppleMusic` and leaves the Mac player
description in place. `pod=2` also describes the speaker as the active
HomePod player. Changing it reconnects only the Music remote. The audio
path and Home pairing stay untouched. Same recording, same Mac to Bedroom
Speakers route, same early catalog hint as above.

| Profile | What the speaker logged | iPhone Music |
| --- | --- | --- |
| `pod=2` (HomePod) | Session 2 got a 380-byte DEVICE_INFO and a catalog item update. Queue requests matched by ID with `lyrics_available=1`. Command 58 again. | Artwork, favorite and progress shown. Lyrics gray at 0:50. |
| `pod=1` (Apple Music capability) | Session 3 got a 532-byte DEVICE_INFO and the same item update. Metadata and artwork requests matched with `lyrics_available=1`. | Lyrics gray at 1:18. |

Neither profile drew a queue request with `includeLyrics`. So the device
class and the advertised Apple Music capability are not enough on their
own. The switch was returned to `pod=0`, Music on the Mac was paused and
its only output is the MacBook again.

## Next experiment

Use the same iPhone and recording with a HomePod or Apple TV that shows
timed lyrics on the **iPhone** while the device plays from its own catalog.
Then stream from the Mac to that device and check the same remote view.
This distinguishes a change in playback role from a difference between
Fable and Apple's receiver. No such reference was available in this test.

If the Mac route works there, compare the active client, player path,
device class, queue capabilities and item fields 24, 44, 54, 55, 76 and
104 against the [Fable encoder](../main/rtsp/mrp_codec.c). Record only
these fields. Keep queue editing disabled until the sender can actually
accept edits. Recheck artwork, transport and seek on any successful build.
