"""Check the relay wire format against Python's independent decoder."""
import plistlib
import re
import subprocess
import sys
from pathlib import Path

binary = plistlib.FMT_BINARY
program = sys.argv[1]

def remote(*args):
    return plistlib.loads(subprocess.check_output([program, *map(str, args)]))

# MediaRemote relay (Shairport Sync's mrp_relay.c): the {params: {data}}
# body around a relayed message, at sizes that need 1-, 2- and 4-byte
# lengths, the session request and the empty answer.
def pattern(n):
    return bytes((i * 7 + 3) & 0xFF for i in range(n))

for size in (1, 14, 15, 255, 256, 65535, 65536, 70000):
    assert remote("data", size) == {"params": {"data": pattern(size)}}
assert remote("create", 7, "6A1E0F2C-0000-4000-8000-000000000020") == {
    "type": "remoteConrolSessionCreate", "streamID": 7,
    "clientTypeUUID": "1910A70F-DBC0-4242-AF95-115DB30604E1",
    "clientUUID": "6A1E0F2C-0000-4000-8000-000000000020",
}
assert remote("empty") == {}
# rtsp_relay.c builds the session request into RELAY_CREATE_MAX bytes.
relay_c = Path("main/rtsp/rtsp_relay.c").read_text()
create_max = int(re.search(r"#define RELAY_CREATE_MAX\s+(\d+)",
                           relay_c).group(1))
longest = subprocess.run(
    [program, "create", str(2**32 - 1),
     "6A1E0F2C-0000-4000-8000-000000000020"],
    check=True, stdout=subprocess.PIPE).stdout
assert len(longest) <= create_max, (len(longest), create_max)

def extract(body):
    result = subprocess.run([program, "extract"],
                            input=body, check=True, stdout=subprocess.PIPE)
    return result.stdout.decode().strip()

blob = pattern(300)
sent = {"params": {"data": blob}, "type": "x"}
assert extract(plistlib.dumps(sent, fmt=binary)) == blob.hex()
assert extract(plistlib.dumps({"params": {"data": b""}},
                              fmt=binary)) == ""
assert extract(plistlib.dumps({"data": blob}, fmt=binary)) == "-"
assert extract(plistlib.dumps({"params": {"data": "text"}},
                              fmt=binary)) == "-"
assert extract(plistlib.dumps({"params": [blob]}, fmt=binary)) == "-"
whole = plistlib.dumps(sent, fmt=binary)
for cut in range(len(whole)):
    assert extract(whole[:cut]) == "-", cut
print("PASS: relay {params: {data}} bodies up to 70000 bytes, session "
      "request and empty answer; params.data read in place, every "
      "truncation refused")
