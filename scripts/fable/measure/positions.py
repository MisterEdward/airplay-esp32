"""Combine independent Fable sweeps for fit.py, preserving stereo balance."""
import argparse
from pathlib import Path
import numpy as np


def combine(paths):
    if len(set(Path(p).resolve() for p in paths)) < 2:
        raise ValueError("Measure at least two distinct positions")
    if len(set(Path(p).resolve() for p in paths)) != len(paths):
        raise ValueError("Duplicate measurement")
    grid = None
    samples = []
    for path in paths:
        with np.load(path, allow_pickle=False) as data:
            f = data["grid"]
            if (f.ndim != 1 or len(f) < 10 or not np.isfinite(f).all()
                    or np.any(f <= 0) or np.any(np.diff(f) <= 0)
                    or f[0] > 80 or f[-1] < 2000):
                raise ValueError(f"{path} has an invalid frequency grid")
            if grid is None:
                grid = f
            elif not np.array_equal(grid, f):
                raise ValueError("All sweeps must use the same frequency grid")
            pair = np.array([data["L"], data["R"]], dtype=float)
            if pair.shape != (2, len(f)) or not np.isfinite(pair).all():
                raise ValueError(f"{path} has invalid levels")
            for ch in ("L", "R"):
                if data.get(ch + "_snr", 100) < 20:
                    raise ValueError(f"{path} has less than 20 dB SNR on {ch}")
            # One reference per seat, shared across channels. An equal
            # offset on both channels preserves measured stereo imbalance.
            samples.append(pair - np.mean(pair[:, (f >= 300) & (f <= 2000)]))
    samples = np.stack(samples)
    # A single local null should not demand a boost at every other seat.
    median = np.median(samples, axis=0)
    db = np.clip(samples, median - 6, median + 6)
    mean = 10 * np.log10(np.mean(10 ** (db / 10), axis=0))
    return dict(grid=grid, L=mean[0], R=mean[1], spread_db=samples.std(axis=0),
                seats_db=samples, positions=len(samples))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sweeps", nargs="+", type=Path)
    parser.add_argument("-o", type=Path, default=Path("resp-room.npz"))
    args = parser.parse_args()
    result = combine(args.sweeps)
    with args.o.open("xb") as fp:
        np.savez(fp, **result)
    print(f"Combined {result['positions']} positions into {args.o}")
    print(f"Run fit.py {args.o} to create left and right REW filters.")
