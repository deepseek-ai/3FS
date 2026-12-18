"""Subprocess wrapper around the C++ heterogeneous-switch tabu binary.

Parallel to ``asymmetric_bibd_tabu_sw_cpp`` but for the variant where each
switch has a caller-specified (possibly different) number of machines. Given
per-switch counts ``v_list = [v_1, v_2, ..., v_S]``, machine ``i`` lives on
switch ``s`` iff ``prefix_sum[s] <= i < prefix_sum[s+1]``. Because the switch
mapping is fixed by input, the search only explores column-swap moves; only
the hard per-(column, switch) EC-tolerance constraint has to be tracked.

Public API:
    tabu_search_sw_unbalanced(v_list, b, r, k, ec_tolerance,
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
from typing import List, Optional, Sequence

logger = logging.getLogger(__name__)

_THIS_DIR = os.path.dirname(os.path.abspath(__file__))   # <repo>/src/model
_SRC_DIR = os.path.dirname(_THIS_DIR)                    # <repo>/src
_PROJECT_ROOT = os.path.dirname(_SRC_DIR)                # <repo>
_BUILD_DIR = os.path.join(_PROJECT_ROOT, "build")
_SRC_PATH = os.path.join(_SRC_DIR, "cpp", "asymmetric_bibd_tabu_sw_unbalanced.cpp")
_BIN_PATH = os.path.join(_BUILD_DIR, "asymmetric_bibd_tabu_sw_unbalanced")

_ROW_RE = re.compile(r"^ROW\s+(\d+):\s*(.*)$")
_SW_RE = re.compile(r"^NODE\s+(\d+)\s+SW\s+(\d+)$")


def _ensure_binary() -> str:
    """Return the path to a fresh binary, compiling on demand.

    Recompiles if the binary is missing or older than the .cpp source; keeps
    the workflow "just import and run" without a separate build step.
    """
    if not os.path.exists(_SRC_PATH):
        raise FileNotFoundError(
            f"C++ source not found: {_SRC_PATH}. Cannot run tabu-v3 C++ binary.")
    needs_build = (
        not os.path.exists(_BIN_PATH)
        or os.path.getmtime(_BIN_PATH) < os.path.getmtime(_SRC_PATH))
    if needs_build:
        os.makedirs(_BUILD_DIR, exist_ok=True)
        logger.info(f"compiling asymmetric_bibd_tabu_sw_unbalanced C++ binary -> {_BIN_PATH}")
        cmd = ["g++", "-O3", "-std=c++17", "-o", _BIN_PATH, _SRC_PATH]
        try:
            subprocess.run(cmd, check=True, capture_output=True, text=True)
        except FileNotFoundError as ex:
            raise RuntimeError(
                "g++ not found in PATH; cannot build asymmetric_bibd_tabu_sw_unbalanced."
            ) from ex
        except subprocess.CalledProcessError as ex:
            raise RuntimeError(
                f"g++ failed to build {_SRC_PATH}:\n{ex.stderr}") from ex
    return _BIN_PATH


def _parse_output(stdout: str, v: int):
    """Extract (row_sets, sw, lam_range, violations, dist) from stdout.

    Emission format matches asymmetric_bibd_tabu_sw_unbalanced.cpp:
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


