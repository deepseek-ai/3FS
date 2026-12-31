from collections import Counter
import glob
import os.path
import pytest
from typing import List

from src.model.data_placement import DataPlacementModel
from src.setup.gen_chain_table import generate_chains, Chain


# ============================================================
# Verification helpers
# ============================================================

def verify_no_duplicate_chain_ids(chains: List[Chain]):
  """Verify all chain_ids are unique."""
  chain_ids = [c.chain_id for c in chains]
  assert len(chain_ids) == len(set(chain_ids)), \
    f"duplicate chain_ids found: {[cid for cid, cnt in Counter(chain_ids).items() if cnt > 1]}"


def verify_chain_count(chains: List[Chain], num_nodes: int, num_disks_per_node: int,
                       num_targets_per_disk: int, chain_table_type: str, group_size: int):
  """Verify total number of chains matches expected count."""
  if chain_table_type == "EC":
    expected = num_nodes * num_disks_per_node * num_targets_per_disk
  else:
    expected = num_nodes * num_disks_per_node * num_targets_per_disk // group_size
  assert len(chains) == expected, \
    f"expected {expected} chains, got {len(chains)}"


def verify_targets_per_chain(chains: List[Chain], chain_table_type: str, group_size: int):
  """Verify each chain has the correct number of targets."""
  if chain_table_type == "EC":
    for chain in chains:
      assert len(chain.target_list) == 1, \
        f"EC chain {chain.chain_id} has {len(chain.target_list)} targets, expected 1"
  else:
    for chain in chains:
      assert len(chain.target_list) == group_size, \
        f"CR chain {chain.chain_id} has {len(chain.target_list)} targets, expected {group_size}"


def verify_balanced_targets(chains: List[Chain]):
  """Verify targets are evenly distributed across nodes."""
  all_targets = [t for c in chains for t in c.target_list]
  targets_per_node = Counter(t.node_id for t in all_targets)
  counts = list(targets_per_node.values())
  assert all(c == counts[0] for c in counts), \
    f"unbalanced target distribution across nodes: {targets_per_node}"


