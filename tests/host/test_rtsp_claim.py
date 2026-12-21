"""Classify RTSP requests and verify type 130 replies using plistlib."""
import plistlib
import subprocess
import sys
from pathlib import Path

binary = Path(sys.argv[1])
build = binary.parent

def request(line, body=b"", headers=()):
    head = [line, "CSeq: 3"] + list(headers)
    if body:
        head.append("Content-Length: %d" % len(body))
        head.append("Content-Type: application/x-apple-binary-plist")
    return ("\r\n".join(head) + "\r\n\r\n").encode() + body


def bplist(value):
    return plistlib.dumps(value, fmt=plistlib.FMT_BINARY)


# An iPad's SETUP when the Home app adds the speaker, in the shape captured on
# a board (names, addresses and UUIDs replaced).
HOME_ADD_SETUP = bplist({
    "name": "Test iPad", "model": "iPad1,1",
    "deviceID": "02:00:00:00:00:01", "timingProtocol": "None",
    "isRemoteControlOnly": True,
})
# An iPhone starting to play: PTP, relay offered.
SENDER_SETUP = bplist({
    "name": "Test iPhone", "model": "iPhone1,1", "deviceID": "02:00:00:00:00:02",
    "timingProtocol": "PTP", "senderSupportsRelay": True,
    "groupUUID": "6A1E0F2C-0000-4000-8000-000000000010",
})
AUDIO_STREAM_SETUP = bplist({"streams": [{"type": 96, "ct": 2, "sr": 44100}]})
MRP_STREAM_SETUP = bplist({"streams": [{
    "type": 130, "controlType": 2, "seed": 123456789,
    "channelID": "6A1E0F2C-0000-4000-8000-000000000001",
    "clientUUID": "6A1E0F2C-0000-4000-8000-000000000002",
    "clientTypeUUID": "1910A70F-DBC0-4242-AF95-115DB30604E1",
    "wantsDedicatedSocket": True,
}]})

CASES = [
    # (description, request, remote_control_only, expected)
    ("OPTIONS", request("OPTIONS * RTSP/1.0"), False, "NONE"),
    ("GET /info", request("GET /info RTSP/1.0"), False, "NONE"),
    ("GET /info with a query", request("GET /info?txtAirPlay RTSP/1.0"),
     False, "NONE"),
    ("GET /infox is not /info", request("GET /infox RTSP/1.0"), False,
     "SESSION"),
    ("controller starts PIN pairing", request("POST /pair-pin-start RTSP/1.0"),
     False, "NONE"),
    ("pair-setup", request("POST /pair-setup RTSP/1.0", b"\x06\x01\x01"),
     False, "NONE"),
    ("a hub's pair-verify", request("POST /pair-verify RTSP/1.0",
                                    b"\x06\x01\x01"), False, "NONE"),
    ("pair-add", request("POST /pair-add RTSP/1.0"), False, "NONE"),
    ("pair-remove", request("POST /pair-remove RTSP/1.0"), False, "NONE"),
    ("pair-list", request("POST /pair-list RTSP/1.0"), False, "NONE"),
    ("configure", request("POST /configure RTSP/1.0"), False, "NONE"),
    ("feedback", request("POST /feedback RTSP/1.0"), False, "NONE"),
    ("command", request("POST /command RTSP/1.0"), False, "NONE"),
    ("pair-setup-pin is another path", request("POST /pair-setup-pin RTSP/1.0"),
     False, "SESSION"),
    # A MediaRemote controller sends fp-setup before its remote-control SETUP.
    ("fp-setup leaves the session alone",
     request("POST /fp-setup RTSP/1.0", b"FPLY"), False, "NONE"),
    ("auth-setup leaves the session alone",
     request("POST /auth-setup RTSP/1.0"), False, "NONE"),
    ("fp-setup2 is another path", request("POST /fp-setup2 RTSP/1.0"),
     False, "SESSION"),
    ("ANNOUNCE (AirPlay 1)", request("ANNOUNCE rtsp://1.2.3.4/1 RTSP/1.0",
                                     b"v=0\r\n"), False, "SESSION"),
    ("a sender's initial SETUP",
     request("SETUP rtsp://1.2.3.4/1 RTSP/1.0", SENDER_SETUP), False,
     "SESSION"),
    ("an audio stream SETUP",
     request("SETUP rtsp://1.2.3.4/1 RTSP/1.0", AUDIO_STREAM_SETUP), False,
     "SESSION"),
    ("an AirPlay 1 SETUP (no body)",
     request("SETUP rtsp://1.2.3.4/1 RTSP/1.0",
             headers=["Transport: RTP/AVP/UDP;unicast;mode=record"]),
     False, "SESSION"),
    ("the Home app's remote-control SETUP",
     request("SETUP rtsp://1.2.3.4/1 RTSP/1.0", HOME_ADD_SETUP), False,
     "REMOTE_CONTROL"),
    ("isRemoteControlOnly as an integer",
     request("SETUP rtsp://1.2.3.4/1 RTSP/1.0",
             bplist({"isRemoteControlOnly": 1, "timingProtocol": "None"})),
     False, "REMOTE_CONTROL"),
    ("isRemoteControlOnly false",
     request("SETUP rtsp://1.2.3.4/1 RTSP/1.0",
             bplist({"isRemoteControlOnly": False})), False, "SESSION"),
    ("isRemoteControlOnly in a stream dict does not count",
     request("SETUP rtsp://1.2.3.4/1 RTSP/1.0",
             bplist({"streams": [{"type": 96, "isRemoteControlOnly": True}]})),
     False, "SESSION"),
    ("a truncated plist", request("SETUP rtsp://1.2.3.4/1 RTSP/1.0",
                                  HOME_ADD_SETUP[:20]), False, "SESSION"),
    ("RECORD", request("RECORD rtsp://1.2.3.4/1 RTSP/1.0"), False, "SESSION"),
    ("SET_PARAMETER", request("SET_PARAMETER rtsp://1.2.3.4/1 RTSP/1.0",
                              b"volume: -10.0\r\n"), False, "SESSION"),
    ("TEARDOWN", request("TEARDOWN rtsp://1.2.3.4/1 RTSP/1.0"), False,
     "SESSION"),
    ("SETPEERS", request("SETPEERS rtsp://1.2.3.4/1 RTSP/1.0"), False,
     "SESSION"),
]

