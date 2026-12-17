# Buffered APAP on the Fable probe branch

The volatile profile 4 pairs the existing TXT fex with the same featuresEx
string in /info. Profile 0 is the boot default. Reopen the AirPlay picker
after a profile change. A selected session keeps its negotiated framing
until teardown. Never change capabilities to switch transports midstream.

- Accept the observed single type-103 AAC-LC stream over APAP + MDC. Reply
  with dedicated TCP ports under streamConnections. Keep RTP + MDC available.
- Read big-endian lengths including the prefix. Authenticate the record with
  the stream key, first 12 header bytes and trailing counter before processing
  the extension list or changing seek state. Ignore extension-only markers.
- Convert CMTime to the engine sample grid at the negotiated sample rate.
  For strt, return a receiver-chosen PTP anchor with 120 ms of initial lead.
  This is a conservative test value. For srat, use the sender anchor unchanged.
  An anch request reads back the anchor. An immediate fshb resets the epoch
  and uses the sequence gate. Deferred ranges use the existing track policy.
- Fixed stereo LC only. The decoder wraps raw access units with ADTS.
  Midstream magic cookie changes, trim semantics, multi-stream transports and
  group transitions need more work or validation. No timing defaults changed.

Run `sh tests/host/run.sh` and `sh tests/host/apap_sodium.sh` before hardware.
The latter requires a host libsodium build. The sealed vectors and wire codec
come from local research branch research/apap-decoder. See docs/APAP.md and
docs/MDC.md on that branch for the original oracle observations.
