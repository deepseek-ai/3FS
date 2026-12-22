import json
import re

import pytest

from src.setup.gen_chain_table import generate_chains
from src.setup.visualize_chain_table import (
  Batch, build_table_data, check_alignment, generate_cluster_chains, node_ranges_label, parse_batch, render_html)


# 3-node CR matrix, 2 replicas, 2 targets/disk: groups {1,2}, {2,3}, {1,3}.
CR_MATRIX = {(1, 1): True, (2, 1): True, (2, 2): True, (3, 2): True, (1, 3): True, (3, 3): True}
# 3-node EC matrix, groups of 3, 2 targets/disk: two groups spanning all 3 nodes.
EC_MATRIX = {(n, g): True for n in (1, 2, 3) for g in (1, 2)}

NODE_IDS = list(range(10001, 10013))  # 12 nodes = 6 hosts x 2 NUMA nodes
NUM_NODES_PER_HOST = 2
NUM_DISKS = 3


def _build(chain_table_type, matrix, host_stripe, prefix):
  chains = generate_chains(
    chain_table_type=chain_table_type, node_id_list=NODE_IDS, num_nodes_per_host=NUM_NODES_PER_HOST,
    num_disks_per_node=NUM_DISKS, num_targets_per_disk=2, target_id_prefix=prefix,
    chain_id_prefix=prefix, incidence_matrix=matrix, host_stripe=host_stripe)
  data = build_table_data(
    chain_table_type=chain_table_type, chains=chains, node_order=NODE_IDS,
    num_nodes_per_host=NUM_NODES_PER_HOST, num_disks_per_node=NUM_DISKS, host_stripe=host_stripe,
    incidence_matrix=matrix)
  return chains, data