def tabu_search_sw_unbalanced(v_list: Sequence[int], b: int, r: int, k: int,
                   ec_tolerance: int,
                   time_budget: float = 30.0,
                   seed: Optional[int] = None):
    """Run the heterogeneous-switch C++ tabu binary end-to-end.

    Args:
        v_list: per-switch machine counts [v_1, ..., v_S], each positive.
            Machine i belongs to switch s iff
            sum_{j<s} v_j <= i < sum_{j<=s} v_j. Total v = sum(v_list).
        b, r, k: incidence dimensions and row/col sums.
        ec_tolerance: hard cap T on |{i in col_rows[j] : sw[i] == s}|.
        time_budget: wall-clock seconds passed to the binary.
        seed: forwarded as ``--seed`` to pick a search trajectory.

    Returns:
        On success: (row_sets, sw, lam_range, violations, dist).
        On failure: (None, None, 999, None, None).

    Raises:
        ValueError: if v_list is empty / has non-positive entries,
                    v*r != b*k, ec_tolerance < 1, or the configuration is
                    structurally infeasible (i.e. any feasible incidence must
                    have violations > 0).
    """
    v_list = list(v_list)
    if not v_list or any(x <= 0 for x in v_list):
        raise ValueError(
            f"v_list must be a non-empty list of positive ints, got {v_list}")
    if b <= 0 or r <= 0 or k <= 0:
        raise ValueError(
            f"b, r, k must all be positive; got b={b}, r={r}, k={k}")
    v = sum(v_list)
    if v * r != b * k:
        raise ValueError(f"Infeasible: v*r={v * r} != b*k={b * k}")
    if ec_tolerance < 1:
        raise ValueError(f"ec_tolerance must be >= 1, got {ec_tolerance}")

    # Structural pre-check: reject any input whose combinatorial lower bound
    # on violations is already positive, so we never launch the binary on a
    # request that cannot possibly land at violations == 0.
    #
    # Two independent lower bounds, each counting the SAME total excess
    #   viol = sum_{j,s} max(0, col_sw_cnt[j,s] - T)
    # from a different projection:
    #   (a) switch supply:  sum_s (v_s * r) exceeds cap T*b on that switch
    #                       by  max(0, v_s*r - T*b); summed over s.
    #   (b) column cap:     each column needs k picks, but at most min(v_s,T)
    #                       can come from switch s, so a shortfall of
    #                       max(0, k - sum_s min(v_s,T)) hits every column
    #                       (parameters are identical across columns), i.e.
    #                       total >= b * shortfall.
    T = ec_tolerance
    switch_excess = sum(max(0, vs * r - T * b) for vs in v_list)
    col_shortfall = b * max(0, k - sum(min(vs, T) for vs in v_list))
    lb = max(switch_excess, col_shortfall)
    if lb > 0:
        raise ValueError(
            f"Structurally infeasible: min violations lower bound = {lb} "
            f"(switch-excess={switch_excess}, col-shortfall={col_shortfall}) "
            f"for v_list={v_list}, b={b}, r={r}, k={k}, T={T}. "
            "Any solution must have violations > 0, which is rejected.")

    binary = _ensure_binary()
    cmd = [binary,
           "--v-list", ",".join(str(x) for x in v_list),
           "--b", str(b), "--r", str(r), "--k", str(k),
           "--EC-tolerance", str(ec_tolerance),
           "--time-budget", str(time_budget)]
    if seed is not None:
        cmd += ["--seed", str(seed)]
    # Backstop kill 30s past the budget; the binary already exits gracefully
    # at its own deadline, so this only catches a genuine hang.
    try:
        proc = subprocess.run(
            cmd, capture_output=True, text=True,
            timeout=time_budget + 30, check=False)
    except subprocess.TimeoutExpired:
        logger.warning(
            f"asymmetric_bibd_tabu_sw_unbalanced C++ hung past {time_budget + 30}s; killed")
        return None, None, 999, None, None

    if proc.returncode != 0:
        logger.warning(
            f"asymmetric_bibd_tabu_sw_unbalanced C++ exited {proc.returncode}: "
            f"{proc.stderr.strip()}")
        return None, None, 999, None, None

    row_sets, sw, lam_range, violations, dist = _parse_output(proc.stdout, v)
    if (lam_range is None or violations is None
            or not any(row_sets) or -1 in sw):
        logger.warning(
            "asymmetric_bibd_tabu_sw_unbalanced C++ produced no parseable solution")
        return None, None, 999, None, None
    return row_sets, sw, lam_range, violations, dict(sorted(dist.items()))


def build_incidence(row_sets):
    """Convert 0-indexed row_sets into a 1-indexed {(disk, group): True} dict."""
    return {(i + 1, j + 1): True
            for i, cols in enumerate(row_sets) for j in cols}


def build_switch_assignment(sw):
    """Convert 0-indexed switch list into a 1-indexed {disk: switch_id} dict."""
    return {i + 1: s for i, s in enumerate(sw)}


def _parse_cli_v_list(s: str) -> List[int]:
    """Parse a comma-separated list of positive ints from a CLI arg."""
    out = [int(x) for x in s.split(",") if x.strip()]
    if not out or any(x <= 0 for x in out):
        raise ValueError(f"invalid --v-list: {s!r}")
    return out


if __name__ == "__main__":
    # Minimal smoke test to exercise the wrapper end-to-end.
    import argparse
    import sys
    p = argparse.ArgumentParser()
    p.add_argument("--v-list", dest="v_list", type=_parse_cli_v_list,
                   required=True,
                   help="Comma-separated per-switch machine counts, "
                        "e.g. 5,5,5,5,5")
    p.add_argument("--b", type=int, required=True)
    p.add_argument("--r", type=int, required=True)
    p.add_argument("--k", type=int, required=True)
    p.add_argument("--EC-tolerance", dest="ec_tolerance", type=int,
                   required=True)
    p.add_argument("--time-budget", type=float, default=10.0)
    p.add_argument("--seed", type=int, default=None)
    args = p.parse_args()
    logging.basicConfig(level=logging.INFO)
    rs, sw, rng, viol, d = tabu_search_sw_unbalanced(
        args.v_list, args.b, args.r, args.k, args.ec_tolerance,
        time_budget=args.time_budget, seed=args.seed)
    if rs is None:
        print("no solution")
        sys.exit(1)
    v = sum(args.v_list)
    print(f"violations={viol}, lambda_range={rng}, dist={d}")
    print(f"row 0: {sorted(rs[0])}")
    print(f"sw[:min(v,10)]: {sw[:min(v, 10)]}")