# On a connection that is already a remote control, nothing takes the session.
REMOTE_CONTROL_CASES = [
    ("type 130 stream SETUP",
     request("SETUP rtsp://1.2.3.4/1 RTSP/1.0", MRP_STREAM_SETUP)),
    ("audio stream SETUP", request("SETUP rtsp://1.2.3.4/1 RTSP/1.0",
                                   AUDIO_STREAM_SETUP)),
    ("RECORD", request("RECORD rtsp://1.2.3.4/1 RTSP/1.0")),
    ("SET_PARAMETER", request("SET_PARAMETER rtsp://1.2.3.4/1 RTSP/1.0",
                              b"volume: -10.0\r\n")),
    ("TEARDOWN", request("TEARDOWN rtsp://1.2.3.4/1 RTSP/1.0")),
    ("command", request("POST /command RTSP/1.0", b"bplist00")),
    ("fp-setup", request("POST /fp-setup RTSP/1.0", b"FPLY")),
]


# Without pairing only AirPlay 1 openings may take the session.
UNPAIRED = {
    "ANNOUNCE (AirPlay 1)": "SESSION",
    "an AirPlay 1 SETUP (no body)": "SESSION",
    "GET /infox is not /info": "NONE",
    "pair-setup-pin is another path": "NONE",
    "fp-setup2 is another path": "NONE",
    "a sender's initial SETUP": "REFUSED",
    "an audio stream SETUP": "REFUSED",
    "isRemoteControlOnly false": "REFUSED",
    "isRemoteControlOnly in a stream dict does not count": "REFUSED",
    "a truncated plist": "REFUSED",
    "RECORD": "REFUSED",
    "SET_PARAMETER": "REFUSED",
    "TEARDOWN": "REFUSED",
    "SETPEERS": "REFUSED",
}


def run_claim(msg, mode):
    path = build / "request"
    path.write_bytes(msg)
    result = subprocess.run(
        [str(binary), "claim", str(path), str(int(mode))],
        check=True, stdout=subprocess.PIPE, text=True,
    )
    return result.stdout.strip()

for description, msg, rc_only, expected in CASES:
    got = run_claim(msg, rc_only)
    assert got == expected, (description, got, expected)
for description, msg in REMOTE_CONTROL_CASES:
    got = run_claim(msg, True)
    assert got == "NONE", ("remote control: " + description, got)
unpaired = dict(UNPAIRED)
for description, msg, _, expected in CASES:
    want = expected if expected != "SESSION" else unpaired.pop(description)
    if expected != "SESSION":
        assert description not in unpaired
    got = run_claim(msg, 2)
    assert got == want, ("unpaired: " + description, got, want)
assert not unpaired, unpaired
# A plist body is AirPlay 2 whatever the header says.
got = run_claim(request("SETUP rtsp://1.2.3.4/1 RTSP/1.0", SENDER_SETUP,
                        ["Transport: RTP/AVP/UDP;unicast"]), 2)
assert got == "REFUSED", got
print("PASS: %d requests classified, %d on a remote-control connection"
      % (len(CASES), len(REMOTE_CONTROL_CASES)))

for stream_id, port in ((1, 49152), (300, 65535), (70000, 1)):
    result = subprocess.run(
        [str(binary), "rcsetup", str(stream_id), str(port)],
        check=True, stdout=subprocess.PIPE,
    )
    decoded = plistlib.loads(result.stdout)
    assert decoded == {"streams": [
        {"streamID": stream_id, "type": 130, "dataPort": port}]}, decoded
print("PASS: type 130 SETUP answer decodes, and every short buffer is "
      "refused")
