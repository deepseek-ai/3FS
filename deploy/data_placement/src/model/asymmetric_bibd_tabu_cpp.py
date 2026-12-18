"""Subprocess wrapper around the asymmetric_bibd_tabu C++ binary.

Provides ``tabu_search(v, b, r, k, ...)`` returning ``(row_sets, lam_range, dist)``
so DataPlacementModel._solve_via_search can point at this heuristic implementation
by swapping a single import.

The C++ binary is built into ``<repo>/build/asymmetric_bibd_tabu`` (the
build/ directory, sibling of src/, is created on demand). If the binary
is missing or older than the .cpp source (kept in ``<repo>/src/cpp/``),
it is (re)compiled with g++ on first use; that keeps the workflow "just
import and run" without a separate build step.

Public API:
    tabu_search(v, b, r, k, time_budget=30.0, seed=None) -> (row_sets, lam_range, dist)
    build_incidence(row_sets)                -> {(disk, group): True}
"""

import logging
import os
import re
import subprocess
import sys
from typing import Optional

logger = logging.getLogger(__name__)

_THIS_DIR = os.path.dirname(os.path.abspath(__file__))   # <repo>/src/model
_SRC_DIR = os.path.dirname(_THIS_DIR)                    # <repo>/src
_PROJECT_ROOT = os.path.dirname(_SRC_DIR)                # <repo>
_BUILD_DIR = os.path.join(_PROJECT_ROOT, "build")
_SRC_PATH = os.path.join(_SRC_DIR, "cpp", "asymmetric_bibd_tabu.cpp")
_BIN_PATH = os.path.join(_BUILD_DIR, "asymmetric_bibd_tabu")

_ROW_RE = re.compile(r"^ROW\s+(\d+):\s*(.*)$")


def _ensure_binary() -> str:
    """Return the path to a fresh binary, compiling on demand.

    Recompiles if the binary is missing or older than the .cpp source; this
    keeps in-tree edits to the C++ source picked up automatically without
    forcing a manual `g++` step for every collaborator.
    """
    if not os.path.exists(_SRC_PATH):
        raise FileNotFoundError(
            f"C++ source not found: {_SRC_PATH}. Cannot run tabu C++ binary.")
    needs_build = (
        not os.path.exists(_BIN_PATH)
        or os.path.getmtime(_BIN_PATH) < os.path.getmtime(_SRC_PATH))
    if needs_build:
        os.makedirs(_BUILD_DIR, exist_ok=True)
        logger.info(f"compiling asymmetric_bibd_tabu C++ binary -> {_BIN_PATH}")
        cmd = ["g++", "-O3", "-std=c++17", "-o", _BIN_PATH, _SRC_PATH]
        try:
            subprocess.run(cmd, check=True, capture_output=True, text=True)
        except FileNotFoundError as ex:
            raise RuntimeError(
                "g++ not found in PATH; cannot build asymmetric_bibd_tabu."
            ) from ex
        except subprocess.CalledProcessError as ex:
            raise RuntimeError(
                f"g++ failed to build {_SRC_PATH}:\n{ex.stderr}") from ex
    return _BIN_PATH


def _parse_output(stdout: str, v: int):
    """Extract (row_sets, lam_range, dist) from the binary's stdout.

    Format emitted by main() in asymmetric_bibd_tabu.cpp:
        Lambda range: <int>
        Distribution: {<k>: <v>, ...}
        ROW_SETS_BEGIN
        ROW <i>: <j> <j> ...
        ...
        ROW_SETS_END
    """
    lam_range = None
    dist: dict = {}
    row_sets = [set() for _ in range(v)]
    in_rows = False

    for line in stdout.splitlines():
        if line.startswith("Lambda range:"):
            lam_range = int(line.split(":", 1)[1].strip())
        elif line.startswith("Distribution:"):
            body = line.split(":", 1)[1].strip().strip("{}")
            if body:
                for pair in body.split(","):
                    key, val = pair.split(":")
                    dist[int(key.strip())] = int(val.strip())
        elif line == "ROW_SETS_BEGIN":
            in_rows = True
        elif line == "ROW_SETS_END":
            in_rows = False
        elif in_rows:
            m = _ROW_RE.match(line)
            if not m:
                continue
            i = int(m.group(1))
            cols = m.group(2).split()
            if 0 <= i < v:
                row_sets[i] = {int(x) for x in cols}

    return row_sets, lam_range, dist


def tabu_search(v: int, b: int, r: int, k: int, time_budget: float = 30.0,
                seed: Optional[int] = None):
    """Run the C++ tabu binary. Same contract as the pure-Python version.

    Args:
        v, b, r, k: incidence dimensions (rows x cols) and row/col sums.
        time_budget: wall-clock seconds.
        seed: forwarded to the binary as ``--seed``; different seeds explore
            different search trajectories. ``None`` leaves the binary's own
            default (0) in place.

    Returns:
        (row_sets, lam_range, dist) on success; (None, 999, None) if the
        binary failed to produce a usable solution within the budget.

    Raises:
        ValueError: if v*r != b*k (matches the Python original).
    """
    if v * r != b * k:
        raise ValueError(f"Infeasible: v*r={v * r} != b*k={b * k}")

    binary = _ensure_binary()
    cmd = [binary,
           "--v", str(v), "--b", str(b), "--r", str(r), "--k", str(k),
           "--time-budget", str(time_budget)]
    if seed is not None:
        cmd += ["--seed", str(seed)]
    # Backstop kill 30s past the budget: the binary already stops gracefully
    # at its own deadline, so this only catches a genuine hang.
    try:
        proc = subprocess.run(
            cmd, capture_output=True, text=True,
            timeout=time_budget + 30, check=False)
    except subprocess.TimeoutExpired:
        logger.warning(
            f"asymmetric_bibd_tabu C++ hung past {time_budget + 30}s; killed")
        return None, 999, None

    if proc.returncode != 0:
        logger.warning(
            f"asymmetric_bibd_tabu C++ exited {proc.returncode}: "
            f"{proc.stderr.strip()}")
        return None, 999, None

    row_sets, lam_range, dist = _parse_output(proc.stdout, v)
    if lam_range is None or not any(row_sets):
        logger.warning("asymmetric_bibd_tabu C++ produced no parseable solution")
        return None, 999, None
    return row_sets, lam_range, dist


def build_incidence(row_sets):
    """Convert 0-indexed row_sets into a 1-indexed {(disk, group): True} dict.

    Emits the {(disk, group): True} incidence format DataPlacementModel expects,
    so downstream code can consume the tabu output interchangeably with other
    heuristic backends.
    """
    return {(i + 1, j + 1): True
            for i, cols in enumerate(row_sets) for j in cols}


if __name__ == "__main__":
    # Minimal smoke test to exercise the wrapper end-to-end.
    import argparse
    p = argparse.ArgumentParser()
    p.add_argument("--v", type=int, required=True)
    p.add_argument("--b", type=int, required=True)
    p.add_argument("--r", type=int, required=True)
    p.add_argument("--k", type=int, required=True)
    p.add_argument("--time-budget", type=float, default=10.0)
    p.add_argument("--seed", type=int, default=None,
                   help="Forwarded to C++ binary as --seed; reseed to pick a different tabu trajectory.")
    args = p.parse_args()
    logging.basicConfig(level=logging.INFO)
    rs, rng, d = tabu_search(args.v, args.b, args.r, args.k,
                             time_budget=args.time_budget, seed=args.seed)
    if rs is None:
        print("no solution")
        sys.exit(1)
    print(f"lambda_range={rng}, dist={d}")
    print(f"row 0: {sorted(rs[0])}")
