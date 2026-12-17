#!/usr/bin/env python3
"""Find Buffered APAP records in a tcpdump capture.

Reassembles every TCP flow (stdlib only, classic pcap, Ethernet or BSD
loopback/null link types) and scans each direction for a chain of APAP
frames: u32 BE length (including itself), 15-byte plaintext header
(i64 time, u32 scale, u24 seq), ciphertext, 16-byte tag and, when present,
an 8-byte little-endian nonce counter.  Nothing is decrypted: the header
and the counter trailer are plaintext, so the framing can be checked
without the session key.

Usage: pcap_apap.py capture.pcap [--dump N] [--csv out.csv]
"""
import argparse
import csv
import struct
import sys
from collections import defaultdict

HDR = 15
TAG = 16
CTR = 8
MIN_FRAME = 4 + HDR + TAG  # empty body, no trailer
MAX_FRAME = 1 << 20
SCALES = {44100, 48000, 96000, 88200, 32000, 24000, 22050, 16000}


def read_pcap(path):
    with open(path, 'rb') as f:
        data = f.read()
    magic = data[:4]
    if magic in (b'\xd4\xc3\xb2\xa1', b'\x4d\x3c\xb2\xa1'):
        end = '<'
    elif magic in (b'\xa1\xb2\xc3\xd4', b'\xa1\xb2\x3c\x4d'):
        end = '>'
    else:
        sys.exit('not a classic pcap file (pcapng is not supported)')
    nano = magic in (b'\x4d\x3c\xb2\xa1', b'\xa1\xb2\x3c\x4d')
    linktype = struct.unpack(end + 'I', data[20:24])[0]
    off = 24
    while off + 16 <= len(data):
        sec, frac, caplen, _ = struct.unpack(end + 'IIII', data[off:off + 16])
        off += 16
        pkt = data[off:off + caplen]
        off += caplen
        yield sec + frac / (1e9 if nano else 1e6), linktype, pkt


def ip_payload(linktype, pkt):
    if linktype == 1:  # Ethernet
        eth = struct.unpack('!H', pkt[12:14])[0]
        p = 14
        while eth == 0x8100:
            eth = struct.unpack('!H', pkt[p + 2:p + 4])[0]
            p += 4
        return eth, pkt[p:]
    if linktype in (0, 108):  # BSD null / loop
        fam = struct.unpack('<I' if linktype == 0 else '!I', pkt[:4])[0]
        return (0x0800 if fam == 2 else 0x86DD), pkt[4:]
    if linktype == 101:  # raw IP
        return (0x0800 if pkt[0] >> 4 == 4 else 0x86DD), pkt
    return None, None


def tcp_segments(path):
    for ts, lt, pkt in read_pcap(path):
        eth, ip = ip_payload(lt, pkt)
        if eth == 0x0800 and len(ip) >= 20:
            ihl = (ip[0] & 15) * 4
            if ip[9] != 6:
                continue
            total = struct.unpack('!H', ip[2:4])[0]
            src, dst = ip[12:16], ip[16:20]
            src = '.'.join(map(str, src))
            dst = '.'.join(map(str, dst))
            tcp = ip[ihl:total] if total else ip[ihl:]
        elif eth == 0x86DD and len(ip) >= 40:
            if ip[6] != 6:  # extension headers are not handled
                continue
            plen = struct.unpack('!H', ip[4:6])[0]
            src = ip[8:24].hex()
            dst = ip[24:40].hex()
            tcp = ip[40:40 + plen]
        else:
            continue
        if len(tcp) < 20:
            continue
        sport, dport, seq = struct.unpack('!HHI', tcp[:8])
        doff = (tcp[12] >> 4) * 4
        flags = tcp[13]
        yield ts, (src, sport, dst, dport), seq, flags, tcp[doff:]


def reassemble(path):
    """Return {flow: (first_ts, bytes, gaps)} per direction."""
    segs = defaultdict(list)
    isn = {}
    first = {}
    for ts, flow, seq, flags, payload in tcp_segments(path):
        first.setdefault(flow, ts)
        if flags & 0x02:  # SYN consumes one sequence number
            isn[flow] = (seq + 1) & 0xffffffff
        if payload:
            segs[flow].append((seq, payload, ts))
    flows = {}
    for flow, items in segs.items():
        base = isn.get(flow, min(s for s, _, _ in items))
        rel = sorted((((s - base) & 0xffffffff), p, t) for s, p, t in items)
        buf = bytearray()
        times = []  # (offset, ts) of first arrival of each new byte run
        gaps = 0
        for off, p, t in rel:
            if off > len(buf):
                gaps += 1
                buf.extend(b'\0' * (off - len(buf)))
            new = off + len(p) - len(buf)
            if new > 0:
                times.append((len(buf), t))
                buf.extend(p[len(p) - new:])
        flows[flow] = (first[flow], bytes(buf), gaps, times)
    return flows


