"""Bridge to R's blocksdesign::blocks() for almost-BIBD construction.

Runs Rscript in a subprocess, parses the returned incidence, and exposes a
`blocksdesign_search(v, b, r, k, time_budget)` function with the same return
contract as asymmetric_bibd_tabu_cpp.tabu_search --
    (row_sets, lam_range, dist_dict)
where row_sets[i] is the set of 0-indexed block/group indices containing point i.
On subprocess timeout, returns (None, 999, None) to match tabu_search.

Run `bash scripts/install_r_deps.sh` to set up R and blocksdesign.
Set RSCRIPT to override the Rscript executable.
"""
import os
import shutil
import subprocess

from src.model.bibd_verify import verify


def _rscript():
    """Use the same lookup order as scripts/install_r_deps.sh."""
    return (os.environ.get("RSCRIPT") or shutil.which("Rscript")
            or os.path.expanduser("~/.local/share/data_placement/R/bin/Rscript"))


def blocksdesign_search(v, b, r, k, time_budget=None, seed=None,
                        searches=None, jumps=2):
    """Call R blocksdesign::blocks(v, r, b) and return (row_sets, lam_range, dist).

    Args:
        v, b, r, k: BIBD parameters. Must satisfy v*r == b*k.
        time_budget: subprocess wall-clock cap in seconds (None = no cap).
                     On timeout, returns (None, 999, None) matching tabu_search.
        seed, searches, jumps: forwarded to blocks().
                                 If `searches` is None and `time_budget` is set,
                                 the R script calibrates single-search time on
                                 10 warmup searches (large enough to amortize
                                 blocks() startup, otherwise `per` is
                                 overestimated ~3x) and then reruns blocks()
                                 with the largest `searches` count that fits
                                 the remaining budget (safety margin:
                                 max(5s, 15%)).
                                 If `searches` is None and no budget is given,
                                 falls back to a fixed default of 500.

    Returns:
        (row_sets, lam_range, dist_dict) matching tabu_search's contract, or
        (None, 999, None) on subprocess timeout.
    """
    if v * r != b * k:
        raise ValueError(f"blocksdesign: v*r={v * r} != b*k={b * k}")

    # write.table without row/col names gives a clean CSV of (block, treatment).
    base_opts = [f"treatments={v}", f"replicates={r}", f"blocks={b}", f"jumps={jumps}"]
    if seed is not None:
        base_opts.append(f"seed={seed}")
    base_call = f"list({', '.join(base_opts)})"

    if searches is None and time_budget is not None:
        # Adaptive mode: 10-search calibration in R (enough restarts to amortize
        # blocks() startup so per-search time isn't overestimated ~3x), then
        # rerun sized to the remaining budget. Safety margin covers R startup,
        # I/O, and per-search variance.
        cal_n = 10
        safety = max(5.0, 0.15 * time_budget)
        rcode = (
            "suppressPackageStartupMessages(library(blocksdesign));"
            f"opts <- {base_call};"
            "t0 <- proc.time()[3];"
            f"d <- do.call(blocks, c(opts, list(searches={cal_n})));"
            f"per <- (proc.time()[3] - t0) / {cal_n};"
            f"remaining <- {time_budget} - {safety} - {cal_n}*per;"
            "extra <- if (per > 0) max(0, floor(remaining / per)) else 0;"
            f"if (extra > 0) d <- do.call(blocks, c(opts, list(searches={cal_n}+extra)));"
            "write.table(d$Design[,c('Level_1','treatments')],"
            " sep=',', row.names=FALSE, col.names=FALSE, quote=FALSE)"
        )
    else:
        # Fixed-searches path: caller-supplied count, or 500 fallback when
        # neither `searches` nor `time_budget` gives us anything to size against.
        n = searches if searches is not None else 500
        rcode = (
            "suppressPackageStartupMessages(library(blocksdesign));"
            f"d <- do.call(blocks, c({base_call}, list(searches={n})));"
            "write.table(d$Design[,c('Level_1','treatments')],"
            " sep=',', row.names=FALSE, col.names=FALSE, quote=FALSE)"
        )

    rscript = _rscript()
    try:
        proc = subprocess.run(
            [rscript, "--vanilla", "-e", rcode],
            capture_output=True, text=True, timeout=time_budget,
        )
    except FileNotFoundError as ex:
        raise RuntimeError(
            f"Rscript not found at {rscript}. Set RSCRIPT or run bash scripts/install_r_deps.sh"
        ) from ex
    except subprocess.TimeoutExpired:
        # Same "no solution" signal as tabu_search: (None, 999, None). The
        # caller (_solve_via_search) converts this to SolverTimeout.
        return None, 999, None

    if proc.returncode != 0:
        raise RuntimeError(
            f"blocksdesign Rscript failed (rc={proc.returncode}): "
            f"{proc.stderr.strip()[:500]}"
        )

    # Parse "B<i>,<t>\n" lines into row_sets: point-idx -> set(block-idx).
    row_sets = [set() for _ in range(v)]
    for line in proc.stdout.strip().splitlines():
        block_label, treatment = line.split(",")
        block_idx = int(block_label.lstrip("B")) - 1
        point_idx = int(treatment) - 1
        row_sets[point_idx].add(block_idx)

    # Delegate row/col sum checks and concurrence distribution to the shared
    # verify() helper so tabu_search and blocksdesign_search report identical
    # (lam_range, dist) shapes.
    errors, lam_range, _lo, _hi, dist = verify(row_sets, v, b, r, k)
    if errors:
        raise RuntimeError(f"blocksdesign output invalid: {errors[:5]}")
    return row_sets, lam_range, dist
