#!/bin/zsh
# Drive the Mac's Music app as the AirPlay sender (speaker + the Mac's own
# output = a multiroom group), seek four times, poll the Mac's send queue,
# then download the speaker's journal.
#
# usage: seektest.sh TAG [rapid]
#   rapid: each seek is followed 3 s later by a second one, which lands in
#          the burst the sender pushes after the first.
# Output: $OUT/TAG.log (journal) and $OUT/sendq-TAG.txt.  OUT defaults to
# /tmp/fable-tests.  SPEAKER / MAC_OUTPUT override the AirPlay device names.
set -e
TAG=${1:?tag}; MODE=$2
IP=${IP:-192.168.68.104}
SPEAKER=${SPEAKER:-Bedroom Speakers}
MAC_OUTPUT=${MAC_OUTPUT:-Edward’s MacBook Pro}
OUT=${OUT:-/tmp/fable-tests}; mkdir -p $OUT
HERE=${0:A:h}

"$HERE/board.sh" "$IP"
start=$(curl -fsS -m 8 http://$IP/api/status | python3 -c 'import json,sys; print(json.load(sys.stdin)["firmware"]["log_ms"])')
osascript -e "tell application \"Music\"
set selected of AirPlay device \"$SPEAKER\" to true
set selected of AirPlay device \"$MAC_OUTPUT\" to true
play (track 1 of playlist \"Replay All Time\")
end tell"
pause_music() {
  osascript -e 'tell application "Music" to pause'
}
trap pause_music EXIT
sleep 20
$HERE/sendq.sh 330 $IP > $OUT/sendq-$TAG.txt &
for P in 120 60 150 45; do
  python3 -c 'import time;print(f"SEEK {time.time():.2f}")'
  osascript -e "tell application \"Music\" to set player position to $P"
  if [ "$MODE" = rapid ]; then
    sleep 3
    osascript -e "tell application \"Music\" to set player position to $((P+20))"
    sleep 7
  else
    sleep 11
  fi
done
wait
pause_music
trap - EXIT
curl -fsS -m 45 http://$IP/api/logs/download > "$OUT/$TAG.full.log"
python3 - "$start" "$OUT/$TAG.full.log" > "$OUT/$TAG.log" <<'PYTHON'
import re, sys
for line in open(sys.argv[2], errors="replace"):
    line = re.sub(r"\x1b\[[0-9;]*m", "", line)
    m = re.match(r"[IWE] \((\d+)\)", line)
    if m and int(m[1]) >= int(sys.argv[1]):
        print(line, end="")
PYTHON
echo "journal: $OUT/$TAG.log"