@pytest.mark.parametrize("chain_table_type, matrix, host_stripe, num_stripes, targets_per_chain", [
  ("CR", CR_MATRIX, 6, 1, 2),   # 2 host blocks per stripe -> 4 columns in one stripe
  ("EC", EC_MATRIX, -1, 2, 1),  # default stripe = 3 hosts -> 2 stripes of 2 columns
])
def test_build_table_data(chain_table_type, matrix, host_stripe, num_stripes, targets_per_chain):
  chains, data = _build(chain_table_type, matrix, host_stripe, prefix=10)
  ch = data["chains"]

  assert data["type"] == chain_table_type
  assert data["matrixNodes"] == 3
  assert data["numStripes"] == num_stripes
  assert data["targetsPerChain"] == targets_per_chain
  assert data["role"] == {"CR": "metadata", "EC": "payload"}[chain_table_type]
  assert data["slotBlock"] * num_stripes * NUM_DISKS == len(chains)
  assert ch["id"] == [c.chain_id for c in chains]  # emission order preserved
  assert len(ch["node"]) == len(ch["tid"]) == len(chains) * targets_per_chain
  assert ch["tid"] == [str(t.target_id) for c in chains for t in c.target_list]

  # Every node is in exactly one column; a column = 3 distinct hosts sharing one NUMA slot.
  assert len(data["columns"]) == len(NODE_IDS) // 3
  assert sorted(p for col in data["columns"] for p in col["nodes"]) == list(range(len(NODE_IDS)))
  for ci, col in enumerate(data["columns"]):
    assert col["id"] == 10 + ci
    assert len({p // NUM_NODES_PER_HOST for p in col["nodes"]}) == 3
    assert {p % NUM_NODES_PER_HOST for p in col["nodes"]} == {col["slot"]}
    assert all(data["nodeCol"][p] == ci for p in col["nodes"])

  # Each (column, disk) block is a contiguous run of the table, and targets stay in their column.
  seen, prev = set(), None
  for i, key in enumerate(zip(ch["col"], ch["disk"])):
    if key != prev:
      assert key not in seen, f"block {key} is not contiguous (position {i})"
      seen.add(key)
      prev = key
    col_nodes = set(data["columns"][key[0]]["nodes"])
    assert all(p in col_nodes for p in ch["node"][i * targets_per_chain:(i + 1) * targets_per_chain])
  assert len(seen) == len(data["columns"]) * NUM_DISKS

  # Disk slot k = (stripe k // NUM_DISKS, disk k % NUM_DISKS) is one contiguous run of slotBlock chains.
  for i, (col, disk) in enumerate(zip(ch["col"], ch["disk"])):
    assert divmod(i // data["slotBlock"], NUM_DISKS) == (data["columns"][col]["stripe"], disk)


def test_ec_groups_are_consecutive_and_host_isolated():
  _, data = _build("EC", EC_MATRIX, -1, prefix=100)
  ch = data["chains"]
  for i in range(0, len(ch["id"]), data["groupSize"]):
    group = ch["group"][i:i + data["groupSize"]]
    assert len(set(group)) == 1, f"chains {ch['id'][i:i + data['groupSize']]} split across groups {group}"
    hosts = [p // NUM_NODES_PER_HOST for p in ch["node"][i:i + data["groupSize"]]]
    assert len(set(hosts)) == len(hosts)


def test_render_html_embeds_data(tmp_path):
  _, cr = _build("CR", CR_MATRIX, 6, prefix=10)
  _, ec = _build("EC", EC_MATRIX, 6, prefix=100)
  # EC passed first: the page still lists CR (metadata) first.
  batches = [Batch(NODE_IDS, {"CR": (10, 10), "EC": (100, 100)})]
  path = render_html(batches, NUM_NODES_PER_HOST, [ec, cr], str(tmp_path / "viz" / "chains.html"))
  page = open(path).read()

  assert "__DATA_JSON__" not in page and "__PLOTLYJS__" not in page and "__TITLE__" not in page
  assert "Plotly" in page
  match = re.search(r'<script type="application/json" id="viz-data">(.*?)</script>', page, re.S)
  data = json.loads(match.group(1))
  assert [t["type"] for t in data["tables"]] == ["CR", "EC"]
  assert data["aligned"] is True
  assert data["cluster"]["nodeIds"] == NODE_IDS
  assert data["cluster"]["batches"] == [dict(label="10001–10012", start=0, end=12, prefixes={"CR": 10, "EC": 100})]
  assert data["tables"][0]["chains"] == cr["chains"]


def test_check_alignment():
  """CR metadata and EC payload built with the same host_stripe share every disk slot's disks."""
  _, cr = _build("CR", CR_MATRIX, 6, prefix=10)
  _, ec = _build("EC", EC_MATRIX, 6, prefix=100)
  assert check_alignment([cr, ec]) == (True, "")

  _, ec_default = _build("EC", EC_MATRIX, -1, prefix=100)  # stripe = 3 hosts, CR uses 6
  aligned, note = check_alignment([cr, ec_default])
  assert not aligned and "host_stripe" in note
  assert check_alignment([cr])[0] is False


@pytest.mark.parametrize("invalid", ["15006-15001", "15001-", "999999-1000000"])
def test_batch_rejects_one_invalid_range_among_valid_nodes(invalid):
  with pytest.raises(ValueError, match=invalid):
    parse_batch(f"10001-10006,{invalid}:200:600", ["CR", "EC"])


def test_batch_accepts_mixed_singletons_and_ranges():
  batch = parse_batch("15001, 10001-10002, 10003-10003:200", ["CR"])
  assert batch.node_ids == [10001, 10002, 10003, 15001]


def test_parse_batch_and_labels():
  b = parse_batch("10081-10084,15001-15002:200:600", ["CR", "EC"])
  assert b.node_ids == [10081, 10082, 10083, 10084, 15001, 15002]
  assert b.prefixes == {"CR": (200, 200), "EC": (600, 600)}
  assert parse_batch("10001-10040:100", ["CR"]).prefixes == {"CR": (100, 100)}
  assert parse_batch("10001-10010::300", ["EC"]).prefixes == {"EC": (300, 300)}
  with pytest.raises(AssertionError, match="missing EC prefix"):
    parse_batch("10001-10010:100", ["CR", "EC"])
  assert node_ranges_label([15001, 10081, 10082, 10083, 15002, 20000]) == "10081–10083, 15001–15002, 20000"


def _cluster(batches, chain_table_type="CR", matrix=CR_MATRIX):
  kwargs = dict(num_nodes_per_host=NUM_NODES_PER_HOST, num_disks_per_node=NUM_DISKS, num_targets_per_disk=2,
                incidence_matrix=matrix, host_stripe=3)
  chains = generate_cluster_chains(chain_table_type, batches, **kwargs)
  node_order = [n for b in batches for n in b.node_ids]
  data = build_table_data(chain_table_type, chains, node_order, NUM_NODES_PER_HOST, NUM_DISKS, 3, matrix)
  return chains, data


def test_batches_reproduce_append_only_expansion():
  """Original 6 hosts + a 6-host upgrade (prefix continues) == generating the whole cluster at once."""
  full = generate_chains(chain_table_type="CR", node_id_list=list(range(10001, 10025)), num_nodes_per_host=2,
                         num_disks_per_node=NUM_DISKS, num_targets_per_disk=2, target_id_prefix=10,
                         chain_id_prefix=10, incidence_matrix=CR_MATRIX, host_stripe=3)
  batches = [Batch(list(range(10001, 10013)), {"CR": (10, 10)}), Batch(list(range(10013, 10025)), {"CR": (14, 14)})]
  chains, data = _cluster(batches)
  assert chains == full
  assert [c["id"] for c in data["columns"]] == list(range(10, 18))
  assert data["numStripes"] == 4


def test_batches_with_interleaved_node_ids():
  """Preserve deployment order when an upgrade fills a gap in the original node IDs."""
  original = Batch(list(range(10001, 10007)) + list(range(20001, 20007)), {"CR": (10, 10), "EC": (100, 100)})
  upgrade = Batch(list(range(10007, 10013)), {"CR": (14, 14), "EC": (104, 104)})
  cr_chains, cr = _cluster([original, upgrade])
  ec_chains, ec = _cluster([original, upgrade], "EC", EC_MATRIX)

  # Original batch's chains come first and are exactly what the original deployment generated.
  alone = generate_cluster_chains("CR", [original], num_nodes_per_host=2, num_disks_per_node=NUM_DISKS,
                                  num_targets_per_disk=2, incidence_matrix=CR_MATRIX, host_stripe=3)
  assert cr_chains[:len(alone)] == alone
  # Columns 14..15 (the upgrade) sit on the upgrade's nodes, after 20001..20006 in cluster order.
  node_order = original.node_ids + upgrade.node_ids
  for col in cr["columns"]:
    ids = {node_order[p] for p in col["nodes"]}
    assert ids <= set(upgrade.node_ids) if col["id"] >= 14 else ids <= set(original.node_ids)
  assert check_alignment([cr, ec]) == (True, "")


def test_batches_reject_overlapping_prefixes():
  batches = [Batch(list(range(10001, 10013)), {"CR": (10, 10)}), Batch(list(range(10013, 10025)), {"CR": (12, 12)})]
  with pytest.raises(AssertionError, match="duplicate chain ids"):
    _cluster(batches)
