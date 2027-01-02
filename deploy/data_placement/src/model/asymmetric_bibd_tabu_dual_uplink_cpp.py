"""Subprocess wrapper around ``asymmetric_bibd_tabu_dual_uplink`` C++ binary.

The binary partitions the topology's v machines into ``G = v/group_size``
sub-groups via simulated annealing (each sub-group has <= CAP machines per
leaf switch), then runs an independent ``(b, r, k)``-BIBD tabu search on
each sub-group with EC-tolerance ``T``. Per-sub-group machine count is
derived internally as ``group_size = b*k / r``.

This wrapper:
1. Builds / re-builds the binary on demand.
2. Runs it and parses the structured stdout sections.
3. Re-verifies the solution against the raw topology file (redundant with
   the C++ verifier; catches parser / I/O bugs on the Python side).
4. Emits a per-node CSV (group, switches, EC groups).
5. Emits a plotly HTML with one incidence matrix per sub-group and a
   switch-highlight dropdown.
"""

from __future__ import annotations

import argparse
import csv
import logging
import os
import re
import subprocess
import sys
from dataclasses import dataclass, field
from typing import Dict, List, Optional, Sequence, Tuple

logger = logging.getLogger(__name__)

_THIS_DIR = os.path.dirname(os.path.abspath(__file__))
_SRC_DIR = os.path.dirname(_THIS_DIR)
_PROJECT_ROOT = os.path.dirname(_SRC_DIR)
_BUILD_DIR = os.path.join(_PROJECT_ROOT, "build")
_SRC_PATH = os.path.join(_SRC_DIR, "cpp",
                         "asymmetric_bibd_tabu_dual_uplink.cpp")
_BIN_PATH = os.path.join(_BUILD_DIR, "asymmetric_bibd_tabu_dual_uplink")

# Header/section regexes. Keep patterns lean to survive minor format tweaks.
_HDR_MAIN_RE = re.compile(
    r"^v=(\d+),\s*S=(\d+),\s*groups=(\d+),\s*group_size=(\d+),\s*CAP=(\d+)")
_HDR_BIBD_RE = re.compile(
    r"^per-group BIBD:\s*b=(\d+),\s*r=(\d+),\s*k=(\d+),\s*T=(\d+)")
_SA_RE = re.compile(
    r"^SA partition:\s*overflow=(\d+),\s*max_group_switch_load=(\d+),"
    r"(?:\s*sw_sos=(\d+),)?")
_PART_RE = re.compile(r"^GROUP\s+(\d+):\s*(.*)$")
_GROUP_RES_RE = re.compile(
    r"^GROUP\s+(\d+):\s*elapsed=[^,]+,\s*violations=(\d+),\s*"
    r"lambda_range=(\d+),\s*dist=\{(.*)\}")
_ROW_LINE_RE = re.compile(r"^GROUP\s+(\d+)\s+NODE\s+(\d+):\s*(.*)$")
_SW_ASSIGN_RE = re.compile(r"^NODE\s+(\d+)\s+SW1\s+(\d+)\s+SW2\s+(\d+)$")
_NAME_RE = re.compile(r"^NODE\s+(\d+)\s+NAME\s+(\S+)$")
_LEAF_RE = re.compile(r"^SW\s+(\d+)\s+NAME\s+(\S+)$")


@dataclass
class DualUplinkResult:
    v: int
    S: int
    G: int
    group_size: int
    b: int
    r: int
    k: int
    T: int
    CAP: int
    sa_overflow: int
    sa_max_load: int
    sa_sw_sos: int
    groups: List[List[int]]                       # groups[g] = global node ids
    row_sets: Dict[int, List[int]]                # node_id -> local EC ids
    sw1: List[int]                                # sw1[i] = leaf switch id
    sw2: List[int]
    machine_names: List[str]
    leaf_names: List[str]
    group_violations: List[int]
    group_lam_ranges: List[int]
    group_dists: List[Dict[int, int]]
    aggregate_violations: int
    max_lam_range: int
    ok: bool
    raw_stdout: str = field(repr=False)


