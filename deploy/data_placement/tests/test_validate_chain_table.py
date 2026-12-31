import io
import json
import pickle
import sys
from contextlib import redirect_stdout
from pathlib import Path

import pytest

from src.setup.gen_chain_table import (
  CHAIN_ID_MAX, TARGET_ID_MAX, calc_target_id, main as gen_chain_table_main)
from src.setup.validate_chain_table import (
  decode_target_id, diff_chain_tables, main as cli_main, validate_chain_table)


# 3-node CR matrix, 2 replicas, 2 targets/disk: groups {1,2}, {2,3}, {1,3}.
CR_MATRIX = {(1, 1): True, (2, 1): True, (2, 2): True, (3, 2): True, (1, 3): True, (3, 3): True}
# 3-node EC matrix, groups of 3, 2 targets/disk: two groups spanning all 3 nodes.
EC_MATRIX = {(n, g): True for n in (1, 2, 3) for g in (1, 2)}

VALIDATE_SUMMARY_KEYS = {
  "num_chains", "chain_length", "num_targets", "num_nodes", "num_disks",
  "chain_id_min", "chain_id_max", "target_id_min", "target_id_max",
  "nodes_per_host", "node_id_begin",
}
BALANCE_STAT_KEYS = {"min", "max", "mean", "stddev", "imbalance", "counts"}
DIFF_COUNT_KEYS = {
  "unchanged_chains", "added_chains", "removed_chains", "modified_chains",
  "reordered_only_chains", "targets_added", "targets_removed",
}


def tid(node_id: int, disk: int = 0, tidx: int = 0, prefix: int = 10) -> int:
  return calc_target_id(prefix, node_id, disk, tidx)


def write_chains_csv(path: Path, chains: list, n_targets: int | None = None) -> Path:
  if n_targets is None:
    n_targets = len(chains[0][1]) if chains else 1
  header = ",".join(["ChainId"] + ["TargetId"] * n_targets)
  lines = [header]
  for chain_id, target_ids in chains:
    lines.append(",".join(str(x) for x in [chain_id, *target_ids]))
  path.write_text("\n".join(lines) + "\n")
  return path


def write_table_csv(path: Path, chain_ids: list[int]) -> Path:
  path.write_text("ChainId\n" + "\n".join(str(cid) for cid in chain_ids) + "\n")
  return path


def generate_via_cli(tmp_path: Path, monkeypatch, *, chain_table_type: str,
                     node_begin: int, node_end: int, num_nodes_per_host: int,
                     num_disks: int, num_targets: int, matrix, prefix: int = 10) -> Path:
  mat = tmp_path / "incidence_matrix.pickle"
  with open(mat, "wb") as handle:
    pickle.dump(dict(matrix), handle)
  out = tmp_path / f"{chain_table_type.lower()}_out"
  monkeypatch.setattr(sys, "argv", [
    "gen_chain_table.py",
    "-type", chain_table_type,
    "-b", str(node_begin), "-e", str(node_end),
    "-n", str(num_nodes_per_host),
    "-d", str(num_disks), "-r", str(num_targets),
    "-tp", str(prefix), "-cp", str(prefix),
    "-mat", str(mat), "-o", str(out),
  ])
  with redirect_stdout(io.StringIO()):
    gen_chain_table_main()
  return out


def run_cli(args: list[str], capsys=None):
  code = cli_main(args)
  captured = capsys.readouterr() if capsys is not None else None
  return code, captured


# ============================================================
# TargetId encoding
# ============================================================

@pytest.mark.parametrize("prefix, node_id, disk, tidx", [
  (10, 1001, 0, 0),
  (10, 1005, 15, 5),
  (50, 1001, 0, 0),
  (0, 1, 0, 0),
  (10, 0, 0, 0),
  (99, 999999, 998, 98),
])
def test_decode_target_id_roundtrip(prefix, node_id, disk, tidx):
  target_id = calc_target_id(prefix, node_id, disk, tidx)
  got_prefix, got_node, got_disk, got_tidx = decode_target_id(target_id)
  assert (got_prefix, got_node, got_disk, got_tidx) == (prefix, node_id, disk, tidx)


