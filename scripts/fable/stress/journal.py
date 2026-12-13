# SPDX-License-Identifier: GPL-3.0-or-later
"""Read overlapping v2 journal downloads in event time, keeping one copy."""
import re
from pathlib import Path

ANSI = re.compile(r'\x1b\[[0-9;]*m')


def fields(msg):
    return dict(re.findall(r'(\w+)=([^\s]+)', msg))


def load_journal(run):
    run = Path(run)
    paths = sorted(run.glob('journal-*.log')) or [run / 'journal.log']
    seen, events = set(), []
    for path in paths:
        with path.open(errors='replace') as f:
            for line in f:
                line = ANSI.sub('', line).rstrip()
                m = re.match(r'[IWE] \((\d+)\) (\S+): (.*)', line)
                if not m or line in seen:
                    continue
                seen.add(line)
                tag, msg = m[2], m[3]
                # The broadcaster prints queued events up to a poll late.
                at = fields(msg).get('at_ms') if tag == 'audio_v2' else None
                events.append((int(at or m[1]), tag, msg, line[0]))
    return sorted(events, key=lambda e: e[0])