def verify_host_isolation(chains: List[Chain], node_id_list: List[int], num_nodes_per_host: int):
  """Verify no chain has multiple targets on the same physical host."""
  if num_nodes_per_host <= 1:
    return  # no host isolation constraint when 1 node per host
  node_id_list_sorted = sorted(node_id_list)
  node_to_host = {nid: idx // num_nodes_per_host for idx, nid in enumerate(node_id_list_sorted)}
  for chain in chains:
    host_ids = [node_to_host[t.node_id] for t in chain.target_list]
    assert len(host_ids) == len(set(host_ids)), \
      f"chain {chain.chain_id} has multiple targets on the same host: " \
      f"{[(t.node_id, node_to_host[t.node_id]) for t in chain.target_list]}"


def verify_sorted_output(chains: List[Chain]):
  """Verify chains are sorted by chain_id."""
  chain_ids = [c.chain_id for c in chains]
  assert chain_ids == sorted(chain_ids), "chains are not sorted by chain_id"


def verify_stripe_order(chains: List[Chain], chain_id_prefix: int,
                        num_nodes_in_matrix: int, host_stripe: int,
                        num_nodes_per_host: int):
  """Verify chains are emitted in stripe -> disk -> column order.

  chain_id encoding: ((chain_id_prefix + col_idx) * 1000 + disk + 1) * 1000 + chain_idx
  so col_idx and disk can be recovered from each chain_id.
  """
  cols_per_stripe = host_stripe // num_nodes_in_matrix * num_nodes_per_host
  keys = []
  for c in chains:
    col_idx = c.chain_id // 1_000_000 - chain_id_prefix
    disk = (c.chain_id // 1_000) % 1_000 - 1
    chain_idx = c.chain_id % 1_000
    keys.append((col_idx // cols_per_stripe, disk, col_idx, chain_idx))
  assert keys == sorted(keys), "chains are not in stripe -> disk -> column order"


def verify_colocated_blocks(cr_chains: List[Chain], ec_chains: List[Chain], *,
                            cr_matrix_nodes: int, cr_replicas: int,
                            ec_matrix_nodes: int, ec_group_size: int,
                            num_targets_per_disk: int, host_stripe: int,
                            num_nodes_per_host: int, expected_blocks=None):
  """Verify CR and EC outputs are co-located by host_stripe.

  Each block of cr_block CR chains covers the same (node_id, disk_index) set as
  the matching block of ec_block EC chains. A stripe spans host_stripe hosts =
  host_stripe * num_nodes_per_host nodes on a single disk.

    cr_block = b_cr * nodes_per_stripe / v_cr,  where b_cr = v_cr * r / k_cr (chains per disk per matrix)
    ec_block = b_ec * k_ec * nodes_per_stripe / v_ec  (EC has one chain per target slot)
  """
  nodes_per_stripe = host_stripe * num_nodes_per_host
  cr_b = cr_matrix_nodes * num_targets_per_disk // cr_replicas
  ec_b = ec_matrix_nodes * num_targets_per_disk // ec_group_size
  cr_block = cr_b * nodes_per_stripe // cr_matrix_nodes
  ec_block = ec_b * ec_group_size * nodes_per_stripe // ec_matrix_nodes
  if expected_blocks is not None:
    assert (cr_block, ec_block) == expected_blocks, \
      f"computed blocks {(cr_block, ec_block)} != expected {expected_blocks}"
  assert len(cr_chains) // cr_block == len(ec_chains) // ec_block
  for i in range(len(cr_chains) // cr_block):
    cr_nd = {(t.node_id, t.disk_index)
             for c in cr_chains[i * cr_block:(i + 1) * cr_block] for t in c.target_list}
    ec_nd = {(t.node_id, t.disk_index)
             for c in ec_chains[i * ec_block:(i + 1) * ec_block] for t in c.target_list}
    assert cr_nd == ec_nd, \
      f"block {i}: CR and EC chains cover different (node, disk) sets"
    # each block spans nodes_per_stripe nodes on a single disk
    assert len(cr_nd) == len(ec_nd) == nodes_per_stripe, \
      f"block {i}: |cr_nd|={len(cr_nd)} |ec_nd|={len(ec_nd)} != nodes_per_stripe={nodes_per_stripe}"



# ============================================================
# Tests
# ============================================================

@pytest.mark.parametrize("chain_table_type", ["CR", "EC"])
def test_generate_chains_rejects_unbalanced_matrix_rows(chain_table_type):
  # All four groups have two members and there are eight entries in total.
  # Splitting the sorted group IDs into pairs would move node 1's group 3 to node 2.
  matrix = {(1, 1): True, (1, 2): True, (1, 3): True, (2, 4): True,
            (3, 1): True, (3, 2): True, (4, 3): True, (4, 4): True}
  with pytest.raises(ValueError, match="node 1 has 3 targets.*expected 2"):
    generate_chains(
      chain_table_type=chain_table_type, node_id_list=[101, 102, 103, 104],
      num_nodes_per_host=1, num_disks_per_node=1, num_targets_per_disk=2,
      target_id_prefix=10, chain_id_prefix=10, incidence_matrix=matrix)


@pytest.mark.parametrize('num_nodes, num_disks_per_node, num_targets_per_disk, num_replicas', [(5, 10, 6, 2), (10, 10, 9, 3)])
def test_generate_cr_chains(num_nodes: int, num_disks_per_node: int, num_targets_per_disk: int, num_replicas: int):
  model = DataPlacementModel(
    chain_table_type="CR",
    num_nodes=num_nodes,
    num_targets_per_disk=num_targets_per_disk,
    group_size=num_replicas,
    qlinearize=True,
    relax_lb=1,
    relax_ub=1,
  )
  instance = model.run(solver="appsi_highs", max_timelimit=15, auto_relax=True, output_root="tests/output")

  node_id_list = list(range(1, 3*num_nodes+1, 3))
  chains = generate_chains(
    chain_table_type="CR",
    node_id_list=node_id_list,
    num_nodes_per_host=1,
    num_disks_per_node=num_disks_per_node,
    num_targets_per_disk=num_targets_per_disk,
    target_id_prefix=1,
    chain_id_prefix=9,
    incidence_matrix=model.get_incidence_matrix(instance))

  verify_no_duplicate_chain_ids(chains)
  verify_chain_count(chains, num_nodes, num_disks_per_node, num_targets_per_disk, "CR", num_replicas)
  verify_targets_per_chain(chains, "CR", num_replicas)
  verify_balanced_targets(chains)
  verify_sorted_output(chains)


@pytest.mark.parametrize('num_nodes, num_disks_per_node, num_targets_per_disk, ec_group_size', [(20, 10, 6, 12), (25, 10, 12, 20)])
def test_generate_ec_chains(num_nodes: int, num_disks_per_node: int, num_targets_per_disk: int, ec_group_size: int):
  model = DataPlacementModel(
    chain_table_type="EC",
    num_nodes=num_nodes,
    num_targets_per_disk=num_targets_per_disk,
    group_size=ec_group_size,
    qlinearize=True,
    relax_lb=1,
    relax_ub=1,
  )
  instance = model.run(solver="appsi_highs", max_timelimit=15, auto_relax=True, output_root="tests/output")

  node_id_list = list(range(1, 3*num_nodes+1, 3))
  chains = generate_chains(
    chain_table_type="EC",
    node_id_list=node_id_list,
    num_nodes_per_host=1,
    num_disks_per_node=num_disks_per_node,
    num_targets_per_disk=num_targets_per_disk,
    target_id_prefix=1,
    chain_id_prefix=9,
    incidence_matrix=model.get_incidence_matrix(instance))

  verify_no_duplicate_chain_ids(chains)
  verify_chain_count(chains, num_nodes, num_disks_per_node, num_targets_per_disk, "EC", ec_group_size)
  verify_targets_per_chain(chains, "EC", ec_group_size)
  verify_balanced_targets(chains)
  verify_sorted_output(chains)


@pytest.mark.parametrize('num_nodes, num_disks_per_node, num_targets_per_disk, num_replicas, num_nodes_per_host', [
  (5, 10, 6, 2, 1),
  (10, 10, 6, 2, 2),
])
def test_generate_cr_chains_multi_group(num_nodes: int, num_disks_per_node: int, num_targets_per_disk: int, num_replicas: int, num_nodes_per_host: int):
  """Test that multi-group replication works: use a small incidence matrix for many nodes."""
  matrix_nodes = num_nodes // num_nodes_per_host
  model = DataPlacementModel(
    chain_table_type="CR",
    num_nodes=matrix_nodes,
    num_targets_per_disk=num_targets_per_disk,
    group_size=num_replicas,
    qlinearize=True,
    relax_lb=1,
    relax_ub=1,
  )
  instance = model.run(solver="appsi_highs", max_timelimit=15, auto_relax=True, output_root="tests/output")
  incidence_matrix = model.get_incidence_matrix(instance)

  node_id_list = list(range(10001, 10001 + num_nodes))
  chains = generate_chains(
    chain_table_type="CR",
    node_id_list=node_id_list,
    num_nodes_per_host=num_nodes_per_host,
    num_disks_per_node=num_disks_per_node,
    num_targets_per_disk=num_targets_per_disk,
    target_id_prefix=10,
    chain_id_prefix=10,
    incidence_matrix=incidence_matrix)

  verify_no_duplicate_chain_ids(chains)
  verify_chain_count(chains, num_nodes, num_disks_per_node, num_targets_per_disk, "CR", num_replicas)
  verify_targets_per_chain(chains, "CR", num_replicas)
  verify_balanced_targets(chains)
  verify_host_isolation(chains, node_id_list, num_nodes_per_host)
  verify_stripe_order(chains, chain_id_prefix=10, num_nodes_in_matrix=matrix_nodes,
                      host_stripe=matrix_nodes, num_nodes_per_host=num_nodes_per_host)


@pytest.mark.parametrize('num_nodes, num_disks_per_node, num_targets_per_disk, ec_group_size, num_nodes_per_host', [
  (20, 10, 6, 10, 2),
])
def test_generate_ec_chains_multi_group(num_nodes: int, num_disks_per_node: int, num_targets_per_disk: int, ec_group_size: int, num_nodes_per_host: int):
  """Test EC chains with num_nodes_per_host > 1."""
  matrix_nodes = num_nodes // num_nodes_per_host
  model = DataPlacementModel(
    chain_table_type="EC",
    num_nodes=matrix_nodes,
    num_targets_per_disk=num_targets_per_disk,
    group_size=ec_group_size,
    qlinearize=True,
    relax_lb=1,
    relax_ub=1,
  )
  instance = model.run(solver="appsi_highs", max_timelimit=15, auto_relax=True, output_root="tests/output")
  incidence_matrix = model.get_incidence_matrix(instance)

  node_id_list = list(range(10001, 10001 + num_nodes))
  chains = generate_chains(
    chain_table_type="EC",
    node_id_list=node_id_list,
    num_nodes_per_host=num_nodes_per_host,
    num_disks_per_node=num_disks_per_node,
    num_targets_per_disk=num_targets_per_disk,
    target_id_prefix=10,
    chain_id_prefix=10,
    incidence_matrix=incidence_matrix)

  verify_no_duplicate_chain_ids(chains)
  verify_chain_count(chains, num_nodes, num_disks_per_node, num_targets_per_disk, "EC", ec_group_size)
  verify_targets_per_chain(chains, "EC", ec_group_size)
  verify_balanced_targets(chains)
  verify_host_isolation(chains, node_id_list, num_nodes_per_host)
  verify_stripe_order(chains, chain_id_prefix=10, num_nodes_in_matrix=matrix_nodes,
                      host_stripe=matrix_nodes, num_nodes_per_host=num_nodes_per_host)


@pytest.mark.parametrize('num_nodes_per_host', [2, 4])
def test_host_isolation_cr(num_nodes_per_host: int):
  """Verify that CR chains never have two targets on the same physical host."""
  num_nodes = 5 * num_nodes_per_host  # 5 hosts * num_nodes_per_host
  num_replicas = 2
  num_disks_per_node = 5
  num_targets_per_disk = 6

  model = DataPlacementModel(
    chain_table_type="CR",
    num_nodes=5,  # solve for 5 abstract nodes (= 5 hosts)
    num_targets_per_disk=num_targets_per_disk,
    group_size=num_replicas,
    qlinearize=True,
    relax_lb=1,
    relax_ub=1,
  )
  instance = model.run(solver="appsi_highs", max_timelimit=15, auto_relax=True, output_root="tests/output")
  incidence_matrix = model.get_incidence_matrix(instance)

  node_id_list = list(range(10001, 10001 + num_nodes))
  chains = generate_chains(
    chain_table_type="CR",
    node_id_list=node_id_list,
    num_nodes_per_host=num_nodes_per_host,
    num_disks_per_node=num_disks_per_node,
    num_targets_per_disk=num_targets_per_disk,
    target_id_prefix=10,
    chain_id_prefix=10,
    incidence_matrix=incidence_matrix)

  verify_no_duplicate_chain_ids(chains)
  verify_chain_count(chains, num_nodes, num_disks_per_node, num_targets_per_disk, "CR", num_replicas)
  verify_targets_per_chain(chains, "CR", num_replicas)
  verify_balanced_targets(chains)
  verify_host_isolation(chains, node_id_list, num_nodes_per_host)
  verify_stripe_order(chains, chain_id_prefix=10, num_nodes_in_matrix=5,
                      host_stripe=5, num_nodes_per_host=num_nodes_per_host)


def test_generate_chains_host_stripe_cr_ec_alignment():
  """Check CR and EC alignment across 90 hosts with two nodes per host.

  host_stripe=15 hosts. For CR (5-node matrix) a stripe holds 3 sub-batches *
  2 NUMA slots = 6 columns/stripe; for EC (15-node matrix), 1 sub-batch * 2
  slots = 2 columns/stripe. Both are striped (not globally sorted by chain_id).
  """
  num_nodes = 180
  num_disks_per_node = 10
  num_targets_per_disk = 6
  num_nodes_per_host = 2
  host_stripe = 15
  node_id_list = list(range(10101, 10281))

  # ---- CR ----
  cr_replicas = 2
  cr_matrix_nodes = 5
  cr_model = DataPlacementModel(
    chain_table_type="CR",
    num_nodes=cr_matrix_nodes,
    num_targets_per_disk=num_targets_per_disk,
    group_size=cr_replicas,
    qlinearize=True,
    relax_lb=2,
    relax_ub=1,
  )
  cr_instance = cr_model.run(solver="appsi_highs", max_timelimit=15, auto_relax=True, output_root="tests/output")
  cr_matrix = cr_model.get_incidence_matrix(cr_instance)

  cr_chains = generate_chains(
    chain_table_type="CR",
    node_id_list=node_id_list,
    num_nodes_per_host=num_nodes_per_host,
    num_disks_per_node=num_disks_per_node,
    num_targets_per_disk=num_targets_per_disk,
    target_id_prefix=10,
    chain_id_prefix=10,
    host_stripe=host_stripe,
    incidence_matrix=cr_matrix)

  verify_no_duplicate_chain_ids(cr_chains)
  verify_chain_count(cr_chains, num_nodes, num_disks_per_node, num_targets_per_disk, "CR", cr_replicas)
  verify_targets_per_chain(cr_chains, "CR", cr_replicas)
  verify_balanced_targets(cr_chains)
  verify_host_isolation(cr_chains, node_id_list, num_nodes_per_host)
  verify_stripe_order(cr_chains, chain_id_prefix=10, num_nodes_in_matrix=cr_matrix_nodes, host_stripe=host_stripe, num_nodes_per_host=num_nodes_per_host)

  # ---- EC ----
  ec_group_size = 10
  ec_matrix_nodes = 15
  ec_model = DataPlacementModel(
    chain_table_type="EC",
    num_nodes=ec_matrix_nodes,
    num_targets_per_disk=num_targets_per_disk,
    group_size=ec_group_size,
    qlinearize=True,
    relax_lb=2,
    relax_ub=1,
  )
  ec_instance = ec_model.run(solver="appsi_highs", max_timelimit=15, auto_relax=True, output_root="tests/output")
  ec_matrix = ec_model.get_incidence_matrix(ec_instance)

  ec_chains = generate_chains(
    chain_table_type="EC",
    node_id_list=node_id_list,
    num_nodes_per_host=num_nodes_per_host,
    num_disks_per_node=num_disks_per_node,
    num_targets_per_disk=num_targets_per_disk,
    target_id_prefix=100,
    chain_id_prefix=100,
    host_stripe=host_stripe,
    incidence_matrix=ec_matrix)

  verify_no_duplicate_chain_ids(ec_chains)
  verify_chain_count(ec_chains, num_nodes, num_disks_per_node, num_targets_per_disk, "EC", ec_group_size)
  verify_targets_per_chain(ec_chains, "EC", ec_group_size)
  verify_balanced_targets(ec_chains)
  verify_host_isolation(ec_chains, node_id_list, num_nodes_per_host)
  verify_stripe_order(ec_chains, chain_id_prefix=100, num_nodes_in_matrix=ec_matrix_nodes, host_stripe=host_stripe, num_nodes_per_host=num_nodes_per_host)

  # ec_chain_cnt must be a multiple of cr_chain_cnt (matches the shell script's assertion)
  assert len(ec_chains) % len(cr_chains) == 0

  # host_stripe co-locates the two outputs: each block of cr_block CR chains
  # covers the same (node_id, disk_index) set as the matching block of ec_block EC chains.
  verify_colocated_blocks(
    cr_chains, ec_chains,
    cr_matrix_nodes=cr_matrix_nodes, cr_replicas=cr_replicas,
    ec_matrix_nodes=ec_matrix_nodes, ec_group_size=ec_group_size,
    num_targets_per_disk=num_targets_per_disk, host_stripe=host_stripe,
    num_nodes_per_host=num_nodes_per_host,
    expected_blocks=(90, 180))


def _chain_signature(chains: List[Chain]):
  """Map chain_id -> sorted (node_id, disk_index) target set, for stability comparison."""
  return {c.chain_id: sorted((t.node_id, t.disk_index) for t in c.target_list) for c in chains}


@pytest.mark.parametrize('chain_table_type, group_size, matrix_nodes, num_nodes_per_host, host_stripe', [
  ("CR", 2, 5, 2, 5),
  ("EC", 10, 10, 2, 10),
])
def test_expansion_is_append_only(chain_table_type: str, group_size: int,
                                  matrix_nodes: int, num_nodes_per_host: int, host_stripe: int):
  """Growing the cluster must append chains, never reassign existing ones.

  A cluster expanded N -> 2N must produce, for the first N nodes, byte-identical chains
  (same chain_id -> same (node_id, disk_index) targets) as a fresh N-node cluster. This is
  the property host_stripe striping of node_id_list is meant to guarantee.
  """
  num_disks_per_node = 10
  num_targets_per_disk = 6

  model = DataPlacementModel(
    chain_table_type=chain_table_type,
    num_nodes=matrix_nodes,
    num_targets_per_disk=num_targets_per_disk,
    group_size=group_size,
    qlinearize=True,
    relax_lb=1,
    relax_ub=1,
  )
  instance = model.run(solver="appsi_highs", max_timelimit=15, auto_relax=True, output_root="tests/output")
  incidence_matrix = model.get_incidence_matrix(instance)

  def gen(num_nodes: int):
    return generate_chains(
      chain_table_type=chain_table_type,
      node_id_list=list(range(10001, 10001 + num_nodes)),
      num_nodes_per_host=num_nodes_per_host,
      num_disks_per_node=num_disks_per_node,
      num_targets_per_disk=num_targets_per_disk,
      target_id_prefix=10,
      chain_id_prefix=10,
      host_stripe=host_stripe,
      incidence_matrix=incidence_matrix)

  nodes_per_stripe = host_stripe * num_nodes_per_host
  small = _chain_signature(gen(2 * nodes_per_stripe))
  large = _chain_signature(gen(4 * nodes_per_stripe))

  assert set(small).issubset(set(large)), "expansion dropped or renumbered existing chains"
  for cid, targets in small.items():
    assert large[cid] == targets, \
      f"chain {cid} was reassigned on expansion: {targets} -> {large[cid]}"