def test_decode_target_id_matches_documented_demo_value():
  # README demo: node 1001, disk 0, target 0, prefix 10 -> 1,000,100,100,101
  assert calc_target_id(10, 1001, 0, 0) == 1_000_100_100_101
  assert decode_target_id(1_000_100_100_101) == (10, 1001, 0, 0)


# ============================================================
# End-to-end compatibility with gen_chain_table.py
# ============================================================

def test_validate_cr_table_from_gen_chain_table(tmp_path, monkeypatch, capsys):
  out = generate_via_cli(
      tmp_path, monkeypatch, chain_table_type="CR",
      node_begin=1001, node_end=1003, num_nodes_per_host=1,
      num_disks=2, num_targets=2, matrix=CR_MATRIX)
  chains = out / "generated_chains.csv"
  table = out / "generated_chain_table.csv"
  code, captured = run_cli([
    "validate", "--chains", str(chains), "--chain-table", str(table),
    "--expected-chain-length", "2", "--max-node-imbalance", "0", "--json",
  ], capsys)
  assert code == 0, captured.out
  report = json.loads(captured.out)
  assert report["valid"] is True
  assert report["errors"] == []
  assert report["summary"]["chain_length"] == 2
  assert report["summary"]["num_chains"] == 6  # 3 nodes * 2 disks * 2 targets / 2 replicas
  assert report["balance"]["per_node"]["imbalance"] == 0
  assert report["chain_table"]["missing_chain_ids"] == []
  assert report["chain_table"]["unreferenced_chain_ids"] == []


def test_validate_ec_table_from_gen_chain_table(tmp_path, monkeypatch, capsys):
  out = generate_via_cli(
      tmp_path, monkeypatch, chain_table_type="EC",
      node_begin=1001, node_end=1003, num_nodes_per_host=1,
      num_disks=2, num_targets=2, matrix=EC_MATRIX, prefix=50)
  chains = out / "generated_chains.csv"
  table = out / "generated_chain_table.csv"
  code, captured = run_cli([
    "validate", "--chains", str(chains), "--chain-table", str(table),
    "--expected-chain-length", "1", "--json",
  ], capsys)
  assert code == 0, captured.out
  report = json.loads(captured.out)
  assert report["valid"] is True
  assert report["summary"]["chain_length"] == 1
  assert report["summary"]["num_chains"] == 12  # 3 nodes * 2 disks * 2 targets
  assert all(decode_target_id(int(tid))[0] == 50
             for row in chains.read_text().splitlines()[1:]
             for tid in row.split(",")[1:])


def test_validate_cr_host_isolation_from_gen_chain_table(tmp_path, monkeypatch, capsys):
  out = generate_via_cli(
      tmp_path, monkeypatch, chain_table_type="CR",
      node_begin=1001, node_end=1006, num_nodes_per_host=2,
      num_disks=2, num_targets=2, matrix=CR_MATRIX)
  code, captured = run_cli([
    "validate",
    "--chains", str(out / "generated_chains.csv"),
    "--chain-table", str(out / "generated_chain_table.csv"),
    "--nodes-per-host", "2",
    "--node-id-begin", "1001",
    "--expected-chain-length", "2",
    "--max-node-imbalance", "0",
    "--json",
  ], capsys)
  assert code == 0, captured.out
  report = json.loads(captured.out)
  assert report["valid"] is True
  assert report["summary"]["nodes_per_host"] == 2
  assert report["summary"]["node_id_begin"] == 1001
  assert report["summary"]["num_nodes"] == 6


# ============================================================
# CSV syntax, empty files, ID bounds, duplicates
# ============================================================

