#!/usr/bin/env python3
"""Estimate annual data loss from overlapping disk failures in continuous time."""

import argparse
import math
import pickle
import warnings
from itertools import combinations


# =============================================================================
# Incidence matrix loading
# =============================================================================

def load_incidence_matrix(filepath):
    """
    Load an incidence matrix from a file. Supports three formats:

    1. Pickle format (.pickle): dict {(disk, group): True, ...}, 1-indexed,
       as output by data_placement.py's save_solution().
    2. CSV matrix format: each row is a block, each column is a node, values are 0 or 1.
    3. Block list format: each row lists node indices (comma-separated) for that block.

    Returns:
        block_masks: list of int bit masks, one per block
        num_nodes: total number of nodes (v)
        num_blocks: total number of blocks (b)
    """
    if filepath.endswith('.pickle'):
        return _load_pickle_format(filepath)

    rows = []
    with open(filepath, 'r') as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            rows.append(line)

    # Try to detect format: if every row has same number of columns and all
    # values are 0 or 1, treat as matrix format.
    is_matrix = True
    num_cols = None
    for row in rows:
        parts = [x.strip() for x in row.split(',')]
        if num_cols is None:
            num_cols = len(parts)
        elif len(parts) != num_cols:
            is_matrix = False
            break
        for p in parts:
            if p not in ('0', '1'):
                is_matrix = False
                break
        if not is_matrix:
            break

    if is_matrix:
        return _load_matrix_format(rows)
    else:
        return _load_list_format(rows)


def _load_pickle_format(filepath):
    """Load incidence matrix from a pickle file: {(disk, group): True, ...}, 1-indexed."""
    with open(filepath, 'rb') as f:
        incidence = pickle.load(f)

    num_nodes = 0
    num_blocks = 0
    for disk, group in incidence.keys():
        if disk > num_nodes:
            num_nodes = disk
        if group > num_blocks:
            num_blocks = group

    block_masks = [0] * num_blocks
    for (disk, group) in incidence.keys():
        block_masks[group - 1] |= (1 << (disk - 1))

    return block_masks, num_nodes, num_blocks


def _load_matrix_format(rows):
    """Load incidence matrix in CSV 0/1 format."""
    matrix = []
    for row in rows:
        parts = [x.strip() for x in row.split(',')]
        matrix.append([int(x) for x in parts])

    num_blocks = len(matrix)
    if num_blocks == 0:
        raise ValueError("Empty incidence matrix")
    num_nodes = len(matrix[0])

    block_masks = []
    for block_row in matrix:
        mask = 0
        for col, val in enumerate(block_row):
            if val:
                mask |= (1 << col)
        block_masks.append(mask)

    return block_masks, num_nodes, num_blocks


def _load_list_format(rows):
    """Load incidence matrix where each row lists node indices."""
    block_masks = []
    max_node_idx = -1

    for row in rows:
        parts = [x.strip() for x in row.split(',')]
        mask = 0
        for p in parts:
            if not p:
                continue
            node_idx = int(p)
            mask |= (1 << node_idx)
            if node_idx > max_node_idx:
                max_node_idx = node_idx
        block_masks.append(mask)

    num_nodes = max_node_idx + 1
    num_blocks = len(block_masks)

    return block_masks, num_nodes, num_blocks


def count_fatal_sets(block_masks, tolerance):
    """Count distinct minimal disk failures that lose at least one block."""
    fatal = set()
    for mask in set(block_masks):
        nodes = (i for i in range(mask.bit_length()) if mask & (1 << i))
        fatal.update(combinations(nodes, tolerance + 1))
    return len(fatal)


def count_nines(loss_prob):
    """Count leading nines without rounding very small losses away in 1 - p."""
    return math.floor(-math.log10(loss_prob)) if loss_prob else math.inf


