#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Recreate the decoder while a realtime ALAC stream is being decoded.

Sends silence only. Needs an idle speaker. Usage: script [seconds]
"""
import socket
import struct
import sys
import threading
import time

from test_raop_handoff import HOST, api, request, verify

SDP = ("v=0\r\no=iTunes 1 0 IN IP4 0.0.0.0\r\ns=iTunes\r\nc=IN IP4 0.0.0.0\r\n"
       "t=0 0\r\nm=audio 0 RTP/AVP 96\r\na=rtpmap:96 AppleLossless\r\n"
       "a=fmtp:96 352 0 16 40 10 14 2 255 0 0 44100\r\n")
# One uncompressed stereo ALAC frame of 352 zero samples, then the end tag.
BITS = "001" + "0" * 16 + "0001" + "0" * (352 * 2 * 16) + "111"
BITS += "0" * (-len(BITS) % 8)
FRAME = int(BITS, 2).to_bytes(len(BITS) // 8, "big")


def announce(sock, seq):
    request(sock, "ANNOUNCE", seq, "Content-Type: application/sdp\r\n"
            f"Content-Length: {len(SDP)}\r\n\r\n" + SDP[:-2])


def transport(sock, seq, port):
    sock.sendall((f"SETUP rtsp://{HOST}/1 RTSP/1.0\r\nCSeq: {seq}\r\n"
                  "Transport: RTP/AVP/UDP;unicast;mode=record;"
                  f"control_port={port};timing_port={port}\r\n\r\n").encode())
    reply = b""
    while b"\r\n\r\n" not in reply:
        reply += sock.recv(2048)
    print(reply.decode().replace("\r\n", " | "))
    return int(reply.split(b"server_port=")[1].split(b";")[0])


def main():
    seconds = float(sys.argv[1]) if len(sys.argv) > 1 else 20
    verify()
    before = api("status")
    if before["arbiter"]["airplay_connected"]:
        raise RuntimeError("Speaker busy")
    stop = threading.Event()
    sent = [0]
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as udp, \
            socket.create_connection((HOST, 7000), timeout=5) as sock:
        udp.bind(("", 0))
        announce(sock, 1)
        port = transport(sock, 2, udp.getsockname()[1])
        request(sock, "RECORD", 3)

        def stream():
            start = time.monotonic()
            while not stop.is_set():
                n = sent[0]
                udp.sendto(struct.pack(">BBHII", 0x80, 0x60, n & 0xFFFF,
                                       n * 352, 1) + FRAME, (HOST, port))
                sent[0] += 1
                time.sleep(max(0, start + sent[0] * 352 / 44100
                               - time.monotonic()))

        thread = threading.Thread(target=stream)
        thread.start()
        count, end = 0, time.monotonic() + seconds
        try:
            while time.monotonic() < end:
                announce(sock, 10 + count)
                count += 1
                time.sleep(0.02)
            timing = api("status")["timing"]
        finally:
            stop.set()
            thread.join()
        request(sock, "TEARDOWN", 9999)
    time.sleep(2)
    after = api("status")
    up = after["firmware"]["uptime_s"] - before["firmware"]["uptime_s"]
    print(f"packets {sent[0]}, decoder recreated {count} times, "
          f"uptime +{up:.0f} s, received {timing['packets_received']}, "
          f"dropped {timing['packets_dropped']}")
    if up < seconds:
        raise RuntimeError("The speaker restarted")
    if timing["packets_received"] < sent[0] / 2:
        raise RuntimeError("The stream did not run: nothing was tested")


if __name__ == "__main__":
    main()