def test_empty_file_is_error(tmp_path, capsys):
  path = tmp_path / "generated_chains.csv"
  path.write_text("")
  code, captured = run_cli(["validate", "--chains", str(path), "--json"], capsys)
  assert code == 1
  report = json.loads(captured.out)
  assert report["valid"] is False
  assert any("empty file" in e for e in report["errors"])


def test_header_only_is_error(tmp_path, capsys):
  path = tmp_path / "generated_chains.csv"
  path.write_text("ChainId,TargetId\n")
  code, captured = run_cli(["validate", "--chains", str(path), "--json"], capsys)
  assert code == 1
  report = json.loads(captured.out)
  assert any("no chains found" in e for e in report["errors"])


def test_empty_chain_is_error(tmp_path, capsys):
  path = tmp_path / "generated_chains.csv"
  path.write_text("ChainId\n1001\n")
  code, captured = run_cli(["validate", "--chains", str(path), "--json"], capsys)
  assert code == 1
  report = json.loads(captured.out)
  assert any("has no targets" in e for e in report["errors"])


def test_bad_header_is_error(tmp_path, capsys):
  path = tmp_path / "generated_chains.csv"
  path.write_text("Foo,Bar\n1,2\n")
  code, captured = run_cli(["validate", "--chains", str(path), "--json"], capsys)
  assert code == 1
  assert any("ChainId" in e for e in json.loads(captured.out)["errors"])


def test_non_integer_ids_are_errors(tmp_path, capsys):
  path = tmp_path / "generated_chains.csv"
  path.write_text("ChainId,TargetId\nabc,xyz\n")
  code, captured = run_cli(["validate", "--chains", str(path), "--json"], capsys)
  assert code == 1
  errors = json.loads(captured.out)["errors"]
  assert any("ChainId is not an integer" in e for e in errors)


def test_duplicate_chain_ids(tmp_path, capsys):
  path = write_chains_csv(tmp_path / "c.csv", [
    (1, [tid(1, 0, 0)]),
    (1, [tid(2, 0, 0)]),
  ])
  code, captured = run_cli(["validate", "--chains", str(path), "--json"], capsys)
  assert code == 1
  assert any("duplicate ChainId 1" in e for e in json.loads(captured.out)["errors"])


def test_duplicate_target_ids_within_chain(tmp_path, capsys):
  target = tid(1, 0, 0)
  path = write_chains_csv(tmp_path / "c.csv", [
    (1, [target, target]),
  ])
  code, captured = run_cli(["validate", "--chains", str(path), "--json"], capsys)
  assert code == 1
  assert any("within chain 1" in e for e in json.loads(captured.out)["errors"])


def test_duplicate_target_ids_across_chains(tmp_path, capsys):
  target = tid(1, 0, 0)
  path = write_chains_csv(tmp_path / "c.csv", [
    (1, [target]),
    (2, [target]),
  ])
  code, captured = run_cli(["validate", "--chains", str(path), "--json"], capsys)
  assert code == 1
  errors = json.loads(captured.out)["errors"]
  assert any("already used by chain 1" in e for e in errors)


def test_out_of_range_chain_id(tmp_path, capsys):
  path = write_chains_csv(tmp_path / "c.csv", [
    (CHAIN_ID_MAX + 1, [tid(1)]),
  ])
  code, captured = run_cli(["validate", "--chains", str(path), "--json"], capsys)
  assert code == 1
  assert any(str(CHAIN_ID_MAX) in e and "ChainId" in e
             for e in json.loads(captured.out)["errors"])


def test_out_of_range_target_id(tmp_path, capsys):
  path = write_chains_csv(tmp_path / "c.csv", [
    (1, [TARGET_ID_MAX + 1]),
  ])
  code, captured = run_cli(["validate", "--chains", str(path), "--json"], capsys)
  assert code == 1
  assert any(str(TARGET_ID_MAX) in e and "TargetId" in e
             for e in json.loads(captured.out)["errors"])


