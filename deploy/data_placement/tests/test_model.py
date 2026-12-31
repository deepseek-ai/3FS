import importlib.util

import pytest

from src.model.data_placement import DataPlacementModel


placement_params = [
  # simple cases for replication group
  {
    "chain_table_type": "CR",
    "num_nodes": 4,
    "num_targets_per_disk": 3,
    "group_size": 3,
  },
  {
    "chain_table_type": "CR",
    "num_nodes": 5,
    "num_targets_per_disk": 6,
    "group_size": 2,
  },
  {
    "chain_table_type": "CR",
    "num_nodes": 5,
    "num_targets_per_disk": 6,
    "group_size": 3,
  },
  # not all targets used: num_nodes * num_targets_per_disk % group_size != 0
  {
    "chain_table_type": "EC",
    "num_nodes": 7,
    "num_targets_per_disk": 5,
    "group_size": 4,
  },
  # always evenly distributed: num_targets_per_disk * (group_size-1) % (num_nodes-1) == 0
  {
    "chain_table_type": "EC",
    "num_nodes": 8,
    "num_targets_per_disk": 6,
    "group_size": 5,
  },
  # all targets used & evenly distributed
  {
    "chain_table_type": "EC",
    "num_nodes": 10,
    "num_targets_per_disk": 9,
    "group_size": 5,
  },
]
qlinearize = [False, True]
relax_lb = [1, 2]

@pytest.mark.parametrize('qlinearize', qlinearize)
def test_peer_traffic_bounds_share_expression(qlinearize):
  model = DataPlacementModel("CR", 4, 2, num_targets_per_disk=1, qlinearize=qlinearize)
  instance = model.build_model(feasibility_model=True)
  upper = instance.peer_recovery_traffic_upper_bound_eqn[1, 2]
  lower = instance.peer_recovery_traffic_lower_bound_eqn[1, 2]
  assert upper.body is lower.body

  model._seed_from_incidence(instance, {(1, 1): True, (2, 1): True, (3, 2): True, (4, 2): True})
  assert upper() == lower() == 1
  model._seed_from_incidence(instance, {(1, 1): True, (3, 1): True, (2, 2): True, (4, 2): True})
  assert upper() == lower() == 0

@pytest.mark.parametrize('qlinearize', qlinearize[1:])
@pytest.mark.parametrize('relax_lb', relax_lb)
@pytest.mark.parametrize('placement_params', placement_params)
@pytest.mark.skipif(importlib.util.find_spec("highspy") is None, reason="cannot find solver")
def test_solve_placement_model_with_highs(placement_params, qlinearize, relax_lb):
  DataPlacementModel(
    **placement_params,
    qlinearize=qlinearize,
    relax_lb=relax_lb,
    relax_ub=1,
  ).run(solver="appsi_highs", output_root="tests/output")

@pytest.mark.parametrize('chain_table_type, num_nodes, group_size', [("CR", 25, 3), ("EC", 25, 20)])
@pytest.mark.skipif(importlib.util.find_spec("highspy") is None, reason="cannot find solver")
def test_solve_placement_model_v25(chain_table_type, num_nodes, group_size):
  model = DataPlacementModel(
    chain_table_type=chain_table_type,
    num_nodes=num_nodes,
    group_size=group_size,
    qlinearize=True,
    relax_lb=1,
    relax_ub=1,
  )
  model.run(solver="appsi_highs", max_timelimit=30, auto_relax=True, output_root="tests/output")

# expected_gap is the minimal achievable max-min peer-traffic range: 0 when peer traffic can be
# perfectly even (v10/k3 -> all pairs at 2), else 1 when the average is fractional and forces a
# split (v11/k3 -> avg 2.4, so pairs must straddle 2 and 3).
@pytest.mark.parametrize('num_nodes, group_size, expected_gap', [(10, 3, 0), (11, 3, 1)])
@pytest.mark.skipif(importlib.util.find_spec("highspy") is None, reason="cannot find solver")
def test_minimize_peer_traffic_gap(num_nodes, group_size, expected_gap):
  model = DataPlacementModel(
    chain_table_type="CR",
    num_nodes=num_nodes,
    group_size=group_size,
    qlinearize=True,
    minimize_peer_traffic_gap=True,
    relax_lb=1,
    relax_ub=0,
  )
  instance = model.run(solver="appsi_highs", max_timelimit=30, auto_relax=True, output_root="tests/output")
  stats = model.peer_traffic_stats(instance)
  assert round(stats["max"] - stats["min"]) == expected_gap, f"{stats=}, {expected_gap=}"
