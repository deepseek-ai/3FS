#!/usr/bin/env python
"""Verifier for Almost-BIBD solutions.

Given a candidate solution ``row_sets`` (row_sets[i] = set of column indices
assigned to point i), checks row/column sums and reports pairwise concurrence
statistics.

Public API:
    verify(row_sets, v, b, r, k) -> (errors, lam_range, lo, hi, dist_dict)
"""

from collections import Counter


def _compute_lambda(row_sets, v):
    lam = [[0] * v for _ in range(v)]
    for i in range(v):
        si = row_sets[i]
        for j in range(i + 1, v):
            c = len(si & row_sets[j])
            lam[i][j] = c
            lam[j][i] = c
    return lam


def _lambda_counts(lam, v):
    counts = Counter()
    for i in range(v):
        for j in range(i + 1, v):
            counts[lam[i][j]] += 1
    return counts


def _range_extreme(counts):
    """(range, extreme_count) where extreme_count is pairs at min or max."""
    live = [key for key, c in counts.items() if c > 0]
    if not live:
        return 0, 0
    lo, hi = min(live), max(live)
    if lo == hi:
        return 0, counts[lo]
    return hi - lo, counts[lo] + counts[hi]


def verify(row_sets, v, b, r, k):
    """Verify row/column sums and report lambda statistics.

    Returns (errors, lam_range, lam_min, lam_max, dist_dict).
    """
    errors = []
    if len(row_sets) != v:
        errors.append(f"Expected {v} rows, got {len(row_sets)}")

    for i in range(v):
        if len(row_sets[i]) != r:
            errors.append(
                f"Row {i}: expected {r} cols, got {len(row_sets[i])}")

    col_cnt = [0] * b
    for i in range(v):
        for j in row_sets[i]:
            if 0 <= j < b:
                col_cnt[j] += 1
            else:
                errors.append(f"Row {i}: column {j} out of range")
    for j in range(b):
        if col_cnt[j] != k:
            errors.append(f"Column {j}: expected {k}, got {col_cnt[j]}")

    lam = _compute_lambda(row_sets, v)
    counts = _lambda_counts(lam, v)
    lam_range, _ = _range_extreme(counts)
    live = [key for key, c in counts.items() if c > 0]
    lo = min(live) if live else 0
    hi = max(live) if live else 0
    return errors, lam_range, lo, hi, dict(sorted(counts.items()))