def _ensure_binary() -> str:
    """Compile the C++ source on demand, then return the binary path."""
    if not os.path.exists(_SRC_PATH):
        raise FileNotFoundError(
            f"C++ source not found: {_SRC_PATH}. Cannot run dual-uplink binary.")
    needs_build = (
        not os.path.exists(_BIN_PATH)
        or os.path.getmtime(_BIN_PATH) < os.path.getmtime(_SRC_PATH))
    if needs_build:
        os.makedirs(_BUILD_DIR, exist_ok=True)
        logger.info(
            f"compiling asymmetric_bibd_tabu_dual_uplink -> {_BIN_PATH}")
        cmd = ["g++", "-O3", "-std=c++17", "-o", _BIN_PATH, _SRC_PATH]
        try:
            subprocess.run(cmd, check=True, capture_output=True, text=True)
        except FileNotFoundError as ex:
            raise RuntimeError(
                "g++ not found in PATH; cannot build C++ binary.") from ex
        except subprocess.CalledProcessError as ex:
            raise RuntimeError(
                f"g++ failed to build {_SRC_PATH}:\n{ex.stderr}") from ex
    return _BIN_PATH


def _parse_dist(body: str) -> Dict[int, int]:
    """Parse ``k1: v1, k2: v2, ...`` into a dict of ints."""
    out: Dict[int, int] = {}
    for pair in body.split(","):
        pair = pair.strip()
        if not pair:
            continue
        key, val = pair.split(":")
        out[int(key.strip())] = int(val.strip())
    return out


def _parse_output(stdout: str) -> DualUplinkResult:
    """Extract every emission section from the binary's stdout."""
    v = S = G = group_size = CAP = -1
    b = r = k = T = -1
    sa_overflow = sa_max_load = -1
    sa_sw_sos = -1
    groups: List[List[int]] = []
    row_sets: Dict[int, List[int]] = {}
    sw1: List[int] = []
    sw2: List[int] = []
    machine_names: List[str] = []
    leaf_names: List[str] = []
    group_violations: List[int] = []
    group_lam_ranges: List[int] = []
    group_dists: List[Dict[int, int]] = []
    aggregate_violations = -1
    max_lam_range = -1
    ok = False

    section: Optional[str] = None
    for line in stdout.splitlines():
        if section is None:
            m = _HDR_MAIN_RE.match(line)
            if m:
                v, S, G, group_size, CAP = (int(m.group(i)) for i in range(1, 6))
                sw1 = [-1] * v
                sw2 = [-1] * v
                machine_names = [""] * v
                leaf_names = [""] * S
                group_violations = [-1] * G
                group_lam_ranges = [-1] * G
                group_dists = [{} for _ in range(G)]
                groups = [[] for _ in range(G)]
                continue
            m = _HDR_BIBD_RE.match(line)
            if m:
                b, r, k, T = (int(m.group(i)) for i in range(1, 5))
                continue
            m = _SA_RE.match(line)
            if m:
                sa_overflow, sa_max_load = int(m.group(1)), int(m.group(2))
                if m.group(3) is not None:
                    sa_sw_sos = int(m.group(3))
                continue
            m = _GROUP_RES_RE.match(line)
            if m:
                g = int(m.group(1))
                if 0 <= g < G:
                    group_violations[g] = int(m.group(2))
                    group_lam_ranges[g] = int(m.group(3))
                    group_dists[g] = _parse_dist(m.group(4))
                continue
            if line.startswith("AGGREGATE:"):
                mm = re.search(r"violations=(\d+),\s*max_lambda_range=(\d+)",
                               line)
                if mm:
                    aggregate_violations = int(mm.group(1))
                    max_lam_range = int(mm.group(2))
                continue
            if line.startswith("Verification: OK"):
                ok = True
                continue
        # Section boundaries -----------------------------------------------
        if line == "PARTITION_BEGIN":
            section = "part"; continue
        if line == "PARTITION_END":
            section = None; continue
        if line == "ROW_SETS_BEGIN":
            section = "rows"; continue
        if line == "ROW_SETS_END":
            section = None; continue
        if line == "SW_ASSIGN_BEGIN":
            section = "sw"; continue
        if line == "SW_ASSIGN_END":
            section = None; continue
        if line == "MACHINE_NAMES_BEGIN":
            section = "mn"; continue
        if line == "MACHINE_NAMES_END":
            section = None; continue
        if line == "LEAF_NAMES_BEGIN":
            section = "ln"; continue
        if line == "LEAF_NAMES_END":
            section = None; continue

        if section == "part":
            m = _PART_RE.match(line)
            if m:
                g = int(m.group(1))
                if 0 <= g < G:
                    groups[g] = [int(x) for x in m.group(2).split()]
        elif section == "rows":
            m = _ROW_LINE_RE.match(line)
            if m:
                node = int(m.group(2))
                row_sets[node] = [int(x) for x in m.group(3).split()]
        elif section == "sw":
            m = _SW_ASSIGN_RE.match(line)
            if m:
                i = int(m.group(1))
                if 0 <= i < v:
                    sw1[i] = int(m.group(2))
                    sw2[i] = int(m.group(3))
        elif section == "mn":
            m = _NAME_RE.match(line)
            if m:
                i = int(m.group(1))
                if 0 <= i < v:
                    machine_names[i] = m.group(2)
        elif section == "ln":
            m = _LEAF_RE.match(line)
            if m:
                s = int(m.group(1))
                if 0 <= s < S:
                    leaf_names[s] = m.group(2)

    return DualUplinkResult(
        v=v, S=S, G=G, group_size=group_size, b=b, r=r, k=k, T=T, CAP=CAP,
        sa_overflow=sa_overflow, sa_max_load=sa_max_load,
        sa_sw_sos=sa_sw_sos,
        groups=groups, row_sets=row_sets, sw1=sw1, sw2=sw2,
        machine_names=machine_names, leaf_names=leaf_names,
        group_violations=group_violations,
        group_lam_ranges=group_lam_ranges,
        group_dists=group_dists,
        aggregate_violations=aggregate_violations,
        max_lam_range=max_lam_range,
        ok=ok,
        raw_stdout=stdout,
    )


