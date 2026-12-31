#!/usr/bin/env python
"""Per-disk write load if a failed disk's EC groups fell back to their CR chains (what-if).

When one disk fails, every EC group with a shard on it is affected. This script models a
hypothetical fallback: while the disk is down, all writes to those groups are stored on the
groups' CR chains (R replicas) instead of being encoded onto the EC groups. It reports the
resulting write load for every possible single-disk failure.

Model:
  - Unit: 1 = the large-data write traffic of one CR chain (assumed equal for all CR chains).
  - CR chain i -> EC group g = i // cr_group_size -> EC chains [W*g, W*g + W), W = k + m.
  - A group serves cr_group_size units; each of its W shards gets cr_group_size / k.
  - On fallback, each affected group's shards on surviving disks stop receiving writes, and each
    replica of its CR chains gets +1. Replicas on the failed disk are dropped.

Reads gen_chain_table.py outputs: generated_chain_table.csv (chain order), generated_chains.csv
(chain -> targets) and create_target_cmd.txt (target -> node, disk). Batches are concatenated in
deployment order, as in visualize_chain_table.py.

Usage after running scripts/solve_demo.sh:
  uv run python src/setup/ec_cr_fallback_load.py \\
      --cr_dir output/demo/DataPlacementModel-CR-v_5-b_10-r_6-k_3-λ_3-lb_1-ub_0 \\
      --ec_dir output/demo/DataPlacementModel-EC-v_5-b_5-r_5-k_5-λ_5-lb_1-ub_0 \\
      --batch 1001-1005 --cr_group_size 2 --data_fragments 3
"""
import argparse
import csv
import os
import re
from collections import Counter, defaultdict
from typing import Dict, List, Tuple

Disk = Tuple[int, int]  # (node id, disk index)

TARGET_RE = re.compile(r"--node-id (\d+) --disk-index (\d+) --target-id (\d+) --chain-id (\d+)")


def load_chains(table_dir: str, batches: List[str]) -> List[List[Disk]]:
  """Chains in table order (batches concatenated), each as the list of disks of its targets."""
  chains = []
  for batch in batches:
    path = os.path.join(table_dir, batch)
    target_disk = {}
    with open(os.path.join(path, "create_target_cmd.txt")) as f:
      for line in f:
        m = TARGET_RE.search(line)
        if m:
          target_disk[m.group(3)] = (int(m.group(1)), int(m.group(2)))
    with open(os.path.join(path, "generated_chains.csv")) as f:
      targets = {row[0]: row[1:] for row in list(csv.reader(f))[1:]}
    with open(os.path.join(path, "generated_chain_table.csv")) as f:
      order = [row[0] for row in list(csv.reader(f))[1:]]
    chains += [[target_disk[t] for t in targets[c]] for c in order]
  return chains


