#!/usr/bin/env python3
"""Decode the plists test_remote_plist.c wrote and compare them with the shape
Shairport Sync sends on the AirPlay 2 event channel (remote/remote.c)."""
import plistlib
import sys
from pathlib import Path

d = Path(sys.argv[1])
load = lambda n: plistlib.loads((d / f"{n}.bplist").read_bytes())
GROUP = "343F4AF7-9158-4466-AC59-250A1281FFD6"
ARCHIVE = {
    "$version": 100000,
    "$archiver": "NSKeyedArchiver",
    "$top": {"root": plistlib.UID(1)},
    "$objects": [
        "$null",
        {"NS.objects": [plistlib.UID(2)], "$class": plistlib.UID(3)},
        GROUP,
        {"$classname": "NSMutableArray",
         "$classes": ["NSMutableArray", "NSArray", "NSObject"]},
    ],
}
assert load("archive") == ARCHIVE, load("archive")
for n in range(6):
    c = load(f"command{n}")
    params = c.pop("params")
    assert c == {"type": "sendMediaRemoteCommand",
                 "modernMediaRemoteCommand": str(n)}, c
    assert plistlib.loads(
        params.pop("kMRMediaRemoteOptionDestinationDeviceUIDs")) == ARCHIVE
    assert params == {
        "kMRMediaRemoteOptionSendOptionsNumber": 0,
        "kMRMediaRemoteOptionCommandID": "11111111-2222-4333-8444-555555555555",
        "kMRMediaRemoteOptionIsRedirectingCommand": True,
    }, params
for name, position in (("seek0", 0.0), ("seek71", 71.25)):
    seek = load(name)
    expected = load("command0")
    expected["modernMediaRemoteCommand"] = "24"
    expected["params"]["kMRMediaRemoteOptionPlaybackPosition"] = position
    assert seek == expected
    assert isinstance(seek["params"]["kMRMediaRemoteOptionPlaybackPosition"], float)
print("PASS: absolute seek includes a real position, including zero")
for name, v in (("volume0", 0.0), ("volume42", 0.42), ("volume1", 1.0)):
    assert load(name) == {"type": "sendMediaRemoteCommand", "value": "dvlc",
                          "volume": v, "params": {"volume": v}}, load(name)
print("PASS: group archive, 6 MediaRemote commands and 3 volume notifications "
      "decode as Shairport Sync sends them")
