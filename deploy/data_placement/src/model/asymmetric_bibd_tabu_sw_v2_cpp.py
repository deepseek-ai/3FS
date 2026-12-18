"""Subprocess wrapper around the C++ switch-topology tabu binary (v2 variant).

Parallel to ``asymmetric_bibd_tabu_sw_cpp`` but targets the ``_v2`` binary/source
pair, which uses the legacy greedy initial construction (no max-flow warm start
and no same-switch sampling bias). Kept alongside the mainline wrapper so both
variants can be invoked side by side for A/B comparisons.

The C++ binary optimises an almost-BIBD subject to hard switch constraints:
  * each of ``num_switches`` switches owns floor(v/S) or ceil(v/S) nodes;
  * for every EC group j and switch s, at most ``ec_tolerance`` group nodes
    live on that switch.

Public API:
    tabu_search_sw_v2(v, b, r, k, num_switches, ec_tolerance,
                      time_budget=30.0, seed=None)
        -> (row_sets, sw_list, lam_range, violations, dist)
    build_incidence(row_sets)          -> {(disk, group): True}   # 1-indexed
    build_switch_assignment(sw)        -> {disk: switch_id}       # 1-indexed disks,
                                                                    0-indexed switches
"""

import logging
import os
import re
import subprocess
from typing import Optional

logger = logging.getLogger(__name__)

_THIS_DIR = os.path.dirname(os.path.abspath(__file__))   # <repo>/src/model
_SRC_DIR = os.path.dirname(_THIS_DIR)                    # <repo>/src
_PROJECT_ROOT = os.path.dirname(_SRC_DIR)                # <repo>
_BUILD_DIR = os.path.join(_PROJECT_ROOT, "build")
_SRC_PATH = os.path.join(_SRC_DIR, "cpp", "asymmetric_bibd_tabu_sw_v2.cpp")
_BIN_PATH = os.path.join(_BUILD_DIR, "asymmetric_bibd_tabu_sw_v2")

_ROW_RE = re.compile(r"^ROW\s+(\d+):\s*(.*)$")
_SW_RE = re.compile(r"^NODE\s+(\d+)\s+SW\s+(\d+)$")


def _ensure_binary() -> str:
    """Return path to a fresh binary, compiling on demand.

    Recompiles when the binary is missing or older than the .cpp source; keeps
    "just import and run" semantics without a separate build step.
    """
    if not os.path.exists(_SRC_PATH):
        raise FileNotFoundError(
            f"C++ source not found: {_SRC_PATH}. Cannot run tabu-sw-v2 C++ binary.")
    needs_build = (
        not os.path.exists(_BIN_PATH)
        or os.path.getmtime(_BIN_PATH) < os.path.getmtime(_SRC_PATH))
    if needs_build:
        os.makedirs(_BUILD_DIR, exist_ok=True)
        logger.info(f"compiling asymmetric_bibd_tabu_sw_v2 C++ binary -> {_BIN_PATH}")
        cmd = ["g++", "-O3", "-std=c++17", "-o", _BIN_PATH, _SRC_PATH]
        try:
            subprocess.run(cmd, check=True, capture_output=True, text=True)
        except FileNotFoundError as ex:
            raise RuntimeError(
                "g++ not found in PATH; cannot build asymmetric_bibd_tabu_sw_v2."
            ) from ex
        except subprocess.CalledProcessError as ex:
            raise RuntimeError(
                f"g++ failed to build {_SRC_PATH}:\n{ex.stderr}") from ex
    return _BIN_PATH


def _parse_output(stdout: str, v: int):
    """Extract (row_sets, sw, lam_range, violations, dist) from stdout.

    Emission format is defined by main() in asymmetric_bibd_tabu_sw_v2.cpp:
        Violations: <int>
        Lambda range: <int>
        Distribution: {<k>: <v>, ...}
        ROW_SETS_BEGIN
        ROW <i>: <j> <j> ...
        ...
        ROW_SETS_END
        SW_ASSIGN_BEGIN
        NODE <i> SW <s>
        ...
        SW_ASSIGN_END
    """
    lam_range: Optional[int] = None
    violations: Optional[int] = None
    dist: dict = {}
    row_sets = [set() for _ in range(v)]
    sw = [-1] * v
    section: Optional[str] = None

    for line in stdout.splitlines():
        if line.startswith("Lambda range:"):
            lam_range = int(line.split(":", 1)[1].strip())
        elif line.startswith("Violations:"):
            violations = int(line.split(":", 1)[1].strip())
        elif line.startswith("Distribution:"):
            body = line.split(":", 1)[1].strip().strip("{}")
            if body:
                for pair in body.split(","):
                    key, val = pair.split(":")
                    dist[int(key.strip())] = int(val.strip())
        elif line == "ROW_SETS_BEGIN":
            section = "rows"
        elif line == "ROW_SETS_END":
            section = None
        elif line == "SW_ASSIGN_BEGIN":
            section = "sw"
        elif line == "SW_ASSIGN_END":
            section = None
        elif section == "rows":
            m = _ROW_RE.match(line)
            if m:
                i = int(m.group(1))
                if 0 <= i < v:
                    row_sets[i] = {int(x) for x in m.group(2).split()}
        elif section == "sw":
            m = _SW_RE.match(line)
            if m:
                i, s = int(m.group(1)), int(m.group(2))
                if 0 <= i < v:
                    sw[i] = s

    return row_sets, sw, lam_range, violations, dist