def run_tabu_dual_uplink(
        topology_file: str,
        b: int, r: int, k: int, ec_tolerance: int,
        cap: int = 8,
        time_budget: float = 30.0,
        sa_budget: Optional[float] = None,
        seed: Optional[int] = None,
) -> DualUplinkResult:
    """Invoke the binary and return a parsed result.

    Args:
        topology_file: Path to the topology file with one line per uplink, two per machine.
        b, r, k: Per-sub-group BIBD parameters; group_size = b*k/r.
        ec_tolerance: T, hard cap per (EC-group, switch).
        cap: Per (sub-group, switch) machine cap; SA target.
        time_budget: Wall-clock seconds passed to --time-budget.
        sa_budget: Optional --sa-budget override.
        seed: Optional --seed passthrough.
    """
    if not os.path.exists(topology_file):
        raise FileNotFoundError(f"topology file not found: {topology_file}")
    if b <= 0 or r <= 0 or k <= 0:
        raise ValueError(f"b/r/k must be positive; got b={b}, r={r}, k={k}")
    if (b * k) % r != 0:
        raise ValueError(f"b*k={b*k} not divisible by r={r}")
    if ec_tolerance < 1:
        raise ValueError(f"ec_tolerance must be >= 1, got {ec_tolerance}")
    if cap < 1:
        raise ValueError(f"cap must be >= 1, got {cap}")

    binary = _ensure_binary()
    cmd = [binary,
           "--topology-file", topology_file,
           "--b", str(b), "--r", str(r), "--k", str(k),
           "--EC-tolerance", str(ec_tolerance),
           "--CAP", str(cap),
           "--time-budget", str(time_budget)]
    if sa_budget is not None:
        cmd += ["--sa-budget", str(sa_budget)]
    if seed is not None:
        cmd += ["--seed", str(seed)]
    logger.info("running: %s", " ".join(cmd))
    try:
        proc = subprocess.run(
            cmd, capture_output=True, text=True,
            timeout=time_budget + 30, check=False)
    except subprocess.TimeoutExpired as ex:
        raise RuntimeError(
            f"dual-uplink binary hung past {time_budget + 30}s") from ex
    if proc.returncode != 0:
        raise RuntimeError(
            f"dual-uplink binary exited {proc.returncode}: "
            f"{proc.stderr.strip()}\n{proc.stdout[-2000:]}")
    return _parse_output(proc.stdout)


