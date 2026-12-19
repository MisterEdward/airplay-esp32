"""Read-only playback benchmark. Run with the same sender, song and EQ."""
import argparse
import json
import statistics
import subprocess
import time
from pathlib import Path

def read(path):
    raw = subprocess.check_output(["curl", "-fsS", "--noproxy", "*", "-m", "5",
                                   "http://192.168.68.104/api/" + path])
    return json.loads(raw)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--samples", type=int, default=20)
    args = parser.parse_args()
    subprocess.run(["sh", str(Path(__file__).with_name("board.sh"))], check=True)
    start = read("status")
    read("tasks")
    rows = []
    for _ in range(args.samples):
        time.sleep(2)
        s = read("status")
        tasks = read("tasks")
        if s["firmware"]["uptime_s"] < start["firmware"]["uptime_s"]:
            raise SystemExit("Reboot during measurement")
        if s["timing"]["state"] != "PLAYING" or not tasks["cpu_sample_valid"]:
            continue
        row = {t["name"]: t["cpu_percent"] for t in tasks["tasks"]
               if t["name"].startswith(("audio", "IDLE", "wifi"))}
        row.update(s["memory"])
        row["buffered_blocks"] = s["timing"]["buffered_blocks"]
        row["rssi_dbm"] = read("system/info")["info"].get("wifi_rssi")
        rows.append(row)
    if not rows:
        raise SystemExit("No playing samples")
    print(start["firmware"]["commit"], len(rows), "playing samples; min median max")
    for key in sorted(rows[0]):
        values = [r[key] for r in rows if type(r.get(key)) in (int, float)]
        if values:
            print(key, *(round(x, 2) for x in (min(values), statistics.median(values), max(values))))
    for section, key in [("output", "dma_underruns"), ("timing", "packets_dropped"),
                         ("timing", "packets_received"), ("timing", "dropout_count")]:
        print(key, s[section][key] - start[section][key])

if __name__ == "__main__":
    main()
