import importlib

import pytest

from src.model.data_placement import DataPlacementModel
from src.model.placement.exceptions import InfeasibleModel, SolverTimeout
from src.model.placement.incidence import (
  from_row_sets,
  load_txt,
  peer_traffic,
  traffic_stats,
  validate_shape,
)


def test_incidence_helpers_preserve_public_schema():
  row_sets = [
    {0, 1, 2},
    {0, 1, 3},
    {0, 2, 3},
    {1, 2, 3},
  ]
  incidence = from_row_sets(row_sets)

  validate_shape(incidence, v=4, b=4, r=3, k=3)
  assert incidence[(1, 1)] is True
  assert (1, 4) not in incidence

  traffic = peer_traffic(incidence, num_nodes=4)
  assert len(traffic) == 12
  assert set(traffic.values()) == {2}
  assert traffic_stats(traffic) == {
    "min": 2,
    "avg": 2.0,
    "max": 2,
    "total": 24,
  }


def test_incidence_helpers_validate_shape_and_parse_text():
  incidence = load_txt(["110\n", "011\n", "101\n"])
  validate_shape(incidence, v=3, b=3, r=2, k=2)

  with pytest.raises(AssertionError, match="row-sum violations"):
    validate_shape({(1, 1): True}, v=2, b=2, r=1, k=1)


@pytest.mark.parametrize(
  "solver,module_name,function_name",
  [
    ("tabu", "tabu", "solve"),
    ("tabuV2", "tabu", "solve_v2"),
    ("blocksdesign", "block_design", "solve"),
  ],
)
def test_legacy_solve_dispatches_to_extracted_strategy(
    monkeypatch, solver, module_name, function_name):
  from src.model.placement import strategies

  module = importlib.import_module(
    f"src.model.placement.strategies.{module_name}")
  result = object()
  calls = []

  def fake_solve(model, timelimit, verbose):
    calls.append((model, timelimit, verbose))
    return result

  monkeypatch.setattr(module, function_name, fake_solve)
  model = DataPlacementModel("CR", 4, 3, num_groups=4,
                             num_targets_per_disk=3)

  assert model.solve(solver=solver, timelimit=17, verbose=True) is result
  assert calls == [(model, 17, True)]
  assert solver in strategies.HEURISTIC_SOLVERS


def test_common_heuristic_adapter_lifts_and_validates_row_sets():
  row_sets = [
    {0, 1, 2},
    {0, 1, 3},
    {0, 2, 3},
    {1, 2, 3},
  ]

  def search(v, b, r, k, time_budget, seed):
    assert (v, b, r, k, time_budget, seed) == (4, 4, 3, 3, 5, 7)
    return row_sets, 0, {2: 6}

  model = DataPlacementModel(
    "CR", 4, 3, num_groups=4, num_targets_per_disk=3, random_seed=7)
  instance = model._solve_via_search(search, "fake", 5, False)

  assert model.get_incidence_matrix(instance) == from_row_sets(row_sets)
  assert model.last_solution_optimal is False


def test_cyclic_construction_remains_available_through_legacy_method():
  model = DataPlacementModel(
    "EC", 4, 3, num_groups=4, num_targets_per_disk=3)

  instance = model._try_cyclic_difference_set()

  assert instance is not None
  assert len(model.get_incidence_matrix(instance)) == 12
  assert set(model.get_peer_traffic(instance).values()) == {2.0}


@pytest.mark.parametrize("error", [SolverTimeout, InfeasibleModel])
def test_sequential_relaxation_raises_last_failure(monkeypatch, tmp_path, error):
  model = DataPlacementModel("EC", 4, 2, num_targets_per_disk=3)

  def fail(*args):
    raise error(f"window {model.relax_lb}, {model.relax_ub}")

  monkeypatch.setattr(model, "solve", fail)
  with pytest.raises(error, match="window 1, 1"):
    model.run("appsi_highs", auto_relax=True, output_root=tmp_path)

  assert [(step["lb"], step["ub"]) for step in model.run_trace] == [(1, 0), (1, 1)]
  assert not list(tmp_path.iterdir())