# ---------- Independent topology verification ----------


def parse_topology(topology_file: str) -> Tuple[List[str], Dict[str, List[str]]]:
    """Return (machine order, machine -> [leaf switches]) matching C++ order.

    Machines and leaf switches are numbered by first appearance to mirror the
    C++ parser exactly. Enforces "1 or 2 distinct leaf switches per machine".
    """
    order: List[str] = []
    seen: Dict[str, List[str]] = {}
    with open(topology_file) as fin:
        for line in fin:
            parts = line.split()
            if len(parts) < 3:
                continue
            name, _nodeid, leaf = parts[0], parts[1], parts[2]
            if not leaf.startswith("leaf"):
                continue
            if name not in seen:
                order.append(name)
                seen[name] = []
            if leaf not in seen[name]:
                seen[name].append(leaf)
    if not order:
        raise ValueError(
            f"topology file {topology_file!r} contains no valid leaf-switch entries")
    for name, leaves in seen.items():
        if len(leaves) not in (1, 2):
            raise ValueError(
                f"machine {name!r} has {len(leaves)} switches, expected 1 or 2")
    return order, seen


def verify(result: DualUplinkResult, topology_file: str) -> List[str]:
    """Cross-check the parsed result against the raw topology and BIBD rules.

    All errors are collected and returned. An empty list means the placement
    is fully valid.
    """
    errors: List[str] = []
    order, per_machine = parse_topology(topology_file)

    if result.v <= 0 or result.S <= 0 or result.G <= 0:
        errors.append(
            f"invalid header counts: v={result.v}, S={result.S}, G={result.G}")
    if len(result.groups) != result.G:
        errors.append(
            f"expected {result.G} sub-groups, got {len(result.groups)}")

    # ---- Sanity: names and counts match C++ output ----
    if len(order) != result.v:
        errors.append(
            f"topology has {len(order)} machines but C++ reports v={result.v}")
    for i, name in enumerate(order):
        if i >= len(result.machine_names):
            break
        if name != result.machine_names[i]:
            errors.append(
                f"machine order mismatch at index {i}: "
                f"topology={name!r} vs C++={result.machine_names[i]!r}")

    def _valid_sw(s: int) -> bool:
        return 0 <= s < result.S and s < len(result.leaf_names)

    # ---- sw1/sw2 match topology (as sets, order-insensitive) ----
    for i, name in enumerate(order):
        if i >= result.v:
            break
        if i >= len(result.sw1) or i >= len(result.sw2):
            errors.append(f"missing switch assignment for node {i} ({name!r})")
            continue
        expected = per_machine[name]
        got_ids = [result.sw1[i], result.sw2[i]]
        bad_ids = [s for s in got_ids if not _valid_sw(s)]
        if bad_ids:
            errors.append(
                f"node {i} ({name!r}) has invalid switch id(s) {got_ids} "
                f"(expected in [0, {result.S}))")
            continue
        got_names = [result.leaf_names[s] for s in got_ids]
        # Single-homed reports sw1==sw2; dual reports two distinct.
        got_set = set(got_names)
        exp_set = set(expected)
        if got_set != exp_set:
            errors.append(
                f"switch mismatch for {name!r}: topology={sorted(exp_set)}, "
                f"C++={sorted(got_set)}")
        if len(expected) == 1 and result.sw1[i] != result.sw2[i]:
            errors.append(
                f"single-homed machine {name!r} reported as dual by C++")

    # ---- Partition covers each node exactly once with correct size ----
    seen_nodes: Dict[int, int] = {}
    for g, nodes in enumerate(result.groups):
        if len(nodes) != result.group_size:
            errors.append(
                f"group {g} has {len(nodes)} nodes, expected {result.group_size}")
        for i in nodes:
            if i in seen_nodes:
                errors.append(
                    f"node {i} in multiple groups: {seen_nodes[i]} and {g}")
            seen_nodes[i] = g
    for i in range(max(0, result.v)):
        if i not in seen_nodes:
            errors.append(f"node {i} missing from partition")

    # ---- Per (group, switch) load <= CAP ----
    for g, nodes in enumerate(result.groups):
        load = [0] * max(0, result.S)
        for i in nodes:
            s1 = result.sw1[i] if 0 <= i < len(result.sw1) else -1
            s2 = result.sw2[i] if 0 <= i < len(result.sw2) else -1
            if _valid_sw(s1):
                load[s1] += 1
            if _valid_sw(s2) and s2 != s1:
                load[s2] += 1
        for s, c in enumerate(load):
            if c > result.CAP:
                errors.append(
                    f"group {g} switch {result.leaf_names[s]}: load={c} "
                    f"> CAP={result.CAP}")

    # ---- Per-node row degree == r; per-EC k; per (EC, switch) <= T ----
    for g, nodes in enumerate(result.groups):
        col_members: Dict[int, List[int]] = {j: [] for j in range(max(0, result.b))}
        for i in nodes:
            rs = result.row_sets.get(i, [])
            if len(rs) != result.r:
                errors.append(
                    f"group {g} node {i}: {len(rs)} EC groups, expected r={result.r}")
            seen_ec: set[int] = set()
            for j in rs:
                if j in seen_ec:
                    errors.append(
                        f"group {g} node {i}: duplicate EC id {j}")
                    continue
                seen_ec.add(j)
                if not (0 <= j < result.b):
                    errors.append(
                        f"group {g} node {i}: EC id {j} out of range [0,{result.b})")
                else:
                    col_members[j].append(i)
        for j, members in col_members.items():
            if len(members) != result.k:
                errors.append(
                    f"group {g} EC {j}: size={len(members)}, expected k={result.k}")
            sw_load: Dict[int, int] = {}
            for i in members:
                s1 = result.sw1[i] if 0 <= i < len(result.sw1) else -1
                s2 = result.sw2[i] if 0 <= i < len(result.sw2) else -1
                if _valid_sw(s1):
                    sw_load[s1] = sw_load.get(s1, 0) + 1
                if _valid_sw(s2) and s2 != s1:
                    sw_load[s2] = sw_load.get(s2, 0) + 1
            for s, c in sw_load.items():
                if c > result.T:
                    errors.append(
                        f"group {g} EC {j} switch {result.leaf_names[s]}: "
                        f"load={c} > T={result.T}")

    return errors


