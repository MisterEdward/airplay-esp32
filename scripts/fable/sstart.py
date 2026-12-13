#!/usr/bin/env python3
"""Session start/stop timing from the speaker's journal: no microphone, so it
works with the volume at zero.

Music on the Mac plays to the Mac's own output; N times the speaker is
selected alone (a new AirPlay session), left to play, and deselected.  The
journal lines of each session give, from the RTSP connection, using the v2 session event:

  setup   "SETUP: Stream setup" -> "stream ready"   (our work before the reply)
  data    "stream ready" -> buffered TCP accept
  anchor  connection -> first anchor
  sample  connection -> first scheduled sample
  click   the Mac's select call -> first scheduled sample, in the Mac's clock
  stop    first TEARDOWN -> "sid=N closed" (the RTSP client's cleanup is done)

usage: sstart.py TAG [CYCLES] [--analyze]
Data: $FABLE_RUNS/TAG/journal.log, marks.txt.  SPEAKER / MAC_OUTPUT override
the AirPlay device names.  The device volumes are not touched.
"""
import json
import os
import re
import statistics
import subprocess
import sys
import time
import urllib.request

IP = os.environ.get("SPEAKER_IP", "192.168.68.104")
MAC = "A4:CB:8F:F8:2F:14"
SPEAKER = os.environ.get("SPEAKER", "Bedroom Speakers")
MAC_OUTPUT = os.environ.get("MAC_OUTPUT", "Edward’s MacBook Pro")
ANSI = re.compile(r"\x1b\[[0-9;]*m")
PLAY_S, IDLE_S = 12, 7


def get(path, timeout=8):
    with urllib.request.urlopen(f"http://{IP}{path}", timeout=timeout) as r:
        return r.read(), r.headers


def osa(script):
    return subprocess.run(["osascript", "-e", script], capture_output=True,
                          text=True, check=True).stdout.strip()


def only(name):
    """Select exactly this AirPlay device; returns (epoch before, after)."""
    other = MAC_OUTPUT if name == SPEAKER else SPEAKER
    t0 = time.time()
    osa(f'''tell application "Music"
set selected of AirPlay device "{name}" to true
set selected of AirPlay device "{other}" to false
end tell''')
    return t0, time.time()


def journal_end():
    cursor = 0
    while True:
        body, h = get(f"/api/logs?after={cursor}")
        cursor = int(h["X-Log-Cursor"])
        if len(body) < 8192:
            return cursor


def journal_from(cursor):
    out = []
    while True:
        body, h = get(f"/api/logs?after={cursor}")
        cursor = int(h["X-Log-Cursor"])
        out.append(body)
        if len(body) < 8192:
            # Strip colours after joining: a chunk can end inside a sequence.
            return ANSI.sub("", b"".join(out).decode("utf-8", "replace"))


def clock_offset():
    """Mac epoch minus the journal's clock, in seconds."""
    best = None
    for _ in range(5):
        t0 = time.time()
        s = json.loads(get("/api/status")[0])
        t1 = time.time()
        off = (t0 + t1) / 2 - s["firmware"]["log_ms"] / 1000
        if best is None or t1 - t0 < best[0]:
            best = (t1 - t0, off)
    print(f"clock sample RTT={best[0] * 1000:.1f} ms")
    return best[1]


def drive(d, cycles):
    subprocess.run([os.path.join(os.path.dirname(__file__), "board.sh"), IP],
                   check=True)
    info = json.loads(get("/api/system/info")[0])["info"]
    if info["mac"].upper() != MAC:
        sys.exit(f"{IP} is {info['mac']}, not the speaker")
    marks = open(os.path.join(d, "marks.txt"), "w")

    def mark(what, t0, t1):
        marks.write(f"{t0:.3f} {t1:.3f} {what}\n")
        marks.flush()

    only(MAC_OUTPUT)
    osa('tell application "Music" to play (track 1 of playlist '
        '"Replay All Time")')
    cursor = None
    try:
        time.sleep(8)
        cursor = journal_end()
        marks.write(f"offset {clock_offset():.3f}\n")
        for _ in range(cycles):
            mark("start", *only(SPEAKER))
            time.sleep(PLAY_S)
            mark("stop", *only(MAC_OUTPUT))
            time.sleep(IDLE_S)
    finally:
        osa('tell application "Music" to pause')
        time.sleep(2)
        if cursor is not None:
            with open(os.path.join(d, "journal.log"), "w") as f:
                f.write(journal_from(cursor))
            marks.write(f"offset {clock_offset():.3f}\n")
        marks.close()


def analyze(d):
    offs, starts = [], []
    for line in open(os.path.join(d, "marks.txt")):
        p = line.split()
        if p[0] == "offset":
            offs.append(float(p[1]))
        elif p[2] == "start":
            starts.append(float(p[0]))
    offset = statistics.mean(offs)
    sessions = {}
    warn = 0
    with open(os.path.join(d, "journal.log"), errors="replace") as f:
        for line in f:
            m = re.match(r"[IWE] \((\d+)\) ([\w-]+): (.*)", ANSI.sub("", line))
            if not m:
                continue
            ms, tag, msg = int(m[1]), m[2], m[3]
            if "Event port task did not exit" in msg:
                warn += 1
            v = dict(re.findall(r"(\w+)=([^\s]+)", msg))
            if "sid" not in v:
                continue
            session = sessions.setdefault(v["sid"], {})
            if tag == "audio_v2" and msg.startswith("session:"):
                session.update(v)
            elif " TEARDOWN:" in msg:
                session.setdefault("teardown", ms)
            elif tag == "rtsp_conn" and " closed: requests=" in msg:
                session["gone"] = ms
    rows = []
    print("sid  setup  data anchor  sample  click  err_us domain   stop (ms)")
    for sid, s in sessions.items():
        if "sample_ms" not in s:
            continue
        t_acq = int(s["at_ms"]) / 1000 + offset
        prev = [t for t in starts if t <= t_acq]
        click = round((t_acq - prev[-1]) * 1000) if prev and t_acq - prev[-1] < PLAY_S + IDLE_S else None
        stop = (s["gone"] - s["teardown"]
                if "teardown" in s and "gone" in s else None)
        ready, data = int(s["ready_ms"]), int(s["data_ms"])
        rows.append(dict(setup=ready - int(s["setup_ms"]),
                         data=data - ready if data >= 0 else None,
                         anchor=int(s["anchor_ms"]), sample=int(s["sample_ms"]),
                         click=click, stop=stop))
        row = rows[-1]
        print(f"{sid:>3} {row['setup']:6} {str(row['data']):>5} "
              f"{row['anchor']:6} {row['sample']:7} {str(click):>6} "
              f"{s['err_us']:>7} {s['domain']:>6} {str(stop):>6}")
    if not rows:
        sys.exit("No completed v2 sessions in the journal")
    for k in rows[0]:
        vals = [r[k] for r in rows if r[k] is not None]
        if vals:
            print(f"{k} median={statistics.median(vals):g} ms n={len(vals)}")
    print(f"starts={len(starts)} completed={len(rows)} event-port timeouts={warn}")


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    if not args:
        sys.exit(__doc__)
    d = os.path.join(os.environ.get("FABLE_RUNS",
                                    os.path.expanduser("~/fable-runs")),
                     args[0])
    os.makedirs(d, exist_ok=True)
    if "--analyze" not in sys.argv:
        drive(d, int(args[1]) if len(args) > 1 else 6)
    analyze(d)


if __name__ == "__main__":
    main()
