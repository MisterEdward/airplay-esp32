#!/usr/bin/env python3
"""Engine v2: timestamped signed errors in us, heap and complete events.

usage: playout.py RUN_DIR -> JSON. Each point holds journal ms, raw us,
buffered blocks, filtered us, cumulative concealed samples and hole blocks
in this epoch, clock domain, drift ppm, trims/s and correction steps.
"""
import json
import re
import sys
from pathlib import Path

from journal import fields, load_journal


def series(run):
    pts, heap, gaps, seeks, jumps = [], [], [], [], []
    start = None
    clock = Path(run) / 'clock.tsv'
    if clock.exists():
        stamps = [int(x[4:]) for row in clock.read_text().splitlines()
                  if (x := row.split('\t')[-1]).startswith('log=')]
        if stamps:
            start = min(stamps)
    for t, tag, msg, _ in load_journal(run):
        if start is not None and t < start:
            continue
        if tag == 'audio_v2' and msg.startswith('playout:'):
            v = fields(msg)
            try:
                pts.append([t, round(1000 * float(v['raw'])), int(v['buffered']),
                            round(1000 * float(v['filt'])), int(v['concealed']),
                            int(v['holes']), v.get('domain', 'unknown'),
                            int(v['drift']), int(v['trims'].split('/')[0]),
                            int(v['steps'])])
            except (KeyError, ValueError):
                continue  # a journal chunk can start/end inside a line
        elif tag == 'audio_v2' and msg.startswith('dropout:'):
            gaps.append(dict(fields(msg), edge=msg.split()[1]))
        elif tag == 'audio_v2' and msg.startswith('seek:'):
            seeks.append(fields(msg))
        elif msg.startswith('ptp_jump:'):
            jumps.append(dict(fields(msg), at_ms=t))
        m = re.search(r'[Ff]ree heap:? (\d+) DRAM \(largest block (\d+)\)', msg)
        if m:
            heap.append([t, int(m[1]), int(m[2])])
    return dict(playout=pts, heap=heap, dropouts=gaps, seeks=seeks, jumps=jumps)


if __name__ == '__main__':
    json.dump(series(sys.argv[1]), sys.stdout)