# ---------- CSV emission ----------


def write_csv(result: DualUplinkResult, path: str) -> None:
    """One row per node with group, both switches, and its EC-group list."""
    with open(path, "w", newline="") as fout:
        w = csv.writer(fout)
        w.writerow([
            "node_id", "node_name", "sub_group",
            "sw1_id", "sw1_name", "sw2_id", "sw2_name",
            "ec_groups",
        ])
        node_to_group: Dict[int, int] = {}
        for g, nodes in enumerate(result.groups):
            for i in nodes:
                node_to_group[i] = g
        for i in range(result.v):
            g = node_to_group.get(i, -1)
            rs = result.row_sets.get(i, [])
            w.writerow([
                i, result.machine_names[i], g,
                result.sw1[i], result.leaf_names[result.sw1[i]],
                result.sw2[i], result.leaf_names[result.sw2[i]],
                ",".join(str(x) for x in sorted(rs)),
            ])


# ---------- HTML visualization ----------


def _switch_palette(S: int) -> List[str]:
    """Return S distinct hex colours, cycling well-separated qualitative sets."""
    import plotly.colors as pc  # local: avoids import at module load for CLI --help
    base = (
        pc.qualitative.Bold + pc.qualitative.Vivid + pc.qualitative.Prism
        + pc.qualitative.Safe + pc.qualitative.Dark24 + pc.qualitative.Light24
    )
    return [base[i % len(base)] for i in range(S)]


