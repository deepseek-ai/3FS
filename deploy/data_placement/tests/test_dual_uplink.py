import shutil
import subprocess
import pytest

from src.model import asymmetric_bibd_tabu_dual_uplink_cpp as du


def test_parse_topology_rejects_empty_or_non_leaf_topology(tmp_path):
  topo = tmp_path / "tor_topology.txt"
  topo.write_text("node0 nodeid=0 Leaf0\nnode0 nodeid=0 Leaf1\n", encoding="utf-8")
  with pytest.raises(ValueError, match="no valid leaf-switch"):
    du.parse_topology(str(topo))


def test_verify_catches_duplicate_ec_shards_and_invalid_switch_ids(tmp_path):
  topo = tmp_path / "valid.txt"
  topo.write_text(
    "m0 nodeid=0 leaf0\nm0 nodeid=0 leaf1\n"
    "m1 nodeid=1 leaf0\nm1 nodeid=1 leaf1\n"
    "m2 nodeid=2 leaf2\n",
    encoding="utf-8",
  )
  corrupt_stdout = """\
v=3, S=3, groups=1, group_size=3, CAP=8
per-group BIBD: b=3, r=2, k=2, T=2
AGGREGATE: violations=0, max_lambda_range=0
PARTITION_BEGIN
GROUP 0: 0 1 2
PARTITION_END
ROW_SETS_BEGIN
GROUP 0 NODE 0: 0 0
GROUP 0 NODE 1: 1 2
GROUP 0 NODE 2: 1 2
ROW_SETS_END
SW_ASSIGN_BEGIN
NODE 0 SW1 0 SW2 1
NODE 1 SW1 0 SW2 1
SW_ASSIGN_END
MACHINE_NAMES_BEGIN
NODE 0 NAME m0
NODE 1 NAME m1
NODE 2 NAME m2
MACHINE_NAMES_END
LEAF_NAMES_BEGIN
SW 0 NAME leaf0
SW 1 NAME leaf1
SW 2 NAME leaf2
LEAF_NAMES_END
Verification: OK (all 1 groups)
"""
  result = du._parse_output(corrupt_stdout)
  errors = du.verify(result, str(topo))
  assert any("duplicate" in e for e in errors), errors
  assert any("invalid switch id" in e for e in errors), errors


def test_write_html_supports_30_plus_subgroups(tmp_path):
  G = 35
  result = du.DualUplinkResult(
    v=G * 2,
    S=2,
    G=G,
    group_size=2,
    b=2,
    r=1,
    k=1,
    T=1,
    CAP=2,
    sa_overflow=0,
    sa_max_load=1,
    sa_sw_sos=G * 4,
    groups=[[2 * g, 2 * g + 1] for g in range(G)],
    row_sets={2 * g: [0] for g in range(G)} | {2 * g + 1: [1] for g in range(G)},
    sw1=[0, 1] * G,
    sw2=[0, 1] * G,
    machine_names=[f"m{i}" for i in range(G * 2)],
    leaf_names=["leaf0", "leaf1"],
    group_violations=[0] * G,
    group_lam_ranges=[0] * G,
    group_dists=[{0: 1} for _ in range(G)],
    aggregate_violations=0,
    max_lam_range=0,
    ok=True,
    raw_stdout="",
  )
  out_html = tmp_path / "dual_uplink.html"
  du.write_html(result, str(out_html))
  assert out_html.is_file()
  assert out_html.stat().st_size > 0


@pytest.mark.skipif(shutil.which("g++") is None, reason="g++ required for C++ binary test")
def test_cpp_binary_rejects_empty_topology_and_solves_valid_topology(tmp_path):
  empty_topo = tmp_path / "empty_tor.txt"
  empty_topo.write_text("m0 nodeid=0 tor0\nm0 nodeid=0 tor1\n", encoding="utf-8")
  bin_path = tmp_path / "dual_uplink_bin"
  subprocess.run(
    ["g++", "-O2", "-std=c++17", "-o", str(bin_path), du._SRC_PATH],
    check=True,
  )
  proc = subprocess.run(
    [
      str(bin_path),
      "--topology-file",
      str(empty_topo),
      "--b",
      "3",
      "--r",
      "2",
      "--k",
      "2",
      "--EC-tolerance",
      "2",
      "--CAP",
      "4",
      "--time-budget",
      "0.2",
    ],
    capture_output=True,
    text=True,
  )
  assert proc.returncode == 2
  assert "no valid leaf" in proc.stderr.lower() or "empty" in proc.stderr.lower()

  valid_topo = tmp_path / "valid_dual.txt"
  valid_topo.write_text(
    "m0 nodeid=0 leaf0\nm0 nodeid=0 leaf1\n"
    "m1 nodeid=1 leaf0\nm1 nodeid=1 leaf1\n"
    "m2 nodeid=2 leaf1\nm2 nodeid=2 leaf2\n",
    encoding="utf-8",
  )
  ok_proc = subprocess.run(
    [
      str(bin_path),
      "--topology-file",
      str(valid_topo),
      "--b",
      "3",
      "--r",
      "2",
      "--k",
      "2",
      "--EC-tolerance",
      "2",
      "--CAP",
      "4",
      "--time-budget",
      "0.3",
    ],
    capture_output=True,
    text=True,
    check=True,
  )
  parsed = du._parse_output(ok_proc.stdout)
  assert parsed.ok
  assert du.verify(parsed, str(valid_topo)) == []

