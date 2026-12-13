# Stress harness

Drives Music on the Mac as the AirPlay sender, measures what the speaker
does, and builds the report page.  Everything runs from this directory; data
goes to `$FABLE_RUNS` (default `~/fable-runs/<run>/`).

## One-time setup

```bash
swiftc -O miclevel.swift -o miclevel   # mic level logger (hardware timestamps)
swiftc -O taprec.swift -o taprec       # lossless recorder for the USB capture
```

Use a Python 3 environment with NumPy for analysis. On Edward's Mac,
`/usr/bin/python3` can see the ARP entry for the hardware check. Some
Homebrew Python processes see an empty table and abort the run. Keep the
check enabled. Use a fresh run ID for each test.

## Run

```bash
/usr/bin/python3 run.py RUN esp PLAN            # mic next to the speaker
/usr/bin/python3 run.py RUN esp groupseek       # Mac + speaker, four jumps
ANALYSIS_PYTHON=$(which python3) CAPTURE=1 START=3 /usr/bin/python3 run.py RUN esp soak240   # on the wire, DAC muted
zsh guard.sh RUN &                     # recovers Music's idle disconnects, logs ping
python3 analyze.py $FABLE_RUNS/RUN     # -> results.tsv
python3 stats.py $FABLE_RUNS/RUN
python3 holes.py $FABLE_RUNS/RUN       # capture runs: 30-150 ms holes + journal around each
```

For `groupseek`, allow microphone access on the Mac. The logger saves
10 ms level measurements, not raw audio. The mic hears both outputs, so
an early return of sound can mask a late speaker. Listen for echo after
each jump. Compare `sound_ms` and `gap_ms` with the receiver's
`seek_pcm_ms` using `analyze.py`. A transient flag needs an ear check.

Plans (`plans.py`): `stage1` (realistic), `stage2` (agitated), `stage3`
(absurd: storms, reconnects, HTTP load), `soak`/`soak240` (a seek a minute, a
storm every 15 min), `sstart` (session start timing), `popcheck`,
`groupstress`, `seekab`, `noisetest`, `listen`/`listen30` (passive: no Music
commands, for recording while someone plays from a phone).  DEVICE is `esp`, `tv` or `mac`.
`$DEV` in a plan is the device under test; TV volume is capped at 20 %.

- **CAPTURE=1** needs the capture firmware (`GET /api/debug/capture?on=1&mute=1`)
  and the board on the Mac's USB.  `taprec` records "Bedroom Speakers" input,
  `tap2env.py` turns it into the same level file the analysis uses.
- **Mac-side logs** explain sender behaviour: `/usr/bin/log stream --level debug
  --predicate 'process == "AirPlayXPCHelper" AND subsystem == "com.apple.airplay"'`
  (`log` alone is a zsh builtin).
- **Clock**: journal timestamps are mapped to the Mac clock with
  `/api/status` → `firmware.log_ms`. The shortest RTT in each burst anchors
  the mapping. Event `at_ms` takes precedence over the log prefix.
- **Journal only** — `python3 playout.py RUN_DIR` reads overlapping
  `journal-*.log` downloads or a single `journal.log` from watch.py.
  Raw and filtered playout errors are in µs. Count dropout starts, not
  the per-epoch concealment counters. `seek_pcm_ms` in results.tsv is
  measured from the flush to the first nonzero PCM at estimated DAC time.
  The microphone or capture has its own `sound_ms` from the Mac action.

## Report

```bash
FABLE_SOAK=RUN python3 gen_data.py && python3 gen_report.py   # -> $FABLE_RUNS/fable-stres.html
```

For v2, select a completed run with `FABLE_SOAK`. The report uses that run's
actual data, without the historical v1 commentary. The older campaign used
fixed run names (st1-esp, st1-tv, ..., soak6).