def test_non_positive_ids(tmp_path, capsys):
  path = tmp_path / "c.csv"
  path.write_text("ChainId,TargetId\n0,1\n-1,2\n1,0\n2,-5\n")
  code, captured = run_cli(["validate", "--chains", str(path), "--json"], capsys)
  assert code == 1
  errors = json.loads(captured.out)["errors"]
  assert any("ChainId 0 must be positive" in e for e in errors)
  assert any("TargetId 0 must be positive" in e for e in errors)
  assert any("must be positive" in e for e in errors)


def test_inconsistent_chain_lengths(tmp_path, capsys):
  path = tmp_path / "c.csv"
  path.write_text(
      "ChainId,TargetId,TargetId\n"
      f"1,{tid(1)},{tid(2)}\n"
      f"2,{tid(3)}\n")
  code, captured = run_cli(["validate", "--chains", str(path), "--json"], capsys)
  assert code == 1
  errors = json.loads(captured.out)["errors"]
  assert any("expected 3 column(s)" in e for e in errors)
  assert any("inconsistent chain lengths" in e for e in errors)


def test_expected_chain_length_mismatch(tmp_path, capsys):
  path = write_chains_csv(tmp_path / "c.csv", [
    (1, [tid(1), tid(2)]),
  ])
  code, captured = run_cli([
    "validate", "--chains", str(path), "--expected-chain-length", "3", "--json",
  ], capsys)
  assert code == 1
  assert any("expected length 3" in e for e in json.loads(captured.out)["errors"])


# ============================================================
# Fault-domain isolation
# ============================================================

def test_same_node_fault_domain_collision(tmp_path, capsys):
  path = write_chains_csv(tmp_path / "c.csv", [
    (1, [tid(1001, disk=0), tid(1001, disk=1)]),
  ])
  code, captured = run_cli(["validate", "--chains", str(path), "--json"], capsys)
  assert code == 1
  assert any("multiple targets on node_id 1001" in e
             for e in json.loads(captured.out)["errors"])


def test_same_host_fault_domain_collision(tmp_path, capsys):
  path = write_chains_csv(tmp_path / "c.csv", [
    (1, [tid(1001), tid(1002)]),
  ])
  code, captured = run_cli([
    "validate", "--chains", str(path),
    "--nodes-per-host", "2", "--node-id-begin", "1001", "--json",
  ], capsys)
  assert code == 1
  errors = json.loads(captured.out)["errors"]
  assert any("multiple targets on host 0" in e for e in errors)


def test_same_host_not_flagged_when_nodes_per_host_is_one(tmp_path, capsys):
  path = write_chains_csv(tmp_path / "c.csv", [
    (1, [tid(1001), tid(1002)]),
  ])
  code, captured = run_cli([
    "validate", "--chains", str(path), "--nodes-per-host", "1", "--json",
  ], capsys)
  assert code == 0, captured.out
  assert json.loads(captured.out)["valid"] is True


def test_distinct_hosts_pass_with_nodes_per_host_two(tmp_path, capsys):
  path = write_chains_csv(tmp_path / "c.csv", [
    (1, [tid(1001), tid(1003)]),  # hosts 0 and 1 when begin=1001, nph=2
  ])
  code, captured = run_cli([
    "validate", "--chains", str(path),
    "--nodes-per-host", "2", "--node-id-begin", "1001", "--json",
  ], capsys)
  assert code == 0, captured.out


def test_node_id_begin_defaults_to_min_observed(tmp_path, capsys):
  path = write_chains_csv(tmp_path / "c.csv", [
    (1, [tid(1001), tid(1002)]),
  ])
  code, captured = run_cli([
    "validate", "--chains", str(path), "--nodes-per-host", "2", "--json",
  ], capsys)
  assert code == 1
  report = json.loads(captured.out)
  assert report["summary"]["node_id_begin"] == 1001
  assert any("host 0" in e for e in report["errors"])


# ============================================================
# Chain-table cross-check
# ============================================================