def tabu_search_sw_v2(v: int, b: int, r: int, k: int,
                      num_switches: int, ec_tolerance: int,
                      time_budget: float = 30.0,
                      seed: Optional[int] = None):
    """Run the switch-aware v2 C++ tabu binary end-to-end.

    Args:
        v, b, r, k: incidence dimensions (rows x cols) and row/col sums.
        num_switches: number of switches S (>=1).
        ec_tolerance: hard cap T on |{i in col_rows[j] : sw[i] == s}|.
        time_budget: wall-clock seconds passed to the binary.
        seed: forwarded as ``--seed`` to pick a search trajectory. ``None``
            leaves the binary's own default in place.

    Returns:
        On success: (row_sets, sw, lam_range, violations, dist), where
            row_sets: list of length v of column-index sets (0-indexed);
            sw:       list of length v with sw[i] in [0, num_switches);
            lam_range, violations, dist: same as reported by the binary.
        On failure: (None, None, 999, None, None).

    Raises:
        ValueError: if v*r != b*k, or num_switches < 1, or ec_tolerance < 1.
    """
    if v * r != b * k:
        raise ValueError(f"Infeasible: v*r={v * r} != b*k={b * k}")
    if num_switches < 1:
        raise ValueError(f"num_switches must be >= 1, got {num_switches}")
    if ec_tolerance < 1:
        raise ValueError(f"ec_tolerance must be >= 1, got {ec_tolerance}")

    binary = _ensure_binary()
    cmd = [binary,
           "--v", str(v), "--b", str(b), "--r", str(r), "--k", str(k),
           "--num-switches", str(num_switches),
           "--EC-tolerance", str(ec_tolerance),
           "--time-budget", str(time_budget)]
    if seed is not None:
        cmd += ["--seed", str(seed)]
    # Backstop kill 30s past the budget; binary exits gracefully at its own
    # deadline, so this only catches a genuine hang.
    try:
        proc = subprocess.run(
            cmd, capture_output=True, text=True,
            timeout=time_budget + 30, check=False)
    except subprocess.TimeoutExpired:
        logger.warning(
            f"asymmetric_bibd_tabu_sw_v2 C++ hung past {time_budget + 30}s; killed")
        return None, None, 999, None, None

    if proc.returncode != 0:
        logger.warning(
            f"asymmetric_bibd_tabu_sw_v2 C++ exited {proc.returncode}: "
            f"{proc.stderr.strip()}")
        return None, None, 999, None, None

    row_sets, sw, lam_range, violations, dist = _parse_output(proc.stdout, v)
    if (lam_range is None or violations is None
            or not any(row_sets) or -1 in sw):
        logger.warning(
            "asymmetric_bibd_tabu_sw_v2 C++ produced no parseable solution")
        return None, None, 999, None, None
    return row_sets, sw, lam_range, violations, dist


def build_incidence(row_sets):
    """Convert 0-indexed row_sets into a 1-indexed {(disk, group): True} dict.

    Same format as asymmetric_bibd_tabu_sw_cpp.build_incidence, so downstream
    consumers of ``incidence_matrix.pickle`` work unchanged.
    """
    return {(i + 1, j + 1): True
            for i, cols in enumerate(row_sets) for j in cols}


def build_switch_assignment(sw):
    """Convert 0-indexed switch list into a 1-indexed {disk: switch_id} dict.

    Disks are 1-indexed to match ``build_incidence``. Switch ids are kept
    0-indexed to match the CLI/binary output (``NODE i SW s``).
    """
    return {i + 1: s for i, s in enumerate(sw)}


if __name__ == "__main__":
    # Minimal smoke test to exercise the wrapper end-to-end.
    import argparse
    import sys
    p = argparse.ArgumentParser()
    p.add_argument("--v", type=int, required=True)
    p.add_argument("--b", type=int, required=True)
    p.add_argument("--r", type=int, required=True)
    p.add_argument("--k", type=int, required=True)
    p.add_argument("--num-switches", dest="num_switches", type=int, required=True)
    p.add_argument("--EC-tolerance", dest="ec_tolerance", type=int, required=True)
    p.add_argument("--time-budget", type=float, default=10.0)
    p.add_argument("--seed", type=int, default=None)
    args = p.parse_args()
    logging.basicConfig(level=logging.INFO)
    rs, sw, rng, viol, d = tabu_search_sw_v2(
        args.v, args.b, args.r, args.k,
        args.num_switches, args.ec_tolerance,
        time_budget=args.time_budget, seed=args.seed)
    if rs is None:
        print("no solution")
        sys.exit(1)
    print(f"violations={viol}, lambda_range={rng}, dist={d}")
    print(f"row 0: {sorted(rs[0])}")
    print(f"sw[:min(v,10)]: {sw[:min(args.v, 10)]}")