def compute(block_masks, num_nodes, num_blocks, tolerance, annual_failure_rate,
            replacement_days, num_disks=None):
    """Estimate the probability of any loss across disjoint copies of a placement.

    For each minimal fatal set, any of its t+1 disks can fail last. At that
    instant each of the other t disks is independently under repair with
    probability approximately AFR * mean repair time (in years). Treat these
    rare loss events as a Poisson process over the year.
    """
    if not block_masks or len(block_masks) != num_blocks or num_nodes <= 0:
        raise ValueError("Expected a nonempty incidence matrix with one mask per block")
    if any(mask <= 0 or mask.bit_length() > num_nodes for mask in block_masks):
        raise ValueError("Each block must contain disks within the incidence matrix")
    sizes = {mask.bit_count() for mask in block_masks}
    if not 0 <= tolerance < min(sizes):
        raise ValueError("Tolerance must be non-negative and smaller than every block size")
    if not math.isfinite(annual_failure_rate) or annual_failure_rate < 0:
        raise ValueError("Annual failure rate must be finite and non-negative")
    if not math.isfinite(replacement_days) or replacement_days <= 0:
        raise ValueError("Replacement days must be finite and positive")
    if num_disks is None:
        num_disks = num_nodes
    if num_disks <= 0 or num_disks % num_nodes:
        raise ValueError(f"Disk count must be a positive multiple of {num_nodes}")

    down_prob = annual_failure_rate * (replacement_days / 365.0)
    if tolerance and down_prob >= 1:
        raise ValueError("Continuous-time approximation requires AFR * repair years much less than 1")
    if tolerance and down_prob >= 0.01:
        warnings.warn(
            f"AFR * repair years = {down_prob:g} (>= 0.01). "
            "The rare-event approximation may overestimate the loss rate.",
            RuntimeWarning,
            stacklevel=2,
        )

    placements = num_disks // num_nodes
    fatal_sets = count_fatal_sets(block_masks, tolerance)
    rate_per_set = (tolerance + 1) * annual_failure_rate * down_prob ** tolerance
    placement_rate = fatal_sets * rate_per_set
    annual_loss_rate = placements * placement_rate
    annual_loss_prob = -math.expm1(-annual_loss_rate)

    # Aligned matrices can include blocks of different sizes (e.g. CR and EC).
    block_probs = {
        k: -math.expm1(-math.comb(k, tolerance + 1) * rate_per_set)
        for k in sorted(sizes)
    }
    return {
        'placements': placements,
        'fatal_sets_per_placement': fatal_sets,
        'annual_block_loss_prob': block_probs,
        'annual_placement_loss_prob': -math.expm1(-placement_rate),
        'annual_loss_rate': annual_loss_rate,
        'annual_loss_prob': annual_loss_prob,
        'durability': math.exp(-annual_loss_rate),
        'nines': count_nines(annual_loss_prob),
    }


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="BIBD durability under independent disk failures (continuous-time rare-event approximation)"
    )
    parser.add_argument('-i', '--incidence-file', action='append', required=True,
                        help='Incidence matrix. Repeat for aligned tables with the same tolerance')
    parser.add_argument('-t', '--tolerance', type=int, required=True,
                        help='Number of disk failures each block can tolerate')
    parser.add_argument('-f', '--annual-failure-rate', type=float, default=0.02,
                        help='Failures per disk-year (default: 0.02)')
    parser.add_argument('-d', '--replacement-days', type=float, default=1.0,
                        help='Mean days to restore redundancy, including rebuild (default: 1)')
    parser.add_argument('-N', '--num-disks', type=int,
                        help='Total data disks in disjoint copies of the placement (default: one copy)')
    args = parser.parse_args(argv)

    try:
        masks, num_nodes, _ = load_incidence_matrix(args.incidence_file[0])
        for path in args.incidence_file[1:]:
            extra, width, _ = load_incidence_matrix(path)
            if width != num_nodes:
                raise ValueError("Aligned incidence matrices must have the same number of nodes")
            masks.extend(extra)
        result = compute(masks, num_nodes, len(masks), args.tolerance,
                         args.annual_failure_rate, args.replacement_days, args.num_disks)
    except (OSError, ValueError) as exc:
        parser.error(str(exc))

    print('# BIBD Durability Analysis (continuous-time rare-event approximation)')
    print(f'# nodes per placement (v): {num_nodes}')
    print(f'# blocks per placement (b): {len(masks)}')
    print(f'# tolerance (t): {args.tolerance}')
    print(f'# annual disk failure rate: {args.annual_failure_rate:g}')
    print(f'# mean repair time (days): {args.replacement_days:g}')
    print(f'# total disks: {num_nodes * result["placements"]}')
    print(f'# placements: {result["placements"]}')
    print(f'# fatal sets per placement: {result["fatal_sets_per_placement"]}')
    print()
    for k, prob in result['annual_block_loss_prob'].items():
        label = f'annual_block_loss_prob (k={k})'
        print(f'{label:<32} {prob:.6e}')
    for key in ('annual_placement_loss_prob', 'annual_loss_rate', 'annual_loss_prob'):
        print(f'{key:<32} {result[key]:.6e}')
    print(f'{"durability":<32} {result["durability"]:.17g}')
    print(f'{"nines":<32} {result["nines"]}')


if __name__ == '__main__':
    main()