def test_missing_chain_table_reference(tmp_path, capsys):
  chains = write_chains_csv(tmp_path / "chains.csv", [
    (1, [tid(1)]),
  ])
  table = write_table_csv(tmp_path / "table.csv", [1, 99])
  code, captured = run_cli([
    "validate", "--chains", str(chains), "--chain-table", str(table), "--json",
  ], capsys)
  assert code == 1
  report = json.loads(captured.out)
  assert 99 in report["chain_table"]["missing_chain_ids"]
  assert any("unknown ChainId 99" in e for e in report["errors"])


def test_unreferenced_chains_are_warnings(tmp_path, capsys):
  chains = write_chains_csv(tmp_path / "chains.csv", [
    (1, [tid(1)]),
    (2, [tid(2)]),
  ])
  table = write_table_csv(tmp_path / "table.csv", [1])
  code, captured = run_cli([
    "validate", "--chains", str(chains), "--chain-table", str(table), "--json",
  ], capsys)
  assert code == 0, captured.out
  report = json.loads(captured.out)
  assert report["valid"] is True
  assert report["chain_table"]["unreferenced_chain_ids"] == [2]
  assert any("not referenced" in w for w in report["warnings"])


def test_duplicate_chain_table_entries(tmp_path, capsys):
  chains = write_chains_csv(tmp_path / "chains.csv", [
    (1, [tid(1)]),
  ])
  table = tmp_path / "table.csv"
  table.write_text("ChainId\n1\n1\n")
  code, captured = run_cli([
    "validate", "--chains", str(chains), "--chain-table", str(table), "--json",
  ], capsys)
  assert code == 1
  assert any("duplicate chain table entry" in e
             for e in json.loads(captured.out)["errors"])


# ============================================================
# Balance / JSON schema
# ============================================================

def test_max_node_imbalance_failure(tmp_path, capsys):
  path = write_chains_csv(tmp_path / "c.csv", [
    (1, [tid(1, 0, 0)]),
    (2, [tid(1, 0, 1)]),
    (3, [tid(2, 0, 0)]),
  ])
  code, captured = run_cli([
    "validate", "--chains", str(path), "--max-node-imbalance", "0", "--json",
  ], capsys)
  assert code == 1
  report = json.loads(captured.out)
  assert report["balance"]["per_node"]["imbalance"] == 1
  assert report["balance"]["per_node"]["min"] == 1
  assert report["balance"]["per_node"]["max"] == 2
  assert any("node imbalance 1 exceeds" in e for e in report["errors"])


def test_max_node_imbalance_equal_to_threshold_passes(tmp_path, capsys):
  path = write_chains_csv(tmp_path / "c.csv", [
    (1, [tid(1, 0, 0)]),
    (2, [tid(1, 0, 1)]),
    (3, [tid(2, 0, 0)]),
  ])
  code, captured = run_cli([
    "validate", "--chains", str(path), "--max-node-imbalance", "1", "--json",
  ], capsys)
  assert code == 0, captured.out
  assert json.loads(captured.out)["balance"]["per_node"]["imbalance"] == 1


def test_validate_json_schema(tmp_path, capsys):
  path = write_chains_csv(tmp_path / "c.csv", [
    (10, [tid(1001), tid(1002)]),
    (11, [tid(1003), tid(1004)]),
  ])
  table = write_table_csv(tmp_path / "t.csv", [10, 11])
  code, captured = run_cli([
    "validate", "--chains", str(path), "--chain-table", str(table), "--json",
  ], capsys)
  assert code == 0
  report = json.loads(captured.out)
  assert set(report) >= {"valid", "errors", "warnings", "summary", "balance", "chain_table"}
  assert set(report["summary"]) == VALIDATE_SUMMARY_KEYS
  assert set(report["balance"]) == {"per_node", "per_disk"}
  assert BALANCE_STAT_KEYS <= set(report["balance"]["per_node"])
  assert BALANCE_STAT_KEYS <= set(report["balance"]["per_disk"])
  assert isinstance(report["balance"]["per_node"]["mean"], float)
  assert isinstance(report["balance"]["per_node"]["stddev"], float)
  assert isinstance(report["valid"], bool)
  node_counts = {c["node_id"]: c["count"] for c in report["balance"]["per_node"]["counts"]}
  assert node_counts == {1001: 1, 1002: 1, 1003: 1, 1004: 1}