def _to_rgba(color: str, alpha: float) -> str:
    """Convert '#rrggbb' / '#rgb' / 'rgb(r,g,b)' to 'rgba(r,g,b,alpha)'."""
    c = color.strip()
    if c.startswith("rgb(") and c.endswith(")"):
        return f"rgba({c[4:-1]},{alpha})"
    if c.startswith("#"):
        h = c[1:]
        if len(h) == 3:
            h = "".join(ch * 2 for ch in h)
        r, g, b = int(h[0:2], 16), int(h[2:4], 16), int(h[4:6], 16)
        return f"rgba({r},{g},{b},{alpha})"
    # Fallback: hope plotly can parse it.
    return c


def write_html(result: DualUplinkResult, path: str, title: str = "") -> None:
    """Emit one plotly HTML with G stacked incidence matrices and a switch
    dropdown that highlights every node column belonging to the picked switch.

    Within each sub-group nodes are re-ordered by (sw1, sw2, node_id) so
    same-switch nodes cluster on the x-axis; highlight rectangles then form
    contiguous coloured bands.
    """
    import plotly.graph_objects as go  # noqa: WPS433
    from plotly.subplots import make_subplots

    G = result.G
    b = result.b
    group_size = result.group_size

    # Per-group ordered node list (local index -> global node id).
    local_order: List[List[int]] = []
    for g in range(G):
        nodes = sorted(
            result.groups[g],
            key=lambda i: (result.sw1[i], result.sw2[i], i))
        local_order.append(nodes)

    def _dist_stats(dist: Dict[int, int]) -> Tuple[int, float, int, int]:
        """Return (min_lambda, avg_lambda, max_lambda, num_pairs) from a
        {lambda: pair_count} distribution. If empty, returns zeros."""
        if not dist:
            return 0, 0.0, 0, 0
        total_pairs = sum(dist.values())
        total_lambda = sum(lam * cnt for lam, cnt in dist.items())
        return (min(dist), total_lambda / total_pairs, max(dist), total_pairs)

    # Order switches by the numeric suffix of their leaf name so leaf2
    # precedes leaf10 (dictionary sort would flip them). Fall back to the
    # switch id when the name lacks a number.
    def _leaf_key(s: int) -> Tuple[int, str]:
        m = re.search(r"(\d+)", result.leaf_names[s])
        return (int(m.group(1)) if m else 10**9, result.leaf_names[s])

    # Per-sub-group switch set (union of sw1 & sw2 across its nodes).
    group_switches: List[List[int]] = []
    for g in range(G):
        sset: set = set()
        for node in result.groups[g]:
            sset.add(result.sw1[node])
            sset.add(result.sw2[node])
        group_switches.append(sorted(sset, key=_leaf_key))

    subplot_titles = []
    for g in range(G):
        lmin, lavg, lmax, _ = _dist_stats(result.group_dists[g])
        sw_names = [result.leaf_names[s] for s in group_switches[g]]
        subplot_titles.append(
            f"Sub-group {g} — violations={result.group_violations[g]}, "
            f"λ min/avg/max = {lmin}/{lavg:.2f}/{lmax} "
            f"(range={result.group_lam_ranges[g]}), "
            f"nodes={len(result.groups[g])}, "
            f"switches={len(group_switches[g])}"
            f"<br><sub>[{', '.join(sw_names)}]</sub>")

    # Overall stats: merge every sub-group's pair distribution.
    overall_dist: Dict[int, int] = {}
    for d in result.group_dists:
        for lam, cnt in d.items():
            overall_dist[lam] = overall_dist.get(lam, 0) + cnt
    overall_lmin, overall_lavg, overall_lmax, overall_pairs = _dist_stats(overall_dist)

    # Reserve some vertical margin per subplot; heavy y-axis (b tick labels).
    # Each matrix should be tall enough to read individual EC rows comfortably.
    row_height = max(340, min(780, 9 * b + 200))
    # Generous inter-subplot gap so titles/axes don't crowd each other, while
    # respecting Plotly's 1 / (G - 1) upper bound when G >= 30.
    max_v_spacing = 0.08 if G <= 1 else min(0.08, 0.85 / (G - 1))
    v_spacing = min(max_v_spacing, max(0.035, 0.28 / max(1, G)))
    fig = make_subplots(
        rows=G, cols=1,
        subplot_titles=subplot_titles,
        vertical_spacing=v_spacing,
    )

    # --- Main scatter of placements per sub-group ---
    for g in range(G):
        xs, ys, hover = [], [], []
        for local_i, node in enumerate(local_order[g]):
            for ec in result.row_sets.get(node, []):
                xs.append(local_i + 1)
                ys.append(ec + 1)
                hover.append(
                    f"node #{node} ({result.machine_names[node]})<br>"
                    f"EC group {ec}<br>"
                    f"sw1 = {result.leaf_names[result.sw1[node]]}<br>"
                    f"sw2 = {result.leaf_names[result.sw2[node]]}")
        fig.add_trace(
            go.Scatter(
                x=xs, y=ys, mode="markers",
                marker=dict(size=6, color="#1f77b4"),
                text=hover, hoverinfo="text",
                showlegend=False,
                name=f"group {g}",
            ),
            row=g + 1, col=1)

    # --- Per-switch highlight rectangles as fill="toself" traces ---
    # Rendering each switch as one trace per sub-group and grouping them under
    # a shared ``legendgroup`` lets ``legend.groupclick="togglegroup"`` toggle
    # all rectangles of a switch at once, and multiple switches can be shown
    # simultaneously (unlike the earlier single-select dropdown).
    palette = _switch_palette(result.S)

    # Bucket highlighted column indices per (switch, sub-group).
    switch_group_cols: Dict[int, Dict[int, List[int]]] = {
        s: {} for s in range(result.S)}
    switch_hit_counts: Dict[int, int] = {s: 0 for s in range(result.S)}
    for g in range(G):
        for local_i, node in enumerate(local_order[g]):
            for s in {result.sw1[node], result.sw2[node]}:
                switch_group_cols[s].setdefault(g, []).append(local_i)
                switch_hit_counts[s] += 1

    # Order legend entries by leaf number (leaf1, leaf2, ..., leaf10, ...).
    switch_order = sorted(range(result.S), key=_leaf_key)

    for s in switch_order:
        if switch_hit_counts[s] == 0:
            continue
        colour = palette[s]
        fillcolor = _to_rgba(colour, 0.28)
        legend_name = (
            f"{result.leaf_names[s]} "
            f"({switch_hit_counts[s]} placements, "
            f"{len(switch_group_cols[s])} sub-groups)")
        first_trace_of_switch = True
        for g, cols in switch_group_cols[s].items():
            xs, ys = [], []
            for local_i in cols:
                # Closed rectangle path; None separates disjoint rectangles.
                xs.extend([local_i + 0.5, local_i + 1.5, local_i + 1.5,
                           local_i + 0.5, local_i + 0.5, None])
                ys.extend([0.5, 0.5, b + 0.5, b + 0.5, 0.5, None])
            fig.add_trace(
                go.Scatter(
                    x=xs, y=ys,
                    mode="lines",
                    fill="toself",
                    fillcolor=fillcolor,
                    line=dict(color=colour, width=1.5),
                    name=legend_name,
                    legendgroup=f"sw_{s}",
                    showlegend=first_trace_of_switch,
                    visible="legendonly",  # start hidden; click legend to show
                    hoveron="fills",
                    hoverinfo="name",
                ),
                row=g + 1, col=1)
            first_trace_of_switch = False

    sos_str = f", SA sw_sos={result.sa_sw_sos}" if result.sa_sw_sos >= 0 else ""
    # Trailing &nbsp; on a blank line adds vertical breathing room between the
    # overall-λ subtitle and the first subplot's title.
    full_title = title or (
        f"dual-uplink placement: v={result.v}, S={result.S}, G={G}, "
        f"group_size={group_size}, b={b}, r={result.r}, k={result.k}, "
        f"T={result.T}, CAP={result.CAP}, "
        f"aggregate violations={result.aggregate_violations}{sos_str}<br>"
        f"<span style=\"font-size:15px\">"
        f"overall λ min/avg/max = {overall_lmin}/{overall_lavg:.3f}/"
        f"{overall_lmax} (range={overall_lmax - overall_lmin}) "
        f"across {overall_pairs} node pairs; "
        f"max per-group λ range = {result.max_lam_range}"
        f"</span><br>&nbsp;")
    fig.update_layout(
        title=full_title,
        height=row_height * G + 120,
        legend=dict(
            title=dict(text="Toggle switches<br><sub>(click / shift-click)</sub>"),
            groupclick="togglegroup",
            itemclick="toggle",
            itemdoubleclick="toggleothers",
            x=1.005, xanchor="left",
            y=1.0, yanchor="top",
            bgcolor="#f5f5f5",
            bordercolor="#cccccc",
            borderwidth=1,
        ),
        margin=dict(l=60, r=320, t=170, b=40),
    )
    # Axes: local node index on x (1..group_size), EC on y (1..b).
    for g in range(G):
        fig.update_xaxes(
            title_text="node (local, ordered by (sw1, sw2))",
            tickmode="array",
            tickvals=list(range(1, group_size + 1)),
            range=[0.5, group_size + 0.5],
            row=g + 1, col=1,
        )
        fig.update_yaxes(
            title_text="EC group",
            tickmode="array",
            tickvals=list(range(1, b + 1)),
            range=[0.5, b + 0.5],
            row=g + 1, col=1,
        )
    fig.write_html(path, include_plotlyjs=True)


