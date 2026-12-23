#!/usr/bin/env python
"""Validate and diff 3FS chain tables produced by gen_chain_table.py.

Operators can check generated_chains.csv (and optionally generated_chain_table.csv)
before upload: CSV syntax, ID bounds, uniqueness, chain length, same-node /
same-host fault-domain isolation, chain-table references, and node/disk balance.
The diff subcommand reports the blast radius between two chain CSVs (expansion,
placement regeneration, replica reorder, …).

TargetId encoding matches gen_chain_table.calc_target_id:
  [prefix][node_id(6 digits)][disk(3 digits)][target_index(2 digits)]
  ((prefix * 1_000_000 + node_id) * 1_000 + (disk_index + 1)) * 100 + (target_index + 1)

Host grouping matches gen_chain_table.num_nodes_per_host: consecutive node IDs
starting at --node-id-begin (default: minimum observed node_id) share a host.
"""
from __future__ import annotations

import argparse
import csv
import json
import os
import statistics
import sys
from collections import Counter, OrderedDict
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Dict, Iterable, List, Mapping, Optional, Sequence, Tuple

try:
  from src.setup.gen_chain_table import CHAIN_ID_MAX, TARGET_ID_MAX
except ModuleNotFoundError:  # run as `uv run python src/setup/validate_chain_table.py`
  from gen_chain_table import CHAIN_ID_MAX, TARGET_ID_MAX

# Decimal concatenation used by calc_target_id: prefix | node(6) | disk(3) | target(2).
_NODE_MOD = 1_000_000
_DISK_MOD = 1_000
_TARGET_MOD = 100
_NODE_SHIFT = _DISK_MOD * _TARGET_MOD  # 100_000
_PREFIX_SHIFT = _NODE_MOD * _NODE_SHIFT  # 100_000_000_000


# ---------------------------------------------------------------------------
# ID encoding
# ---------------------------------------------------------------------------