def test_validate_human_output_and_library(tmp_path, capsys):
  path = write_chains_csv(tmp_path / "c.csv", [
    (1, [tid(1), tid(2)]),
  ])
  code, captured = run_cli(["validate", "--chains", str(path)], capsys)
  assert code == 0
  assert "Validation: PASS" in captured.out
  assert "Per-node balance" in captured.out
  report = validate_chain_table(path)
  assert report.valid
  assert report.summary["num_chains"] == 1


# ============================================================
# diff subcommand
# ============================================================

def test_diff_identical_tables(tmp_path, capsys):
  chains = [(1, [tid(1), tid(2)]), (2, [tid(3), tid(4)])]
  old = write_chains_csv(tmp_path / "old.csv", chains)
  new = write_chains_csv(tmp_path / "new.csv", chains)
  code, captured = run_cli([
    "diff", "--old", str(old), "--new", str(new), "--json", "--fail-on-changes",
  ], capsys)
  assert code == 0, captured.out
  report = json.loads(captured.out)
  assert report["unchanged_chains"] == 2
  assert report["added_chains"] == 0
  assert report["removed_chains"] == 0
  assert report["modified_chains"] == 0
  assert report["reordered_only_chains"] == 0
  assert report["targets_added"] == 0
  assert report["targets_removed"] == 0
  assert report["has_changes"] is False
  assert all(d["delta"] == 0 for d in report["node_deltas"])


def test_diff_expansion_added_chains_only(tmp_path, capsys):
  old = write_chains_csv(tmp_path / "old.csv", [
    (1, [tid(1)]),
  ])
  new = write_chains_csv(tmp_path / "new.csv", [
    (1, [tid(1)]),
    (2, [tid(2)]),
  ])
  code, captured = run_cli([
    "diff", "--old", str(old), "--new", str(new), "--json",
  ], capsys)
  assert code == 0
  report = json.loads(captured.out)
  assert report["unchanged_chains"] == 1
  assert report["added_chains"] == 1
  assert report["removed_chains"] == 0
  assert report["modified_chains"] == 0
  assert report["targets_added"] == 1
  assert report["targets_removed"] == 0
  assert report["added"] == [{"chain_id": 2, "targets": [tid(2)]}]
  deltas = {d["node_id"]: d for d in report["node_deltas"]}
  assert deltas[1]["old"] == 1 and deltas[1]["new"] == 1 and deltas[1]["delta"] == 0
  assert deltas[2]["old"] == 0 and deltas[2]["new"] == 1 and deltas[2]["delta"] == 1


def test_diff_target_replacement(tmp_path, capsys):
  old = write_chains_csv(tmp_path / "old.csv", [
    (1, [tid(1), tid(2)]),
  ])
  new = write_chains_csv(tmp_path / "new.csv", [
    (1, [tid(1), tid(3)]),
  ])
  code, captured = run_cli(["diff", "--old", str(old), "--new", str(new), "--json"], capsys)
  assert code == 0
  report = json.loads(captured.out)
  assert report["modified_chains"] == 1
  assert report["reordered_only_chains"] == 0
  assert report["targets_added"] == 1
  assert report["targets_removed"] == 1
  mod = report["modified"][0]
  assert mod["chain_id"] == 1
  assert mod["old_targets"] == [tid(1), tid(2)]
  assert mod["new_targets"] == [tid(1), tid(3)]
  assert mod["targets_added"] == [tid(3)]
  assert mod["targets_removed"] == [tid(2)]
  assert mod["reordered_only"] is False


