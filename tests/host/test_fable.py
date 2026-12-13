#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the Mac parsers with a delayed, repeated journal snapshot."""
import contextlib
import io
from pathlib import Path
import sys
import tempfile

scripts = Path(__file__).resolve().parents[2] / "scripts" / "fable"
sys.path[:0] = [str(scripts), str(scripts / "stress")]
from journal import load_journal
from plans import MAC, groupseek
from playout import series
from seeksummary import summary
from sstart import analyze
from watch import timing_row

plan = groupseek("esp")
assert plan[0][1] == f"group $DEV|{MAC}" and plan[-1][1] == "pause"
assert [(t, cmd) for t, cmd, label in plan if label == "seek"] == [
    (21, "seek 120"), (32, "seek 60"), (43, "seek 150"), (54, "seek 45")]

log = """I (2200) audio_v2: session: sid=34 at_ms=2100 setup_ms=900 ready_ms=920 data_ms=1010 anchor_ms=1260 sample_ms=1500 err_us=-4 domain=ptp
I (3000) rtsp_handlers: sid=34 FLUSHBUFFERED immediate untilSeq=100 untilTS=1000
I (3400) audio_time: Anchor set: rtp=123 lead=-4 ms ptp_locked=1
I (3700) audio_v2: playout: raw=-0.136 ms span=75 us filt=-0.090 ms (-4 smp) drift=-10 ppm trims=2/s (5) steps=2 buffered=192 concealed=15 holes=1 (+1) domain=ptp
I (3750) audio_v2: acquire: sid=34 epoch=8 at_ms=3670 rtp=123 err_us=+13 domain=ptp buffered=80
I (3750) audio_v2: seek: sid=34 epoch=8 at_ms=3680 sample_ms=670 sound_ms=680 dropped=2 trimmed=13 old=5 err_us=+13 domain=ptp
I (4900) audio_v2: dropout: start sid=34 epoch=8 at_ms=4880 cause=tcp duration_ms=0 buffered=0 packet_ms=1000 ptp_ms=30 decode_ms=20
I (5910) audio_v2: dropout: end sid=34 epoch=8 at_ms=5880 cause=tcp duration_ms=1000 buffered=20 packet_ms=1 ptp_ms=10 decode_ms=0
W (6000) ptp_clock: ptp_jump: delta_us=-1234567 steps=1
I (6200) rtsp_handlers: sid=34 TEARDOWN: has_streams=0
I (6500) rtsp_conn: sid=34 closed: requests=90
"""

with tempfile.TemporaryDirectory() as tmp:
    d = Path(tmp)
    (d / "journal.log").write_text(log)
    (d / "journal-01.log").write_text(log)
    (d / "journal-02.log").write_text(log)
    (d / "marks.txt").write_text("offset 1000\n1000.370 1000.450 start\n")
    (d / "clock.tsv").write_text("1000995\t1001005\tlog=1000\n")
    prev = ["| " + line for line in log.splitlines()]
    seeks, errors, starts, flushes = summary(prev + log.splitlines())
    assert len(seeks) == flushes == 1 and seeks[0]["sound_ms"] == "680"
    assert starts == [1500] and errors == [136]
    points = series(tmp)
    assert points["playout"] == [[3700, -136, 192, -90, 15, 1, "ptp", -10, 2, 2]]
    assert len(points["dropouts"]) == 2 and len(points["jumps"]) == 1
    assert len(points["seeks"]) == 1
    out = io.StringIO()
    with contextlib.redirect_stdout(out):
        analyze(tmp)
    assert "click median=1730 ms" in out.getvalue()
    assert "stop median=300 ms" in out.getvalue()
    state = dict(state="PLAYING", wait="NONE", buffered_blocks=6,
                 raw_err_us=45, conceal_events=1, last_packet_age_ms=10,
                 last_pcm_age_ms=4, dropout_count=2, dropout_ms=500,
                 dropout_cause="", trace_lost=0)
    snapshot = dict(firmware=dict(log_ms=80), timing=state,
                    ptp=dict(last_sample_age_ms=5))
    assert timing_row(10, snapshot)[7:] == (10, 4, 5, 2, 500, "", 0)
    try:
        import numpy
    except ImportError:
        print("Skipping stress action analysis (numpy unavailable)")
    else:
        from analyze import clock_map, journal_metrics

        clock = clock_map(tmp)
        assert clock(1234) == 1001234
        row = dict(cmd="seek 90", label="seek")
        journal_metrics(row, 2900, 5000, load_journal(tmp))
        assert row["err_us"] == 13 and row["acq_ms"] == 670
        assert row["acq_e2e_ms"] == 770 and row["seek_pcm_ms"] == 680
        assert row["dropouts"] == 1 and row["old_pkts"] == 5
print("Fable parser tests passed")
