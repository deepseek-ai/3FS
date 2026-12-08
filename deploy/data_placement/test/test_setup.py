from collections import Counter
import glob
import os.path
import pickle
import pytest
import sys

from src.model.data_placement import DataPlacementModel, main
from src.setup.gen_chain_table import generate_chains


@pytest.mark.parametrize("num_nodes,target_option,targets", [(1, "-r", 3), (3, "-min_r", 2)])
def test_single_replica_cr_placement(tmp_path, monkeypatch, num_nodes, target_option, targets):
  monkeypatch.setattr(sys, "argv", ["data_placement.py", "-type", "CR", "-k", "1", "-v", str(num_nodes),
                                    target_option, str(targets), "-o", str(tmp_path)])
  main()
  matrix_path, = tmp_path.glob("DataPlacementModel-*/incidence_matrix.pickle")
  with matrix_path.open("rb") as fin:
    matrix = pickle.load(fin)
  chains = generate_chains("CR", 1, num_nodes, 2, targets, 1, 9, matrix)
  assert len(chains) == num_nodes * 2 * targets
  assert all(len(chain.target_list) == 1 for chain in chains)
  assert [chain.target_list[0].node_id for chain in chains] == list(range(1, num_nodes + 1)) * (2 * targets)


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
  instance = model.run(pyomo_solver="appsi_highs", max_timelimit=15, auto_relax=True)

  generate_chains(
    chain_table_type="CR",
    node_id_begin=1,
    node_id_end=num_nodes,
    num_disks_per_node=num_disks_per_node,
    num_targets_per_disk=num_targets_per_disk,
    target_id_prefix=1,
    chain_id_prefix=9,
    incidence_matrix=model.get_incidence_matrix(instance))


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
  instance = model.run(pyomo_solver="appsi_highs", max_timelimit=15, auto_relax=True)

  generate_chains(
    chain_table_type="EC",
    node_id_begin=1,
    node_id_end=num_nodes,
    num_disks_per_node=num_disks_per_node,
    num_targets_per_disk=num_targets_per_disk,
    target_id_prefix=1,
    chain_id_prefix=9,
    incidence_matrix=model.get_incidence_matrix(instance))