def test_diff_replica_reorder_only(tmp_path, capsys):
  old = write_chains_csv(tmp_path / "old.csv", [
    (1, [tid(1), tid(2), tid(3)]),
  ])
  new = write_chains_csv(tmp_path / "new.csv", [
    (1, [tid(3), tid(1), tid(2)]),
  ])
  code, captured = run_cli(["diff", "--old", str(old), "--new", str(new), "--json"], capsys)
  assert code == 0
  report = json.loads(captured.out)
  assert report["unchanged_chains"] == 0
  assert report["modified_chains"] == 0
  assert report["reordered_only_chains"] == 1
  assert report["targets_added"] == 0
  assert report["targets_removed"] == 0
  assert report["reordered"][0]["reordered_only"] is True
  assert report["has_changes"] is True


def test_diff_removed_chains(tmp_path, capsys):
  old = write_chains_csv(tmp_path / "old.csv", [
    (1, [tid(1)]),
    (2, [tid(2)]),
  ])
  new = write_chains_csv(tmp_path / "new.csv", [
    (1, [tid(1)]),
  ])
  code, captured = run_cli(["diff", "--old", str(old), "--new", str(new), "--json"], capsys)
  assert code == 0
  report = json.loads(captured.out)
  assert report["removed_chains"] == 1
  assert report["removed"] == [{"chain_id": 2, "targets": [tid(2)]}]
  assert report["targets_removed"] == 1
  deltas = {d["node_id"]: d["delta"] for d in report["node_deltas"]}
  assert deltas[2] == -1


def test_diff_fail_on_changes_exit_codes(tmp_path, capsys):
  same = [(1, [tid(1)])]
  old = write_chains_csv(tmp_path / "old.csv", same)
  identical = write_chains_csv(tmp_path / "identical.csv", same)
  changed = write_chains_csv(tmp_path / "changed.csv", [
    (1, [tid(1)]),
    (2, [tid(2)]),
  ])
  reordered = write_chains_csv(tmp_path / "reordered.csv", [
    (1, [tid(2), tid(1)]),
  ])
  two = write_chains_csv(tmp_path / "two.csv", [
    (1, [tid(1), tid(2)]),
  ])
  code, _ = run_cli([
    "diff", "--old", str(old), "--new", str(identical), "--fail-on-changes",
  ], capsys)
  assert code == 0
  code, _ = run_cli([
    "diff", "--old", str(old), "--new", str(changed), "--fail-on-changes",
  ], capsys)
  assert code == 1
  code, _ = run_cli([
    "diff", "--old", str(two), "--new", str(reordered), "--fail-on-changes",
  ], capsys)
  assert code == 1


def test_diff_json_schema_and_human_output(tmp_path, capsys):
  old = write_chains_csv(tmp_path / "old.csv", [
    (1, [tid(1), tid(2)]),
  ])
  new = write_chains_csv(tmp_path / "new.csv", [
    (1, [tid(1), tid(2)]),
    (2, [tid(3), tid(4)]),
  ])
  code, captured = run_cli(["diff", "--old", str(old), "--new", str(new), "--json"], capsys)
  assert code == 0
  report = json.loads(captured.out)
  assert DIFF_COUNT_KEYS <= set(report)
  assert {"added", "removed", "modified", "reordered", "node_deltas", "errors", "has_changes"} <= set(report)
  code, captured = run_cli(["diff", "--old", str(old), "--new", str(new)], capsys)
  assert code == 0
  assert "added_chains: 1" in captured.out
  assert "Per-node target counts:" in captured.out


def test_diff_library_matches_cli(tmp_path):
  old = write_chains_csv(tmp_path / "old.csv", [(1, [tid(1)])])
  new = write_chains_csv(tmp_path / "new.csv", [(1, [tid(1)]), (2, [tid(2)])])
  report = diff_chain_tables(old, new)
  assert report.added_chains == 1
  assert report.unchanged_chains == 1
  assert report.has_changes


def test_cli_missing_subcommand_exits_2(capsys):
  with pytest.raises(SystemExit) as exc:
    cli_main([])
  assert exc.value.code == 2
