#!/usr/bin/env python
"""Tabu Search for cyclic ADS with switch-topology (SW) constraint.

Baseline objective: minimise lambda range of D ⊂ Z_v with |D|=k
(Almost Difference Set). See tabu_search_cyclic_ds.py for the pure-lambda
version.

SW extension: given a heterogeneous per-switch partition of Z_v, the tightest
sliding-window constraint on D is imposed by the *largest* switch --
enforcing the per-switch cap T uniformly over every cyclic window of length
w = max_switch_size makes any smaller-switch window automatically satisfied
(smaller windows contain at most as many D-elements as a superset). For every
start i ∈ Z_v let
    cnt[i] = |D ∩ {i, i+1, ..., i+w-1} mod v|
The violation score is
    violations = sum_i max(0, cnt[i] - T)   (over all v cyclic windows)
Score is (violations, lambda_range) compared lexicographically -- feasibility
first, then peer-traffic balance. Because D ⊂ Z_v has cyclic symmetry, this
w-window formulation is invariant under cyclic shift of D.

Usage:
  uv run python src/model/cyclic_ads_tabu_sw.py --v V --k K
  uv run python src/model/cyclic_ads_tabu_sw.py --v V --k K --max-switch-size W --EC-tolerance T
"""

import argparse
import math
import random
import time
from collections import Counter


def compute_lambda(v, D):
    """Compute lam[d] = |D ∩ (D+d)| for d=1..v-1 (full recompute, O(v*k))."""
    in_D = [False] * v
    for x in D:
        in_D[x] = True
    lam = [0] * v  # lam[0] unused
    for d in range(1, v):
        cnt = 0
        for x in D:
            if in_D[(x + d) % v]:
                cnt += 1
        lam[d] = cnt
    return lam


def lam_to_dist(lam):
    """Convert lam array to {value: count} dict (excluding lam[0]).

    Keys are returned in ascending order so downstream log/print output is
    deterministic and human-readable.
    """
    dist = Counter()
    for d in range(1, len(lam)):
        dist[lam[d]] += 1
    return dict(sorted(dist.items()))


def lam_range(lam):
    """Return (rng, lo, hi) for lam[1:]."""
    vals = set(lam[1:])
    lo, hi = min(vals), max(vals)
    return hi - lo, lo, hi


def move_delta(x_out, y_in, D_set, v):
    """Compute delta[d] for swapping x_out → y_in, O(k)."""
    delta = [0] * v  # delta[0] unused
    # Effect of removing x_out
    for z in D_set:
        if z == x_out:
            continue
        d1 = (x_out - z) % v
        d2 = (z - x_out) % v
        delta[d1] -= 1
        delta[d2] -= 1
    # Effect of adding y_in (with x_out removed)
    for z in D_set:
        if z == x_out:
            continue
        d1 = (y_in - z) % v
        d2 = (z - y_in) % v
        delta[d1] += 1
        delta[d2] += 1
    return delta


def apply_delta(lam, delta):
    """Return new_lam = lam + delta, and its (rng, lo, hi)."""
    lo, hi = 10**9, -10**9
    new_lam = lam[:]  # copy
    for d in range(1, len(lam)):
        new_lam[d] += delta[d]
        if new_lam[d] < lo:
            lo = new_lam[d]
        if new_lam[d] > hi:
            hi = new_lam[d]
    rng = hi - lo
    return new_lam, rng, lo, hi


# ---------------- switch-topology helpers ----------------

def compute_window_counts(D_set, v, w):
    """cnts[i] = |D ∩ {i, i+1, ..., i+w-1} mod v| for i in 0..v-1.

    Built via a length-v circular slide over an in_D bitmap, O(v).
    """
    in_D = [False] * v
    for x in D_set:
        in_D[x] = True
    cnts = [0] * v
    c = 0
    for j in range(w):
        if in_D[j]:
            c += 1
    cnts[0] = c
    # sliding: cnts[i] = cnts[i-1] + in_D[(i-1+w) % v] - in_D[i-1]
    for i in range(1, v):
        c += (1 if in_D[(i - 1 + w) % v] else 0) - (1 if in_D[i - 1] else 0)
        cnts[i] = c
    return cnts


