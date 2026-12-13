#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Check the Mac's neighbour table and the board before a test.
set -eu
ip=${1:-192.168.68.104}
[ "$ip" = 192.168.68.104 ] || { echo "Unexpected IP $ip" >&2; exit 1; }
ping -c 1 -t 2 "$ip" >/dev/null 2>&1 || true
arp -n "$ip" | grep -iq ' at a4:cb:8f:f8:2f:14 ' || {
  echo "Wrong or missing MAC for $ip" >&2; exit 1
}
curl -fsS -m 8 "http://$ip/api/system/info" | python3 -c '
import json, sys
if json.load(sys.stdin)["info"]["mac"].lower() != "a4:cb:8f:f8:2f:14":
    sys.exit("Unexpected speaker MAC")'