def parse_header(b, o):
    length = struct.unpack('!I', b[o:o + 4])[0]
    tv, ts = struct.unpack('!qI', b[o + 4:o + 16])
    seq = int.from_bytes(b[o + 16:o + 19], 'big')
    return length, tv, ts, seq


def chain_from(b, start, trailer):
    out = []
    o = start
    while o + MIN_FRAME <= len(b):
        length, tv, ts, seq = parse_header(b, o)
        if length < MIN_FRAME + (CTR if trailer else 0) or length > MAX_FRAME:
            break
        if o + length > len(b):
            break
        if ts not in SCALES:
            break
        ctr = None
        if trailer:
            ctr = struct.unpack('<Q', b[o + length - CTR:o + length])[0]
        out.append((o, length, tv, ts, seq, ctr))
        o += length
    return out


def score(chain):
    if len(chain) < 3:
        return 0
    ok = 0
    for a, c in zip(chain, chain[1:]):
        seq_ok = c[4] == (a[4] + 1) & 0xffffff
        ctr_ok = a[5] is None or c[5] == a[5] + 1
        ok += seq_ok and ctr_ok
    return ok


def find_chain(b, scan_limit=1 << 16):
    best = (0, None, None)
    for start in range(min(len(b) - MIN_FRAME, scan_limit)):
        if start < 0:
            break
        length = struct.unpack('!I', b[start:start + 4])[0]
        if not MIN_FRAME <= length <= MAX_FRAME:
            continue
        ts = struct.unpack('!I', b[start + 12:start + 16])[0]
        if ts not in SCALES:
            continue
        for trailer in (True, False):
            ch = chain_from(b, start, trailer)
            s = score(ch)
            if s > best[0]:
                best = (s, start, trailer)
        if best[0] >= 8:
            break
    return best


def ts_at(times, off):
    t = None
    for o, ts in times:
        if o > off:
            break
        t = ts
    return t


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('pcap')
    ap.add_argument('--dump', type=int, default=8)
    ap.add_argument('--csv')
    args = ap.parse_args()
    flows = reassemble(args.pcap)
    print(f'{len(flows)} TCP directions with payload')
    found = False
    for flow, (t0, b, gaps, times) in sorted(flows.items(),
                                             key=lambda x: -len(x[1][1])):
        s, start, trailer = find_chain(b)
        tag = ''
        if s:
            tag = f'  APAP? score={s} start={start} trailer={trailer}'
        print(f'{flow[0]}:{flow[1]} -> {flow[2]}:{flow[3]} '
              f'{len(b)} bytes, {gaps} gaps{tag}')
        if not s or s < 3:
            continue
        found = True
        ch = chain_from(b, start, trailer)
        tail = len(b) - (ch[-1][0] + ch[-1][1])
        seq_breaks = sum(1 for a, c in zip(ch, ch[1:])
                         if c[4] != (a[4] + 1) & 0xffffff)
        ctr_breaks = sum(1 for a, c in zip(ch, ch[1:])
                         if a[5] is not None and c[5] != a[5] + 1)
        tv_steps = defaultdict(int)
        for a, c in zip(ch, ch[1:]):
            tv_steps[c[2] - a[2]] += 1
        lens = sorted(x[1] for x in ch)
        print(f'  prefix before first frame: {start} bytes '
              f'{b[:min(start, 32)].hex()}')
        print(f'  frames {len(ch)}, unparsed tail {tail} bytes, '
              f'seq breaks {seq_breaks}, counter breaks {ctr_breaks}')
        print(f'  scales {sorted(set(x[3] for x in ch))}, '
              f'time steps {dict(sorted(tv_steps.items())[:6])}')
        print(f'  frame length min/median/max '
              f'{lens[0]}/{lens[len(lens) // 2]}/{lens[-1]}')
        print(f'  first seq 0x{ch[0][4]:06x}, first counter {ch[0][5]}, '
              f'first time {ch[0][2]}/{ch[0][3]}')
        for o, length, tv, sc, seq, ctr in ch[:args.dump]:
            print(f'    @{o:<8} len {length:<6} time {tv}/{sc} '
                  f'seq 0x{seq:06x} ctr {ctr} '
                  f'hdr {b[o + 4:o + 19].hex()}')
        if args.csv:
            with open(args.csv, 'w', newline='') as f:
                w = csv.writer(f)
                w.writerow(['offset', 'arrival', 'length', 'time', 'scale',
                            'seq', 'counter'])
                for o, length, tv, sc, seq, ctr in ch:
                    w.writerow([o, ts_at(times, o), length, tv, sc, seq, ctr])
    if not found:
        print('no APAP chain found')
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