def violations_of(cnts, ec_tolerance):
    """sum_i max(0, cnts[i] - ec_tolerance) over all cyclic windows."""
    viol = 0
    for c in cnts:
        if c > ec_tolerance:
            viol += c - ec_tolerance
    return viol


def window_swap_viol_delta(cnts, x_out, y_in, w, v, ec_tolerance):
    """Violation delta for swap x_out (∈ D) ↔ y_in (∉ D).

    Element z ∈ Z_v participates in the w windows starting at
    {(z - j) mod v : j = 0..w-1}. Removing x_out decreases those w counts by
    1; adding y_in increases another w counts. Windows containing both
    receive delta = 0. Total cost O(w) per call.
    """
    # Aggregate per-window deltas.
    delta_map = {}
    for j in range(w):
        i = (x_out - j) % v
        delta_map[i] = delta_map.get(i, 0) - 1
    for j in range(w):
        i = (y_in - j) % v
        delta_map[i] = delta_map.get(i, 0) + 1
    d_viol = 0
    for i, d in delta_map.items():
        if d == 0:
            continue
        old = cnts[i]
        d_viol += max(0, old + d - ec_tolerance) - max(0, old - ec_tolerance)
    return d_viol


def apply_window_swap(cnts, x_out, y_in, w, v):
    """Update cnts in place for the swap x_out ↔ y_in (O(w))."""
    for j in range(w):
        i = (x_out - j) % v
        cnts[i] -= 1
    for j in range(w):
        i = (y_in - j) % v
        cnts[i] += 1


def tabu_search(v, k, max_iterations=3000, tabu_tenure_base=12, seed=None,
                verbose=False, max_switch_size=None, ec_tolerance=None):
    """Single-run tabu search minimising (violations, lambda_range).

    Neighborhood: swap x ∈ D ↔ y ∉ D (x, y ∈ Z_v \\ {0}).
    Tabu: when x is swapped OUT, forbid re-inserting x for T iterations.
    Score: (violations, range) compared lexicographically; violations = 0
           whenever no window constraint is active (pure ADS mode).
    Aspiration: accept tabu move if it yields strictly better (viol, range)
                than any solution found so far in this run.

    ``max_switch_size`` is the sliding-window width w (the largest switch's
    size, which dominates the per-switch cap). Default None (or w >= v)
    collapses to a pure-ADS search (window covers all of Z_v, T=k never
    violated); ec_tolerance=None also falls back to k.

    Returns dict with keys: D, range, viol, dist, lam, iters.
    """
    if seed is not None:
        random.seed(seed)

    if ec_tolerance is None:
        ec_tolerance = k
    use_sw = max_switch_size is not None and max_switch_size < v
    w = max_switch_size if use_sw else 0

    universe = list(range(1, v))  # Z_v \ {0}

    # ---- initialise ----
    D = set(random.sample(universe, k))
    lam = compute_lambda(v, D)
    cur_range, cur_lo, cur_hi = lam_range(lam)
    if use_sw:
        win_cnts = compute_window_counts(D, v, w)
        cur_viol = violations_of(win_cnts, ec_tolerance)
    else:
        win_cnts = None
        cur_viol = 0

    best_D = set(D)
    best_range = cur_range
    best_viol = cur_viol
    best_lam = lam[:]

    # Working lists for neighbourhood enumeration
    D_list = list(D)
    not_D_list = [i for i in universe if i not in D]

    tabu = {}          # element → iteration until which forbidden
    tenure = tabu_tenure_base
    stuck_count = 0

    for it in range(max_iterations):
        # Periodic tenure perturbation
        if it % 150 == 0:
            tenure = max(4, tabu_tenure_base + random.randint(-4, 4))

        best_move = None       # (x_out, y_in)
        best_move_key = (10**9, 10**9)  # (viol, range) lex; carries winning
                                        # move's stats so we can skip a
                                        # recompute after applying the move.
        best_move_lam = None   # None <=> stuck-branch perturb; triggers full
                               # lam/viol recompute below.

        # ---- evaluate all swaps ----
        for x_out in D_list:
            for y_in in not_D_list:
                is_tabu = y_in in tabu and tabu[y_in] >= it

                delta = move_delta(x_out, y_in, D, v)
                new_lam, new_range, _, _ = apply_delta(lam, delta)
                if use_sw:
                    vdelta = window_swap_viol_delta(
                        win_cnts, x_out, y_in, w, v, ec_tolerance)
                    new_viol = cur_viol + vdelta
                else:
                    new_viol = 0
                key = (new_viol, new_range)

                if key < best_move_key:
                    if not is_tabu:
                        best_move_key = key
                        best_move = (x_out, y_in)
                        best_move_lam = new_lam
                    elif key < (best_viol, best_range):
                        # aspiration: tabu move beats global best
                        best_move_key = key
                        best_move = (x_out, y_in)
                        best_move_lam = new_lam

        # ---- handle stuck case ----
        if best_move is None:
            stuck_count += 1
            if best_viol == 0 and best_range <= 1:
                break
            # Diversify: accept best admissible or random perturb
            # Reset tabu list and pick a random move
            if stuck_count >= 3:
                tabu.clear()
            x_out = random.choice(D_list)
            y_in = random.choice(not_D_list)
            best_move = (x_out, y_in)
            best_move_lam = None  # sentinel: force full recompute below
        else:
            stuck_count = 0

        # ---- apply move ----
        x_out, y_in = best_move
        D.remove(x_out)
        D.add(y_in)

        if use_sw:
            apply_window_swap(win_cnts, x_out, y_in, w, v)

        if best_move_lam is not None:
            # Winning move: reuse the (viol, range) we already computed.
            lam = best_move_lam
            cur_viol, cur_range = best_move_key
        else:
            # Stuck-branch perturb: no cached lam/delta, recompute from D.
            lam = compute_lambda(v, D)
            cur_range, _, _ = lam_range(lam)
            if use_sw:
                cur_viol = violations_of(win_cnts, ec_tolerance)

        # Update working lists
        D_list = list(D)
        not_D_list.remove(y_in)
        not_D_list.append(x_out)

        # Update tabu: forbid re-inserting x_out
        tabu[x_out] = it + tenure

        # ---- update global best ----
        if (cur_viol, cur_range) < (best_viol, best_range):
            best_range = cur_range
            best_viol = cur_viol
            best_D = set(D)
            best_lam = lam[:]

            if verbose and it % 500 == 0:
                print(f"    iter {it}: viol={best_viol}, range={best_range}, "
                      f"dist={lam_to_dist(best_lam)}")

            if best_viol == 0 and best_range <= 1:
                break

    return {
        "D": best_D,
        "range": best_range,
        "viol": best_viol,
        "dist": lam_to_dist(best_lam),
        "lam": best_lam,
        "iters": it + 1,
    }