def decode_target_id(target_id: int) -> Tuple[int, int, int, int]:
  """Return (prefix, node_id, disk_index, target_index) for a TargetId.

  Inverse of gen_chain_table.calc_target_id. disk_index and target_index are
  0-based (the encoded fields store index+1). Raises ValueError if the ID is
  non-positive or the disk/target fields are zero (not a valid encoding).
  """
  if target_id <= 0:
    raise ValueError(f"TargetId must be positive, got {target_id}")
  target_field = target_id % _TARGET_MOD
  disk_field = (target_id // _TARGET_MOD) % _DISK_MOD
  node_id = (target_id // _NODE_SHIFT) % _NODE_MOD
  prefix = target_id // _PREFIX_SHIFT
  if target_field < 1:
    raise ValueError(
        f"TargetId {target_id} has invalid target_index field {target_field:02d}")
  if disk_field < 1:
    raise ValueError(
        f"TargetId {target_id} has invalid disk field {disk_field:03d}")
  return prefix, node_id, disk_field - 1, target_field - 1


def host_index(node_id: int, nodes_per_host: int, node_id_begin: int) -> int:
  """Physical host index for a node_id (gen_chain_table consecutive-ID grouping)."""
  return (node_id - node_id_begin) // nodes_per_host


# ---------------------------------------------------------------------------
# CSV parsing
# ---------------------------------------------------------------------------

@dataclass
class ParsedChains:
  path: str
  chains: "OrderedDict[int, List[int]]" = field(default_factory=OrderedDict)
  errors: List[str] = field(default_factory=list)
  header_target_columns: int = 0


@dataclass
class ParsedChainTable:
  path: str
  chain_ids: List[int] = field(default_factory=list)
  errors: List[str] = field(default_factory=list)


def _read_csv(path: os.PathLike[str] | str) -> Tuple[Optional[List[List[str]]], Optional[str]]:
  try:
    with open(path, newline="", encoding="utf-8") as handle:
      rows = [[cell.strip() for cell in row] for row in csv.reader(handle)]
  except OSError as exc:
    return None, f"cannot read {path}: {exc}"
  # Drop completely empty rows (trailing newline-only lines).
  rows = [row for row in rows if any(cell for cell in row)]
  if rows and rows[0] and rows[0][0].startswith("\ufeff"):
    rows[0][0] = rows[0][0].lstrip("\ufeff")
  return rows, None


def _parse_positive_int(raw: str, kind: str, row: int, max_value: int,
                        errors: List[str]) -> Optional[int]:
  if raw == "":
    errors.append(f"row {row}: empty {kind}")
    return None
  try:
    value = int(raw, 10)
  except ValueError:
    errors.append(f"row {row}: {kind} is not an integer: {raw!r}")
    return None
  if value <= 0:
    errors.append(f"row {row}: {kind} {value} must be positive")
    return None
  if value > max_value:
    errors.append(f"row {row}: {kind} {value} exceeds maximum {max_value}")
    return None
  return value


def parse_chains_csv(path: os.PathLike[str] | str) -> ParsedChains:
  """Parse generated_chains.csv. Collects syntax/ID errors without raising."""
  parsed = ParsedChains(path=str(path))
  rows, io_error = _read_csv(path)
  if io_error:
    parsed.errors.append(io_error)
    return parsed
  assert rows is not None
  if not rows:
    parsed.errors.append(f"empty file: {path}")
    return parsed

  header = rows[0]
  if not header or header[0] != "ChainId":
    parsed.errors.append(
        f"{path}: first column of header must be 'ChainId', got {header[:3]!r}")
    return parsed
  if any(col != "TargetId" for col in header[1:]):
    bad = [col for col in header[1:] if col != "TargetId"]
    parsed.errors.append(
        f"{path}: header columns after ChainId must be 'TargetId', got {bad!r}")
  parsed.header_target_columns = max(0, len(header) - 1)

  if len(rows) == 1:
    parsed.errors.append(f"{path}: no chains found (header only)")
    return parsed

  expected_width = len(header)
  for index, row in enumerate(rows[1:], start=2):
    if len(row) != expected_width:
      parsed.errors.append(
          f"row {index}: expected {expected_width} column(s), found {len(row)}")
    chain_id = _parse_positive_int(row[0], "ChainId", index, CHAIN_ID_MAX, parsed.errors)
    if chain_id is None:
      continue
    if chain_id in parsed.chains:
      parsed.errors.append(f"row {index}: duplicate ChainId {chain_id}")
      continue
    target_ids: List[int] = []
    valid_targets = True
    for cell in row[1:]:
      target_id = _parse_positive_int(cell, "TargetId", index, TARGET_ID_MAX, parsed.errors)
      if target_id is None:
        valid_targets = False
        continue
      target_ids.append(target_id)
    if valid_targets:
      parsed.chains[chain_id] = target_ids
  return parsed


def parse_chain_table_csv(path: os.PathLike[str] | str) -> ParsedChainTable:
  """Parse generated_chain_table.csv (a single ChainId column)."""
  parsed = ParsedChainTable(path=str(path))
  rows, io_error = _read_csv(path)
  if io_error:
    parsed.errors.append(io_error)
    return parsed
  assert rows is not None
  if not rows:
    parsed.errors.append(f"empty file: {path}")
    return parsed
  header = rows[0]
  if header != ["ChainId"]:
    parsed.errors.append(
        f"{path}: chain table header must be a single 'ChainId' column, got {header!r}")
    return parsed
  if len(rows) == 1:
    parsed.errors.append(f"{path}: no chain table entries (header only)")
    return parsed
  seen: Dict[int, int] = {}
  for index, row in enumerate(rows[1:], start=2):
    if len(row) != 1:
      parsed.errors.append(f"row {index}: expected 1 column, found {len(row)}")
      continue
    chain_id = _parse_positive_int(row[0], "ChainId", index, CHAIN_ID_MAX, parsed.errors)
    if chain_id is None:
      continue
    if chain_id in seen:
      parsed.errors.append(
          f"row {index}: duplicate chain table entry for ChainId {chain_id} "
          f"(first seen on row {seen[chain_id]})")
      continue
    seen[chain_id] = index
    parsed.chain_ids.append(chain_id)
  return parsed


# ---------------------------------------------------------------------------
# Validation
# ---------------------------------------------------------------------------

def _stats(values: Sequence[int]) -> Dict[str, Any]:
  if not values:
    return {"min": 0, "max": 0, "mean": 0.0, "stddev": 0.0, "imbalance": 0}
  mn = min(values)
  mx = max(values)
  return {
      "min": mn,
      "max": mx,
      "mean": float(statistics.mean(values)),
      "stddev": float(statistics.pstdev(values)) if len(values) > 1 else 0.0,
      "imbalance": mx - mn,
  }


def _decode_chain_targets(
    chains: Mapping[int, Sequence[int]],
    errors: List[str],
) -> Tuple[Dict[int, List[Tuple[int, int, int, int]]], Counter, Counter]:
  """Decode targets; record uniqueness and encoding errors.

  Returns (chain_id -> list of (target_id, node_id, disk_index, target_index)
  for successfully decoded targets, per-node counts, per-disk counts).
  """
  decoded: Dict[int, List[Tuple[int, int, int, int]]] = {}
  node_counts: Counter = Counter()
  disk_counts: Counter = Counter()
  owner: Dict[int, int] = {}

  for chain_id, target_ids in chains.items():
    in_chain: set[int] = set()
    decoded[chain_id] = []
    for target_id in target_ids:
      if target_id in in_chain:
        errors.append(
            f"duplicate TargetId {target_id} within chain {chain_id}")
      else:
        in_chain.add(target_id)
        prev = owner.get(target_id)
        if prev is not None:
          errors.append(
              f"duplicate TargetId {target_id} in chain {chain_id} "
              f"(already used by chain {prev})")
        else:
          owner[target_id] = chain_id
      try:
        _prefix, node_id, disk_index, target_index = decode_target_id(target_id)
      except ValueError as exc:
        errors.append(f"chain {chain_id}: {exc}")
        continue
      decoded[chain_id].append((target_id, node_id, disk_index, target_index))
      node_counts[node_id] += 1
      disk_counts[(node_id, disk_index)] += 1
  return decoded, node_counts, disk_counts


def _check_fault_domains(
    decoded: Mapping[int, Sequence[Tuple[int, int, int, int]]],
    nodes_per_host: int,
    node_id_begin: Optional[int],
    errors: List[str],
) -> int:
  """Append same-node / same-host errors. Returns the node_id_begin used."""
  observed = [
      node_id
      for targets in decoded.values()
      for _tid, node_id, _disk, _tidx in targets
  ]
  begin = node_id_begin if node_id_begin is not None else (min(observed) if observed else 0)
  if node_id_begin is not None:
    for node_id in observed:
      if node_id < node_id_begin:
        errors.append(
            f"node_id {node_id} is below --node-id-begin {node_id_begin}")
        break

  for chain_id, targets in decoded.items():
    node_ids = [node_id for _tid, node_id, _disk, _tidx in targets]
    dup_nodes = sorted({n for n, count in Counter(node_ids).items() if count > 1})
    if dup_nodes:
      errors.append(
          f"chain {chain_id} places multiple targets on node_id {dup_nodes[0]}: "
          f"node_ids={node_ids}")
      continue
    if nodes_per_host <= 1:
      continue
    hosts = [host_index(n, nodes_per_host, begin) for n in node_ids]
    dup_hosts = sorted({h for h, count in Counter(hosts).items() if count > 1})
    if dup_hosts:
      host = dup_hosts[0]
      nodes_on_host = [n for n, h in zip(node_ids, hosts) if h == host]
      errors.append(
          f"chain {chain_id} places multiple targets on host {host} "
          f"(nodes_per_host={nodes_per_host}, node_id_begin={begin}): "
          f"nodes={nodes_on_host}")
  return begin


def _check_chain_lengths(
    chains: Mapping[int, Sequence[int]],
    expected_chain_length: Optional[int],
    errors: List[str],
) -> Optional[int]:
  empty = [cid for cid, tids in chains.items() if not tids]
  for chain_id in empty:
    errors.append(f"chain {chain_id} has no targets")

  lengths = Counter(len(tids) for tids in chains.values())
  chain_length: Optional[int] = None
  if lengths:
    if len(lengths) == 1:
      chain_length = next(iter(lengths))
    else:
      summary = ", ".join(f"{length}:{count}" for length, count in sorted(lengths.items()))
      errors.append(f"inconsistent chain lengths: {summary}")
  if expected_chain_length is not None:
    mismatched = [cid for cid, tids in chains.items() if len(tids) != expected_chain_length]
    if mismatched:
      preview = ", ".join(str(cid) for cid in mismatched[:20])
      extra = "" if len(mismatched) <= 20 else f", ... ({len(mismatched)} total)"
      errors.append(
          f"{len(mismatched)} chain(s) do not have expected length "
          f"{expected_chain_length}: {preview}{extra}")
    elif chain_length is None:
      chain_length = expected_chain_length
  return chain_length


def _check_chain_table(
    chains: Mapping[int, Sequence[int]],
    table: ParsedChainTable,
    errors: List[str],
    warnings: List[str],
) -> Dict[str, Any]:
  chain_ids = set(chains)
  table_ids = table.chain_ids
  missing = [cid for cid in table_ids if cid not in chain_ids]
  unreferenced = [cid for cid in chains if cid not in set(table_ids)]
  for chain_id in missing:
    errors.append(
        f"chain table references unknown ChainId {chain_id} "
        f"(not present in generated_chains.csv)")
  if unreferenced:
    preview = ", ".join(str(cid) for cid in unreferenced[:20])
    extra = "" if len(unreferenced) <= 20 else f", ... ({len(unreferenced)} total)"
    warnings.append(
        f"{len(unreferenced)} chain(s) in generated_chains.csv are not referenced "
        f"by the chain table: {preview}{extra}")
  return {
      "entries": len(table_ids),
      "missing_chain_ids": missing,
      "unreferenced_chain_ids": unreferenced,
      "duplicate_errors": [e for e in table.errors if "duplicate" in e],
  }


@dataclass
class ValidationReport:
  errors: List[str] = field(default_factory=list)
  warnings: List[str] = field(default_factory=list)
  summary: Dict[str, Any] = field(default_factory=dict)
  balance: Dict[str, Any] = field(default_factory=dict)
  chain_table: Optional[Dict[str, Any]] = None

  @property
  def valid(self) -> bool:
    return not self.errors

  def to_dict(self) -> Dict[str, Any]:
    payload: Dict[str, Any] = {
        "valid": self.valid,
        "errors": list(self.errors),
        "warnings": list(self.warnings),
        "summary": self.summary,
        "balance": self.balance,
    }
    if self.chain_table is not None:
      payload["chain_table"] = self.chain_table
    return payload


def validate_chain_table(
    chains_path: os.PathLike[str] | str,
    chain_table_path: os.PathLike[str] | str | None = None,
    nodes_per_host: int = 1,
    node_id_begin: Optional[int] = None,
    expected_chain_length: Optional[int] = None,
    max_node_imbalance: Optional[int] = None,
) -> ValidationReport:
  """Validate a generated_chains.csv (and optional generated_chain_table.csv)."""
  report = ValidationReport()
  parsed = parse_chains_csv(chains_path)
  report.errors.extend(parsed.errors)

  table: Optional[ParsedChainTable] = None
  if chain_table_path is not None:
    table = parse_chain_table_csv(chain_table_path)
    report.errors.extend(table.errors)

  chains = parsed.chains
  chain_length = _check_chain_lengths(chains, expected_chain_length, report.errors)
  decoded, node_counts, disk_counts = _decode_chain_targets(chains, report.errors)
  used_begin = _check_fault_domains(decoded, nodes_per_host, node_id_begin, report.errors)

  if table is not None:
    report.chain_table = _check_chain_table(chains, table, report.errors, report.warnings)

  node_values = list(node_counts.values())
  disk_values = list(disk_counts.values())
  per_node = _stats(node_values)
  per_disk = _stats(disk_values)
  per_node["counts"] = [
      {"node_id": node_id, "count": count}
      for node_id, count in sorted(node_counts.items())
  ]
  per_disk["counts"] = [
      {"node_id": node_id, "disk_index": disk_index, "count": count}
      for (node_id, disk_index), count in sorted(disk_counts.items())
  ]
  report.balance = {"per_node": per_node, "per_disk": per_disk}

  if max_node_imbalance is not None and node_values:
    if per_node["imbalance"] > max_node_imbalance:
      report.errors.append(
          f"node imbalance {per_node['imbalance']} exceeds --max-node-imbalance "
          f"{max_node_imbalance} (min={per_node['min']}, max={per_node['max']})")

  all_target_ids = [tid for tids in chains.values() for tid in tids]
  report.summary = {
      "num_chains": len(chains),
      "chain_length": chain_length,
      "num_targets": len(all_target_ids),
      "num_nodes": len(node_counts),
      "num_disks": len(disk_counts),
      "chain_id_min": min(chains) if chains else None,
      "chain_id_max": max(chains) if chains else None,
      "target_id_min": min(all_target_ids) if all_target_ids else None,
      "target_id_max": max(all_target_ids) if all_target_ids else None,
      "nodes_per_host": nodes_per_host,
      "node_id_begin": used_begin if nodes_per_host > 1 else None,
  }
  return report


# ---------------------------------------------------------------------------
# Diff
# ---------------------------------------------------------------------------

@dataclass
class DiffReport:
  errors: List[str] = field(default_factory=list)
  unchanged_chains: int = 0
  added_chains: int = 0
  removed_chains: int = 0
  modified_chains: int = 0
  reordered_only_chains: int = 0
  targets_added: int = 0
  targets_removed: int = 0
  added: List[Dict[str, Any]] = field(default_factory=list)
  removed: List[Dict[str, Any]] = field(default_factory=list)
  modified: List[Dict[str, Any]] = field(default_factory=list)
  reordered: List[Dict[str, Any]] = field(default_factory=list)
  node_deltas: List[Dict[str, Any]] = field(default_factory=list)

  @property
  def has_changes(self) -> bool:
    return bool(
        self.added_chains or self.removed_chains
        or self.modified_chains or self.reordered_only_chains)

  def to_dict(self) -> Dict[str, Any]:
    return {
        "errors": list(self.errors),
        "unchanged_chains": self.unchanged_chains,
        "added_chains": self.added_chains,
        "removed_chains": self.removed_chains,
        "modified_chains": self.modified_chains,
        "reordered_only_chains": self.reordered_only_chains,
        "targets_added": self.targets_added,
        "targets_removed": self.targets_removed,
        "added": self.added,
        "removed": self.removed,
        "modified": self.modified,
        "reordered": self.reordered,
        "node_deltas": self.node_deltas,
        "has_changes": self.has_changes,
    }


def _node_counts_from_chains(chains: Mapping[int, Sequence[int]]) -> Counter:
  counts: Counter = Counter()
  for target_ids in chains.values():
    for target_id in target_ids:
      try:
        _prefix, node_id, _disk, _tidx = decode_target_id(target_id)
      except ValueError:
        continue
      counts[node_id] += 1
  return counts


def diff_chain_tables(
    old_path: os.PathLike[str] | str,
    new_path: os.PathLike[str] | str,
) -> DiffReport:
  """Compare two generated_chains.csv files."""
  report = DiffReport()
  old = parse_chains_csv(old_path)
  new = parse_chains_csv(new_path)
  report.errors.extend(f"old: {e}" for e in old.errors)
  report.errors.extend(f"new: {e}" for e in new.errors)

  old_chains = old.chains
  new_chains = new.chains
  old_ids = set(old_chains)
  new_ids = set(new_chains)

  added_ids = [cid for cid in new_chains if cid not in old_ids]
  removed_ids = [cid for cid in old_chains if cid not in new_ids]
  common_ids = [cid for cid in old_chains if cid in new_ids]

  report.added = [{"chain_id": cid, "targets": list(new_chains[cid])} for cid in added_ids]
  report.removed = [{"chain_id": cid, "targets": list(old_chains[cid])} for cid in removed_ids]
  report.added_chains = len(report.added)
  report.removed_chains = len(report.removed)

  unchanged = 0
  for chain_id in common_ids:
    before = list(old_chains[chain_id])
    after = list(new_chains[chain_id])
    if before == after:
      unchanged += 1
      continue
    added_targets = [tid for tid in after if tid not in set(before)]
    removed_targets = [tid for tid in before if tid not in set(after)]
    reordered_only = Counter(before) == Counter(after)
    entry = {
        "chain_id": chain_id,
        "old_targets": before,
        "new_targets": after,
        "targets_added": added_targets,
        "targets_removed": removed_targets,
        "reordered_only": reordered_only,
    }
    if reordered_only:
      report.reordered.append(entry)
    else:
      report.modified.append(entry)

  report.unchanged_chains = unchanged
  report.modified_chains = len(report.modified)
  report.reordered_only_chains = len(report.reordered)

  old_targets = {tid for tids in old_chains.values() for tid in tids}
  new_targets = {tid for tids in new_chains.values() for tid in tids}
  report.targets_added = len(new_targets - old_targets)
  report.targets_removed = len(old_targets - new_targets)

  old_nodes = _node_counts_from_chains(old_chains)
  new_nodes = _node_counts_from_chains(new_chains)
  for node_id in sorted(set(old_nodes) | set(new_nodes)):
    before = int(old_nodes.get(node_id, 0))
    after = int(new_nodes.get(node_id, 0))
    report.node_deltas.append({
        "node_id": node_id,
        "old": before,
        "new": after,
        "delta": after - before,
    })
  return report


# ---------------------------------------------------------------------------
# Formatting / CLI
# ---------------------------------------------------------------------------

def _fmt_stats(label: str, stats: Mapping[str, Any]) -> str:
  return (
      f"{label}: min={stats['min']} max={stats['max']} "
      f"mean={stats['mean']:.4f} stddev={stats['stddev']:.4f} "
      f"imbalance={stats['imbalance']}")


def format_validation_report(report: ValidationReport) -> str:
  status = "PASS" if report.valid else f"FAIL ({len(report.errors)} error(s))"
  summary = report.summary
  lines = [
      f"Validation: {status}",
      f"Chains: {summary.get('num_chains', 0)}  "
      f"length: {summary.get('chain_length')}  "
      f"targets: {summary.get('num_targets', 0)}  "
      f"nodes: {summary.get('num_nodes', 0)}  "
      f"disks: {summary.get('num_disks', 0)}",
  ]
  if summary.get("chain_id_min") is not None:
    lines.append(
        f"ChainId range: {summary['chain_id_min']} .. {summary['chain_id_max']}")
  if summary.get("target_id_min") is not None:
    lines.append(
        f"TargetId range: {summary['target_id_min']} .. {summary['target_id_max']}")
  if report.summary.get("nodes_per_host", 1) > 1:
    lines.append(
        f"Host grouping: nodes_per_host={summary['nodes_per_host']} "
        f"node_id_begin={summary['node_id_begin']}")
  if report.errors:
    lines.append("Errors:")
    lines.extend(f"  - {err}" for err in report.errors)
  if report.warnings:
    lines.append("Warnings:")
    lines.extend(f"  - {warn}" for warn in report.warnings)
  balance = report.balance
  if balance:
    lines.append(_fmt_stats("Per-node balance", balance["per_node"]))
    lines.append(_fmt_stats("Per-disk balance", balance["per_disk"]))
  if report.chain_table is not None:
    ct = report.chain_table
    lines.append(
        f"Chain table: {ct['entries']} entries, "
        f"{len(ct['missing_chain_ids'])} missing, "
        f"{len(ct['unreferenced_chain_ids'])} unreferenced")
  return "\n".join(lines)


def _fmt_target_list(target_ids: Iterable[int]) -> str:
  return ",".join(str(tid) for tid in target_ids)


def format_diff_report(report: DiffReport) -> str:
  lines = [
      "Chain table diff",
      f"  unchanged_chains: {report.unchanged_chains}",
      f"  added_chains: {report.added_chains}",
      f"  removed_chains: {report.removed_chains}",
      f"  modified_chains: {report.modified_chains}",
      f"  reordered_only_chains: {report.reordered_only_chains}",
      f"  targets_added: {report.targets_added}",
      f"  targets_removed: {report.targets_removed}",
  ]
  if report.errors:
    lines.append("Errors:")
    lines.extend(f"  - {err}" for err in report.errors)
  if report.added:
    lines.append("Added chains:")
    for entry in report.added:
      lines.append(f"  {entry['chain_id']}: {_fmt_target_list(entry['targets'])}")
  if report.removed:
    lines.append("Removed chains:")
    for entry in report.removed:
      lines.append(f"  {entry['chain_id']}: {_fmt_target_list(entry['targets'])}")
  if report.modified:
    lines.append("Modified chains:")
    for entry in report.modified:
      lines.append(f"  {entry['chain_id']}:")
      lines.append(f"    old: {_fmt_target_list(entry['old_targets'])}")
      lines.append(f"    new: {_fmt_target_list(entry['new_targets'])}")
      if entry["targets_added"]:
        lines.append(f"    + {_fmt_target_list(entry['targets_added'])}")
      if entry["targets_removed"]:
        lines.append(f"    - {_fmt_target_list(entry['targets_removed'])}")
  if report.reordered:
    lines.append("Reordered chains (same targets, different order):")
    for entry in report.reordered:
      lines.append(
          f"  {entry['chain_id']}: {_fmt_target_list(entry['old_targets'])} "
          f"-> {_fmt_target_list(entry['new_targets'])}")
  if report.node_deltas:
    lines.append("Per-node target counts:")
    for entry in report.node_deltas:
      sign = f"{entry['delta']:+d}"
      lines.append(
          f"  {entry['node_id']}: {entry['old']} -> {entry['new']} ({sign})")
  return "\n".join(lines)


def _dump_json(payload: Mapping[str, Any]) -> None:
  json.dump(payload, sys.stdout, indent=2)
  sys.stdout.write("\n")


def build_parser() -> argparse.ArgumentParser:
  parser = argparse.ArgumentParser(
      description="Validate and diff 3FS generated chain tables "
                  "(generated_chains.csv / generated_chain_table.csv)")
  sub = parser.add_subparsers(dest="command", required=True)

  validate = sub.add_parser(
      "validate",
      help="Check chain CSV integrity, fault-domain isolation, and balance")
  validate.add_argument(
      "--chains", required=True, type=Path,
      help="Path to generated_chains.csv")
  validate.add_argument(
      "--chain-table", type=Path, default=None,
      help="Path to generated_chain_table.csv (optional cross-check)")
  validate.add_argument(
      "--nodes-per-host", type=int, default=1,
      help="Consecutive node IDs grouped onto the same physical host "
           "(gen_chain_table.py num_nodes_per_host). Default: 1")
  validate.add_argument(
      "--node-id-begin", type=int, default=None,
      help="Base node ID for host index computation. Default: min observed "
           "node_id when --nodes-per-host > 1")
  validate.add_argument(
      "--expected-chain-length", type=int, default=None,
      help="Assert every chain has exactly this many targets")
  validate.add_argument(
      "--max-node-imbalance", type=int, default=None,
      help="Fail if max_targets_per_node - min_targets_per_node exceeds this")
  validate.add_argument(
      "--json", action="store_true",
      help="Emit a structured JSON report to stdout")

  diff = sub.add_parser(
      "diff",
      help="Compare two generated_chains.csv files and report the blast radius")
  diff.add_argument(
      "--old", required=True, type=Path,
      help="Baseline generated_chains.csv")
  diff.add_argument(
      "--new", required=True, type=Path,
      help="Candidate generated_chains.csv")
  diff.add_argument(
      "--json", action="store_true",
      help="Emit a structured JSON diff to stdout")
  diff.add_argument(
      "--fail-on-changes", action="store_true",
      help="Exit 1 if any chain was added, removed, or modified")
  return parser


def _run_validate(args: argparse.Namespace) -> int:
  if args.nodes_per_host < 1:
    print("--nodes-per-host must be >= 1", file=sys.stderr)
    return 2
  if args.expected_chain_length is not None and args.expected_chain_length < 1:
    print("--expected-chain-length must be >= 1", file=sys.stderr)
    return 2
  if args.max_node_imbalance is not None and args.max_node_imbalance < 0:
    print("--max-node-imbalance must be >= 0", file=sys.stderr)
    return 2
  report = validate_chain_table(
      chains_path=args.chains,
      chain_table_path=args.chain_table,
      nodes_per_host=args.nodes_per_host,
      node_id_begin=args.node_id_begin,
      expected_chain_length=args.expected_chain_length,
      max_node_imbalance=args.max_node_imbalance,
  )
  if args.json:
    _dump_json(report.to_dict())
  else:
    print(format_validation_report(report))
  return 0 if report.valid else 1


def _run_diff(args: argparse.Namespace) -> int:
  report = diff_chain_tables(args.old, args.new)
  if args.json:
    _dump_json(report.to_dict())
  else:
    print(format_diff_report(report))
  if report.errors:
    return 1
  if args.fail_on_changes and report.has_changes:
    return 1
  return 0


def main(argv: Optional[Sequence[str]] = None) -> int:
  parser = build_parser()
  args = parser.parse_args(argv)
  if args.command == "validate":
    return _run_validate(args)
  if args.command == "diff":
    return _run_diff(args)
  parser.error(f"unknown command {args.command}")
  return 2


if __name__ == "__main__":
  sys.exit(main())
