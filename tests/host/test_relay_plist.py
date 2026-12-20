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


def npi(fields, policy="update", cmd="updateMRNowPlayingInfo"):
    values = {"kMRMediaRemoteNowPlayingInfo" + k: v for k, v in fields.items()}
    packet = {"type": cmd, "params": {"type": "npi-text",
              "mergePolicy": policy, "params": values}}
    return subprocess.run([program, "npi"], stdout=subprocess.PIPE,
                          input=plistlib.dumps(packet, fmt=binary))


full = npi(dict(Title="Piesă 🎶", Artist="Apple", Album="Test", Duration=210,
                ElapsedTime=10.625, iTunesStoreIdentifier=1234,
                iTunesStoreSubscriptionAdamIdentifier=5678,
                ArtistiTunesStoreAdamIdentifier=12, AlbumiTunesStoreAdamIdentifier=21,
                LyricsAvailable=True, ArtworkData=b"x" * 70000), "replace")
assert full.returncode == 0
assert full.stdout.decode() == "Piesă 🎶|Apple|Test|1|1|10.625|210.000|1234|5678|12|21|70000|1|1"
assert npi(dict(ElapsedTime=0)).stdout.startswith(b"|||0|1|0.000|")
assert npi(dict(ElapsedTime=float("nan"))).stdout.startswith(b"|||0|0|0.000|")
assert npi(dict(ElapsedTime=-1)).stdout.startswith(b"|||0|0|0.000|")
assert npi(dict(Title="x" * 62 + "🎶")).stdout.startswith(b"x" * 62 + b"|")
assert npi({}, cmd="updateMRSupportedCommands").returncode == 2
print("PASS: Now Playing full, partial, timing, Unicode and large cover")