def tabu_search_multistart(v, k, n_restarts=20, max_iterations=3000,
                           tabu_tenure_base=12, time_budget=120.0,
                           verbose=False, max_switch_size=None,
                           ec_tolerance=None, base_seed=42):
    """Multi-start tabu search.

    Defaults max_switch_size=None, ec_tolerance=None (→ k) collapse to a
    pure-ADS search. ``base_seed`` seeds restart r with ``base_seed + r*137``
    (backward-compatible default keeps the old ``42 + r*137`` sequence).
    Returns dict with keys:
        D, range, viol, dist, lam, iters, elapsed, results
    where results is a list of (viol, rng, dist, iters) per restart.
    """
    if ec_tolerance is None:
        ec_tolerance = k
    t0 = time.monotonic()
    best_D = None
    best_range = 10**9
    best_viol = 10**9
    best_dist = None
    best_lam = None
    total_iters = 0
    results = []

    for run_id in range(n_restarts):
        if time.monotonic() - t0 > time_budget:
            print(f"  time budget exhausted after {run_id} restarts")
            break

        seed = base_seed + run_id * 137
        res = tabu_search(
            v, k,
            max_iterations=max_iterations,
            tabu_tenure_base=tabu_tenure_base,
            seed=seed,
            verbose=verbose,
            max_switch_size=max_switch_size,
            ec_tolerance=ec_tolerance,
        )
        D, rng, viol = res["D"], res["range"], res["viol"]
        dist, lam, iters = res["dist"], res["lam"], res["iters"]
        total_iters += iters
        results.append((viol, rng, dist, iters))

        if (viol, rng) < (best_viol, best_range):
            best_range = rng
            best_viol = viol
            best_D = D
            best_dist = dist
            best_lam = lam

        detail = f"dist={dict(sorted(dist.items()))}" if len(dist) <= 6 else f"{len(dist)} distinct values"
        print(f"  restart {run_id:3d}: viol={viol}, range={rng}, {detail}, "
              f"iters={iters}")

        if best_viol == 0 and best_range <= 1:
            print(f"  -> feasible ADS found (viol=0, range<=1), stopping early")
            break

    elapsed = time.monotonic() - t0
    return {
        "D": best_D,
        "range": best_range,
        "viol": best_viol,
        "dist": best_dist,
        "lam": best_lam,
        "iters": total_iters,
        "elapsed": elapsed,
        "results": results,
    }


