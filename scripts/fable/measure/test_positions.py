"""Numerical checks with deterministic synthetic seat responses."""
from pathlib import Path
from tempfile import TemporaryDirectory
import numpy as np
from positions import combine


def check(directory):
    grid = np.geomspace(20, 20000, 480)
    paths = []
    for i, gain in enumerate([0, 7, -4]):
        path = directory / f"pos{i}.npz"
        paths.append(path)
        curve = 6 * np.exp(-((np.log(grid / 155) / .16) ** 2)) + gain
        if i == 2:
            curve[80] -= 40
        np.savez(path, grid=grid, L=curve, R=curve-2)
    result = combine(paths)
    np.testing.assert_allclose(result["L"] - result["R"], 2, atol=1e-6)
    assert result["spread_db"][0, 80] > 15
    assert abs(result["L"][80] - result["L"][79]) < 1.5
    for bad in ([paths[0]], [paths[0], paths[0]]):
        try:
            combine(bad)
        except ValueError:
            continue
        raise AssertionError("Invalid input accepted")
    print("Three-position room correction passed")


if __name__ == "__main__":
    with TemporaryDirectory() as tmp:
        check(Path(tmp))
