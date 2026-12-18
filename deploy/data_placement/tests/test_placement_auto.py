import pickle
from threading import Barrier

import pytest

from src.model import asymmetric_bibd_tabu_cpp as v1
from src.model import asymmetric_bibd_tabu_v2_cpp as v2
from src.model.data_placement import DataPlacementModel
from src.model.placement.exceptions import InfeasibleModel, InvalidSolution, SolverTimeout
from src.model.placement.incidence import from_row_sets
from src.model.placement.strategies import tabu, tabu_sw
from src.model.placement.strategies.heuristic import traffic_score


# Four disks, six two-disk groups, and three targets per disk.
BALANCED = [{0, 1, 2}, {0, 3, 4}, {1, 3, 5}, {2, 4, 5}]
SKEWED = [{0, 1, 2}, {0, 1, 2}, {3, 4, 5}, {3, 4, 5}]


def test_traffic_score_prefers_peak_then_spread_then_variance():
  assert traffic_score({0: 1, 3: 3}) < traffic_score({2: 7, 4: 1})
  assert traffic_score({1: 1, 3: 1}) < traffic_score({0: 1, 2: 7, 3: 2})
  assert traffic_score({0: 1, 1: 4, 2: 1}) < traffic_score({0: 2, 1: 2, 2: 2})
  assert traffic_score({1: 2, 2: 2}) == traffic_score({1: 1, 2: 1}) == (2, 1, 0.25)


def test_switch_violations_take_priority_over_traffic_score():
  feasible = tabu_sw._Candidate([], [], 3, 0, {0: 1, 3: 3})
  higher_peak = tabu_sw._Candidate([], [], 2, 0, {2: 7, 4: 1})
  infeasible = tabu_sw._Candidate([], [], 1, 1, {2: 3, 3: 1})
  assert feasible.score < higher_peak.score < infeasible.score


@pytest.mark.parametrize("kind, r, threads", [("EC", None, 4), ("CR", 3, 1)])
def test_auto_selects_tabu_for_derived_symmetric_ec_or_one_thread(monkeypatch, kind, r, threads):
  model = DataPlacementModel(kind, 7, 3, num_targets_per_disk=r)
  assert model.r == model.k
  monkeypatch.setattr(tabu, "solve", lambda m, t, verbose: (m, t, verbose))
  assert model.solve("auto", threads=threads, timelimit=7) == (model, 7, False)


def test_symmetric_ec_stops_at_floor_ceil_balance(monkeypatch):
  model = DataPlacementModel("EC", 5, 2, num_targets_per_disk=2, qlinearize=True)
  monkeypatch.setattr(v1, "tabu_search", lambda *a, **kw: pytest.fail("already balanced"))
  instance = model.solve("auto", threads=2)
  assert set(model.get_peer_traffic(instance).values()) == {0, 1}
  assert sum(x.value for x in instance.disk_in_same_group.values()) == 5


@pytest.mark.parametrize("kind", ["CR", "EC"])
def test_auto_searches_in_parallel_and_saves_only_winner(monkeypatch, tmp_path, kind):
  ready = Barrier(2, timeout=5)
  model = DataPlacementModel(kind, 4, 2, num_targets_per_disk=3, random_seed=13)

  def backend(rows):
    def search(v, b, r, k, time_budget, seed):
      assert (v, b, r, k, time_budget, seed) == (4, 6, 3, 2, 7, 13)
      ready.wait()
      # Ranking must use the actual placement even if reported stats tie.
      return rows, 0, {1: 6}
    return search

  monkeypatch.setattr(v1, "tabu_search", backend(SKEWED))
  monkeypatch.setattr(v2, "tabu_search", backend(BALANCED))
  instance = model.run("auto", threads=2, init_timelimit=7, max_timelimit=10,
                       auto_relax=True, parallel_windows=2, output_root=tmp_path)
  assert model.get_incidence_matrix(instance) == from_row_sets(BALANCED)
  assert (model.relax_lb, model.relax_ub) == (1, 0)
  assert not model.last_solution_optimal
  saved, = tmp_path.glob("*/incidence_matrix.pickle")
  assert pickle.loads(saved.read_bytes()) == from_row_sets(BALANCED)


@pytest.mark.parametrize("other", [None, [set()] * 4, list(reversed(BALANCED))])
def test_auto_keeps_tabu_on_timeout_invalid_result_or_tie(monkeypatch, other):
  monkeypatch.setattr(v1, "tabu_search", lambda *a, **kw: (BALANCED, 0, {1: 6}))
  monkeypatch.setattr(v2, "tabu_search", lambda *a, **kw: (other, 0, {}))
  model = DataPlacementModel("CR", 4, 2, num_targets_per_disk=3)
  instance = model.solve("auto", threads=2)
  assert model.get_incidence_matrix(instance) == from_row_sets(BALANCED)


def test_auto_restores_window_when_first_choice_fails_validation(monkeypatch):
  monkeypatch.setattr(v1, "tabu_search", lambda *a, **kw: (BALANCED, 0, {1: 6}))
  monkeypatch.setattr(v2, "tabu_search", lambda *a, **kw: (SKEWED, 3, {0: 4, 3: 2}))
  model = DataPlacementModel("CR", 4, 2, num_targets_per_disk=3, minimize_peer_traffic_gap=True)
  validate = model.validate_incidence

  def reject_first(incidence, name, verbose):
    if name == "tabu":
      model.relax_lb = 10
      raise InvalidSolution
    return validate(incidence, name, verbose)

  monkeypatch.setattr(model, "validate_incidence", reject_first)
  instance = model.solve("auto", threads=2)
  assert model.get_incidence_matrix(instance) == from_row_sets(SKEWED)
  assert (model.relax_lb, model.relax_ub) == (1, 2)


def test_auto_reports_failed_searches(monkeypatch, tmp_path):
  for backend in (v1, v2):
    monkeypatch.setattr(backend, "tabu_search", lambda *a, **kw: (None, 999, None))
  with pytest.raises(SolverTimeout):
    DataPlacementModel("CR", 4, 2, num_targets_per_disk=3).run(
      "auto", threads=2, auto_relax=True, output_root=tmp_path)
  with pytest.raises(InfeasibleModel):
    DataPlacementModel("EC", 7, 4, num_targets_per_disk=5).run(
      "auto", threads=2, auto_relax=True, output_root=tmp_path)
  assert not list(tmp_path.iterdir())
