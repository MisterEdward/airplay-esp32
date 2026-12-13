#!/usr/bin/env python3
"""Summarise engine v2 seeks and raw playout errors in one test journal."""
import re
import statistics
import sys

ANSI = re.compile(r"\x1b\[[0-9;]*m")


def fields(msg):
    return dict(re.findall(r"(\w+)=([^\s]+)", msg))


def summary(lines):
    seeks, errors, starts, flushes = [], [], [], 0
    for line in lines:
        line = ANSI.sub("", line)
        if line.startswith("| "):  # Retained tail from the previous boot
            continue
        if "FLUSHBUFFERED immediate" in line or " FLUSH (immediate" in line:
            flushes += 1
        if "audio_v2: seek:" in line:
            seeks.append(fields(line))
        if "audio_v2: session:" in line:
            starts.append(int(fields(line)["sample_ms"]))
        m = re.search(r"audio_v2: playout: raw=([+-]?[\d.]+) ms", line)
        if m:
            errors.append(abs(round(1000 * float(m[1]))))
    return seeks, errors, starts, flushes


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: seeksummary.py JOURNAL.log")
    with open(sys.argv[1], errors="replace") as f:
        seeks, errors, starts, flushes = summary(f)
    for s in seeks:
        print("sid={sid} epoch={epoch} first={sample_ms} ms sound={sound_ms} ms "
              "old={old} dropped={dropped} trimmed={trimmed} err={err_us} us "
              "domain={domain}".format(**s))
    print(f"immediate flushes={flushes} completed={len(seeks)}")
    if seeks:
        for k in ("sample_ms", "sound_ms"):
            print(f"seek {k} median={statistics.median(int(s[k]) for s in seeks):g}")
    if starts:
        print(f"connect to sample median={statistics.median(starts):g} ms n={len(starts)}")
    if errors:
        print(f"playout |raw| p50={statistics.median(errors):g} us n={len(errors)}")
    if flushes and not seeks:
        sys.exit("No completed v2 seek events. Check firmware and the journal.")


if __name__ == "__main__":
    main()