def verify(v, k, D, max_switch_size=None, ec_tolerance=None):
    """Verify the difference set against full recompute of lambda / switch counts."""
    lam = compute_lambda(v, D)
    dist = lam_to_dist(lam)
    rng, lo, hi = lam_range(lam)
    total = sum(lam[1:])
    expected = k * (k - 1)

    print(f"\nVerification (full recompute):")
    print(f"  v={v}, k={k}")
    print(f"  D = {sorted(D)}  (len={len(D)})")
    print(f"  lambda distribution: {dict(sorted(dist.items()))}")
    print(f"  lambda range: {rng}  (min={lo}, max={hi})")
    print(f"  sum lambda(d) = {total}  (expected: {expected})")
    print(f"  mean lambda   = {total / (v - 1):.4f}  (expected: {expected / (v - 1):.4f})")

    if total != expected:
        print(f"  *** WARNING: sum mismatch! ***")

    if rng == 0:
        print(f"  -> Exact ({v},{k},{lo})-difference set!")
    elif rng == 1:
        lo_cnt = dist[lo]
        print(f"  -> (v={v}, k={k}, λ={lo}, t={lo_cnt})-ADS  (λ+1={hi}, count={dist[hi]})")

    viol = 0
    if max_switch_size is not None and max_switch_size < v:
        w = max_switch_size
        cnts = compute_window_counts(D, v, w)
        viol = violations_of(cnts, ec_tolerance)
        max_c = max(cnts)
        over_windows = sum(1 for c in cnts if c > ec_tolerance)
        print(f"  cyclic windows: w=max_switch_size={w}, T={ec_tolerance}, "
              f"num_windows={v}")
        print(f"  window counts: max={max_c}, "
              f"overflow windows={over_windows}/{v}")
        print(f"  violations (sum of overflow beyond T): {viol}")
        if viol == 0:
            print(f"  -> feasible: every length-{w} cyclic window has <= {ec_tolerance} elements")

    return rng, viol