# ---------- CLI ----------


def _configure_logging(level: str) -> None:
    logging.basicConfig(
        level=getattr(logging, level.upper(), logging.INFO),
        format="%(asctime)s %(levelname)s %(name)s: %(message)s")


def main() -> int:
    p = argparse.ArgumentParser(
        description="Run the dual-uplink tabu binary and produce CSV + HTML.")
    p.add_argument("--topology-file", required=True)
    p.add_argument("--b", type=int, required=True,
                   help="EC groups per sub-group (BIBD b)")
    p.add_argument("--r", type=int, required=True)
    p.add_argument("--k", type=int, required=True)
    p.add_argument("--EC-tolerance", dest="ec_tolerance", type=int, required=True)
    p.add_argument("--CAP", dest="cap", type=int, default=8)
    p.add_argument("--time-budget", type=float, default=30.0)
    p.add_argument("--sa-budget", type=float, default=None)
    p.add_argument("--seed", type=int, default=None)
    p.add_argument("--output-dir", default="output")
    p.add_argument("--csv-name", default="dual_uplink_placement.csv")
    p.add_argument("--html-name", default="dual_uplink_placement.html")
    p.add_argument("--log-level", default="INFO")
    args = p.parse_args()
    _configure_logging(args.log_level)

    os.makedirs(args.output_dir, exist_ok=True)

    result = run_tabu_dual_uplink(
        args.topology_file,
        args.b, args.r, args.k, args.ec_tolerance,
        cap=args.cap,
        time_budget=args.time_budget,
        sa_budget=args.sa_budget,
        seed=args.seed,
    )
    logger.info(
        "C++: v=%d, S=%d, G=%d, group_size=%d, aggregate_violations=%d, "
        "max_lam_range=%d, C++ verification=%s",
        result.v, result.S, result.G, result.group_size,
        result.aggregate_violations, result.max_lam_range,
        "OK" if result.ok else "FAIL",
    )

    errors = verify(result, args.topology_file)
    if errors:
        logger.error("independent verification found %d error(s):", len(errors))
        for e in errors[:20]:
            logger.error("  %s", e)
        if len(errors) > 20:
            logger.error("  ... %d more errors omitted", len(errors) - 20)

    csv_path = os.path.join(args.output_dir, args.csv_name)
    html_path = os.path.join(args.output_dir, args.html_name)
    write_csv(result, csv_path)
    write_html(result, html_path)
    logger.info("wrote CSV: %s", csv_path)
    logger.info("wrote HTML: %s", html_path)

    return 0 if result.ok and not errors and result.aggregate_violations == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