def analyze(cr: List[List[Disk]], ec: List[List[Disk]], cr_group_size: int, k: int):
  group_width = len(ec) * cr_group_size // len(cr)
  shard = cr_group_size / k
  ec_on: Dict[Disk, List[int]] = defaultdict(list)
  for j, chain in enumerate(ec):
    ec_on[chain[0]].append(j)
  # Count in units of 1/k so that CR writes and fractional EC writes cancel exactly.
  normal_units = {d: len(chains) * cr_group_size for d, chains in ec_on.items()}

  hottest, per_failure, changed = Counter(), Counter(), Counter()
  for failed in ec_on:
    groups = {j // group_width for j in ec_on[failed]}
    gain = Counter(d for g in groups for i in range(cr_group_size * g, cr_group_size * (g + 1))
                   for d in cr[i] if d != failed)
    lose = Counter(ec[j][0] for g in groups for j in range(group_width * g, group_width * (g + 1))
                   if ec[j][0] != failed)
    delta = {d: k * gain[d] - cr_group_size * lose[d] for d in set(gain) | set(lose)}
    # All untouched survivors run at 1x. Include one without scanning every disk per failure.
    if len(delta) < len(normal_units) - 1:
      untouched = next(d for d in normal_units if d != failed and d not in delta)
      delta[untouched] = 0
    hot = max(delta, key=lambda d: delta[d] / normal_units[d])
    load = normal_units[hot] + delta[hot]
    hottest[(gain[hot], lose[hot], load / k, load / normal_units[hot],
             delta[hot] / normal_units[failed])] += 1
    extra = sum(delta.values())
    per_failure[(sum(gain.values()), sum(lose.values()), extra / k, extra / normal_units[failed])] += 1
    changed[sum(value != 0 for value in delta.values())] += 1
  normal = {d: units / k for d, units in normal_units.items()}
  return group_width, shard, normal, hottest, per_failure, changed


def main():
  parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
  parser.add_argument("--cr_dir", required=True, help="CR DataPlacementModel output dir")
  parser.add_argument("--ec_dir", required=True, help="EC DataPlacementModel output dir")
  parser.add_argument("--batch", action="append", required=True,
                      help="gen_chain_table.py output subdir (e.g. 10001-10125); repeat in deployment order")
  parser.add_argument("--cr_group_size", type=int, required=True, help="CR chains per EC group")
  parser.add_argument("--data_fragments", type=int, nargs="+", required=True,
                      help="k of EC k+m; several values compare splits of the same group width")
  args = parser.parse_args()

  cr = load_chains(args.cr_dir, args.batch)
  ec = load_chains(args.ec_dir, args.batch)
  assert all(len(c) == 1 for c in ec), "EC chains must have one target each"
  replicas = {len(c) for c in cr}
  assert len(replicas) == 1, f"CR chains have mixed replica counts: {replicas}"
  assert (len(ec) * args.cr_group_size) % len(cr) == 0, \
      f"{len(ec)} EC chains do not form whole groups for {len(cr)} CR chains / cr_group_size {args.cr_group_size}"
  group_width = len(ec) * args.cr_group_size // len(cr)

  for k in args.data_fragments:
    assert 0 < k < group_width, f"data_fragments {k} must be in (0, {group_width})"
    width, shard, normal, hottest, per_failure, changed = analyze(cr, ec, args.cr_group_size, k)
    failures = sum(hottest.values())
    normals = ", ".join(f"{v:g}" for v in sorted(set(round(v, 4) for v in normal.values())))
    print(f"## EC {k}+{width - k}\n")
    print(f"- CR: {len(cr)} chains x {len(cr[0])} replicas; "
          f"EC: {len(ec)} chains = {len(ec) // width} groups of {width}; cr_group_size {args.cr_group_size}")
    print(f"- {len(normal)} disks; shard = {args.cr_group_size}/{k} = {shard:.4g} units; normal disk load {normals}")
    print(f"- Disks whose load changes per failure: {dict(sorted(changed.items()))}\n")

    print("Hottest surviving disk:\n")
    print("| Failures (share) | CR replicas gained | EC shards lost | Load | ÷ its normal | Extra ÷ failed disk's normal |")
    print("|---|---|---|---|---|---|")
    for (gain, lose, load, ratio, extra), n in sorted(hottest.items(), key=lambda x: -x[0][3]):
      print(f"| {n} ({n / failures:.0%}) | +{gain} | −{lose} (−{lose * shard:.2f}) | {load:.2f} "
            f"| **{ratio:.2f}×** | {extra:+.2f}× |")

    print("\nPer failure:\n")
    print("| Failures (share) | CR replica writes gained | EC shard writes lost | Net extra | Net extra ÷ failed disk's normal |")
    print("|---|---|---|---|---|")
    for (gain, lose, extra, rel), n in sorted(per_failure.items()):
      print(f"| {n} ({n / failures:.0%}) | {gain} | {lose} ({lose * shard:.1f}) | {extra:.1f} | {rel:.1f}× |")
    print()


if __name__ == "__main__":
  main()