def main():
    ap = argparse.ArgumentParser(description=__doc__,
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--v", type=int, required=True,
                    help="Number of storage nodes v (modulus of Z_v)")
    ap.add_argument("--k", type=int, required=True,
                    help="Subset size k = |D|; the erasure-coding group size")
    ap.add_argument("--restarts", type=int, default=100,
                    help="multi-start restarts (default: 100; time-budget "
                         "typically caps this well below the limit)")
    ap.add_argument("--iterations", type=int, default=1500,
                    help="tabu iterations per restart (default: 1500; "
                         "empirically enough to hit the range plateau for "
                         "most configs, favouring restart diversity over "
                         "per-restart depth)")
    ap.add_argument("--tenure", type=int, default=12,
                    help="base tabu tenure (default: 12)")
    ap.add_argument("--time-budget", type=float, default=180.0,
                    help="time budget in seconds (default: 180)")
    ap.add_argument("--seed", type=int, default=42,
                    help="master random seed")
    ap.add_argument("--verbose", action="store_true",
                    help="verbose per-iteration logging")
    ap.add_argument("--max-switch-size", dest="max_switch_size", type=int,
                    default=None,
                    help="Largest per-switch size w. When set (and < v), the "
                         "cyclic-ADS search adds a hard per-switch count cap "
                         "T (--EC-tolerance) enforced uniformly over every "
                         "cyclic window of length w in Z_v -- a "
                         "cyclic-shift-invariant tightening of "
                         "data_placement.py's per-(group, switch) constraint "
                         "(only the largest switch matters, since smaller "
                         "windows are dominated).")
    ap.add_argument("--EC-tolerance", dest="ec_tolerance", type=int, default=None,
                    help="Hard cap T on |D ∩ W| for every length-w cyclic "
                         "window W in Z_v. Required when --max-switch-size "
                         "is set.")
    args = ap.parse_args()

    if args.max_switch_size is not None and args.ec_tolerance is None:
        ap.error("--EC-tolerance is required when --max-switch-size is set")
    if args.max_switch_size is not None:
        if args.max_switch_size <= 0 or args.max_switch_size > args.v:
            ap.error(
                f"--max-switch-size must be in [1, v={args.v}], got "
                f"{args.max_switch_size}")
        # Each x in D lies in exactly w windows, so sum_i cnt[i] = k * w.
        # Feasibility requires every cnt[i] <= T, hence k * w <= v * T
        # (necessary but not sufficient).
        w_ = args.max_switch_size
        if args.k * w_ > args.v * args.ec_tolerance:
            ap.error(
                f"infeasible switch config: k*w = {args.k}*{w_} = "
                f"{args.k * w_} exceeds v*T = {args.v}*{args.ec_tolerance} "
                f"= {args.v * args.ec_tolerance}; every length-{w_} cyclic "
                f"window is capped at {args.ec_tolerance}")

    random.seed(args.seed)

    v, k = args.v, args.k
    target_mean = k * (k - 1) / (v - 1)
    total_combos = math.comb(v - 1, k)

    print(f"Tabu Search — Cyclic Difference Set (Almost Difference Set)")
    print(f"  v={v}, k={k}")
    print(f"  C(v-1, k) = C({v-1}, {k}) ≈ {total_combos:.2e}")
    print(f"  sum lambda(d) = k(k-1) = {k * (k - 1)}")
    print(f"  target mean    = {target_mean:.4f}")
    if target_mean == int(target_mean):
        print(f"  exact DS target: lambda = {int(target_mean)}")
    else:
        lo_lam = int(target_mean)
        hi_lam = lo_lam + 1
        hi_count = k * (k - 1) - lo_lam * (v - 1)
        lo_count = v - 1 - hi_count
        print(f"  ideal ADS: λ={lo_lam} ({lo_count} offsets), λ+1={hi_lam} ({hi_count} offsets)")
    print(f"  restarts={args.restarts}, iters/restart={args.iterations}")
    print(f"  base tabu tenure={args.tenure}, time budget={args.time_budget}s")
    if args.max_switch_size is not None:
        w = args.max_switch_size
        print(f"  cyclic-window constraint: w=max_switch_size={w}, "
              f"T={args.ec_tolerance}, {v} windows in Z_v")
    print()

    result = tabu_search_multistart(
        v, k,
        n_restarts=args.restarts,
        max_iterations=args.iterations,
        tabu_tenure_base=args.tenure,
        time_budget=args.time_budget,
        verbose=args.verbose,
        max_switch_size=args.max_switch_size,
        ec_tolerance=args.ec_tolerance,
    )
    best_D = result["D"]
    best_range = result["range"]
    best_viol = result["viol"]
    best_dist = result["dist"]
    total_iters = result["iters"]
    elapsed = result["elapsed"]
    results = result["results"]

    print(f"\n{'=' * 60}")
    print(f"Summary:")
    print(f"  best violations: {best_viol}")
    print(f"  best range: {best_range}")
    print(f"  best distribution: {dict(sorted(best_dist.items())) if best_dist else 'N/A'}")
    print(f"  total tabu iterations: {total_iters}")
    print(f"  elapsed: {elapsed:.1f}s")
    print(f"  restarts completed: {len(results)}")
    key_counts = Counter((viol, rng) for viol, rng, _, _ in results)
    print(f"  (viol, range) distribution: {dict(sorted(key_counts.items()))}")

    if best_D is not None:
        vrng, vviol = verify(v, k, best_D,
                             max_switch_size=args.max_switch_size,
                             ec_tolerance=args.ec_tolerance)
        assert vrng == best_range, \
            f"BUG: reported range {best_range} != verified range {vrng}"
        assert vviol == best_viol, \
            f"BUG: reported viol {best_viol} != verified viol {vviol}"
        print(f"  verify: OK")

    ok = (best_viol == 0) and (best_range <= 1)
    return 0 if ok else 1


if __name__ == "__main__":
    raise SystemExit(main())
