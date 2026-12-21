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

## Next experiment

1. **Check a fresh connection first, without a firmware change.** On the
   Mac play the same catalog edition of “Satanized” as in the Apple TV test.
   Confirm timed lyrics locally. Apply the verified hint for that item
   before selecting Bedroom Speakers on iPhone. Confirm that the very first
   queue response has the ID and availability. Compare with attaching
   first and adding the hint later. Log the UI outcome separately from
   metadata, artwork and lyric requests. Restore logging to INFO.
2. **If a reference player is available**, use the same iPhone and song
   with the reference playing from its own catalog. Then use the Mac as
   sender. Compare the active client and player path, device class, queue
   capabilities, content identifier, service identifier and song IDs.
   Record only these fields. A working reference can distinguish a
   player capability requirement from an item metadata problem.
3. **Isolate how late metadata arrives.** In
   [mrp_local.c](../main/rtsp/mrp_local.c#L309) a changed catalog hint
   publishes SET_STATE (4). Once artwork is delivered, the separate
   UPDATE_CONTENT_ITEM (56) is normally skipped. The
   [encoder](../main/rtsp/mrp_codec.c#L608) requires artwork for 56.
   A [reference client](https://github.com/basmilius/apple-protocols/blob/3431c380baf37bf41b7369418b0e1e82c907cf5f/packages/airplay/src/mrp/player.ts#L333-L360)
   merges item updates by identifier. Test one metadata-only 56 for
   the same identifier, without repeating the cover or changing the
   player identity. This is a hypothesis. The re-subscription already
   delivered fresh state in our test, so a stale cache alone is uncertain.
   Reject stale items after a skip. Verify that art, transport, seeking
   and the native relay still work. Leave queue editing unadvertised.
