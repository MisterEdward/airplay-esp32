#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Test the incremental firmware stamp in an isolated temporary repo."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'scripts'))
from firmware_id import revision, write_header

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)

    def git(*args):
        return subprocess.check_output(['git', *args], cwd=root, text=True).strip()

    git('init', '-q')
    assert revision(root) == 'unknown'
    (root / 'main').mkdir()
    src = root / 'main' / 'source.c'
    src.write_text('v1')
    git('add', 'main')
    git('-c', 'user.name=Test', '-c', 'user.email=test@example.org',
        '-c', 'commit.gpgsign=false', 'commit', '-qm',
        'Test fixture\n\nCo-Authored-By: Claude Opus 5.5 <noreply@anthropic.com>')
    head = git('rev-parse', '--short', 'HEAD')
    assert revision(root / 'main') == 'unknown'
    (root / 'notes.md').touch()
    assert revision(root) == head
    header = root / 'out' / 'fable_revision.h'
    with patch.dict(os.environ, SOURCE_DATE_EPOCH='946684800'):
        write_header(root, header)
    assert '2000-01-01T00:00:00Z' in header.read_text()
    assert f'"{head}"' in header.read_text()
    extra = root / 'main' / 'extra.c'
    extra.touch()
    assert revision(root) == head + '-dirty'
    extra.unlink()
    src.write_text('v2')
    assert revision(root) == head + '-dirty'
    git('add', 'main')
    write_header(root, header)
    assert f'"{head}-dirty"' in header.read_text()
print('Firmware identity tests passed')
