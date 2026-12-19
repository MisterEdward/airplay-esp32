#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Check timing ownership on an idle Fable without sending audio or RECORD."""

import json
from pathlib import Path
import socket
import subprocess
import time
import urllib.request

HOST = "192.168.68.104"
BOARD = Path(__file__).with_name("board.sh")
HTTP = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def verify():
    subprocess.run(["sh", str(BOARD), HOST], check=True)


def api(name):
    with HTTP.open(f"http://{HOST}/api/{name}", timeout=5) as response:
        return json.load(response)


def timing_tasks():
    return sorted(t["name"] for t in api("tasks")["tasks"]
                  if t["name"] in ("ptp_clock", "ntp_clock"))


def request(sock, method, seq, headers=""):
    target = "*" if method == "OPTIONS" else f"rtsp://{sock.getsockname()[0]}/1"
    verify()
    sock.sendall((f"{method} {target} RTSP/1.0\r\nCSeq: {seq}\r\n"
                  f"User-Agent: FableHandoffTest/1\r\n{headers}\r\n").encode())
    data = b""
    while b"\r\n\r\n" not in data:
        chunk = sock.recv(2048)
        if not chunk or len(data) > 8192:
            raise RuntimeError("Missing or incomplete RTSP response")
        data += chunk
    if not data.startswith(b"RTSP/1.0 200 "):
        raise RuntimeError(data.split(b"\r\n", 1)[0])


def test_handoff():
    verify()
    status = api("status")
    if (status["arbiter"]["airplay_connected"] or
            status["arbiter"]["airplay_playing"] or
            status["output"]["envelope"] != "silent"):
        raise RuntimeError("Speaker busy")
    if timing_tasks() != ["ptp_clock"]:
        raise RuntimeError("Expected one PTP listener at idle")

    # A remote ID keeps the old task in its reconnect grace period.
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as timing:
        timing.bind(("", 0))
        port = timing.getsockname()[1]
        verify()
        with socket.create_connection((HOST, 7000), timeout=5) as old:
            request(old, "SETUP", 1,
                    "DACP-ID: 000000000000FA81\r\nActive-Remote: 1001\r\n"
                    "Transport: RTP/AVP/UDP;unicast;mode=record;"
                    f"control_port={port};timing_port={port}\r\n")
            time.sleep(0.25)
            running = timing_tasks()
            print("RAOP", running)
            if running != ["ntp_clock"]:
                raise RuntimeError("Expected only NTP during RAOP")
            request(old, "TEARDOWN", 2)
        started = time.monotonic()
        verify()
        with socket.create_connection((HOST, 7000), timeout=5) as new:
            request(new, "OPTIONS", 1)
            elapsed = time.monotonic() - started
            if elapsed >= 3:
                raise RuntimeError("Missed the reconnect grace period")
            for stage in ("first connection", "after grace wake-up"):
                running = timing_tasks()
                print(stage, running, f"{time.monotonic() - started:.2f} s")
                if running != ["ptp_clock"]:
                    raise RuntimeError("First replacement session has no PTP")
                time.sleep(0.6)


if __name__ == "__main__":
    test_handoff()
