import pickle

import psutil
import pytest

from src.model.placement.cli import build_parser
from src.model.placement.strategies import HEURISTIC_SOLVERS, PYOMO_SOLVERS


BASE_ARGS = ["-type", "EC", "-v", "25", "-k", "10"]
SOLVER_FLAGS = ["-solver", "--solver", "-pyomo", "--pyomo_solver"]


@pytest.mark.parametrize("flag", SOLVER_FLAGS)
def test_solver_selection(flag):
  parser = build_parser()
  for name in (*PYOMO_SOLVERS, *HEURISTIC_SOLVERS):
    args = parser.parse_args([*BASE_ARGS, flag, name, "--solver_threads", "4"])
    assert args.solver == name
    assert args.solver_threads == 4
  with pytest.raises(SystemExit) as exc:
    parser.parse_args([*BASE_ARGS, flag, "unknown"])
  assert exc.value.code == 2


def test_solver_default_and_help():
  parser = build_parser()
  assert set(PYOMO_SOLVERS) == {"cbc", "appsi_highs", "scip"}
  assert parser.parse_args(BASE_ARGS).solver == "cbc"
  help_text = parser.format_help()
  assert "-solver NAME" in help_text and "--solver NAME" in help_text
  assert "-pyomo" not in help_text and "--pyomo_solver" not in help_text
  pyomo, heuristics = help_text.split("Pyomo solvers")[1].split("Heuristic solvers")
  for name in PYOMO_SOLVERS:
    assert name in pyomo
  for name in HEURISTIC_SOLVERS:
    assert name in heuristics and name not in pyomo


@pytest.mark.parametrize("physical_cores, expected", [(None, 1), (1, 1), (8, 4)])
def test_solver_threads_default(monkeypatch, physical_cores, expected):
  monkeypatch.setattr(psutil, "cpu_count", lambda logical: physical_cores)
  parser = build_parser()
  assert parser.parse_args(BASE_ARGS).solver_threads == expected
  assert parser.parse_args([*BASE_ARGS, "--solver_threads", "3"]).solver_threads == 3


@pytest.mark.parametrize("options, message", [
  (["-solver", "auto", "--EC-tolerance", "2"], "--EC-tolerance requires --switch-sizes"),
  (["-solver", "auto", "--switch-sizes", "10,15"], "--EC-tolerance is required"),
  (["-solver", "tabuSW"], "-solver tabuSW requires --switch-sizes"),
  (["--switch-sizes", "10,15"], "--switch-sizes requires -solver tabuSW"),
  (["-solver", "tabuSW", "--switch-sizes", "10,15"], "--EC-tolerance is required"),
  (["-solver", "tabuSW", "--switch-sizes", "10,10", "--EC-tolerance", "5"],
   "disagrees with sum(--switch-sizes)"),
  (["-solver", "tabuSW", "--switch-sizes", "10,15", "--EC-tolerance", "6", "-r", "3"],
   "Infeasible params for switch tabu"),
])
def test_invalid_switch_options(options, message, capsys, tmp_path):
  from src.model import data_placement

  with pytest.raises(SystemExit) as exc:
    data_placement.main([*BASE_ARGS, *options, "-o", str(tmp_path)])
  assert exc.value.code == 2
  assert message in capsys.readouterr().err


@pytest.mark.parametrize("solver", ["cbc", "tabuV2", "auto"])
def test_main_runs_model_with_normalized_options(solver, monkeypatch, tmp_path):
  from src.model import data_placement

  calls = []

  def run(model, **kwargs):
    assert model.break_disk_symmetry and model.break_group_symmetry
    calls.append((kwargs["solver"], kwargs["threads"], kwargs["parallel_windows"]))

  monkeypatch.setattr(data_placement.logger, "add", lambda *args, **kwargs: None)
  monkeypatch.setattr(data_placement.DataPlacementModel, "run", run)
  data_placement.main([*BASE_ARGS, "-solver", solver, "-sym", "-j", "12", "-par", "0",
                       "-o", str(tmp_path)])
  assert calls == [(solver, 12, 3)]


@pytest.mark.parametrize("solver", ["tabuSW", "auto"])
def test_main_runs_switch_search_and_saves_reordered_solution(solver, monkeypatch, tmp_path):
  from src.model import data_placement
  from src.model import asymmetric_bibd_tabu_sw_unbalanced_cpp as backend

  def search(v_list, b, r, k, T, time_budget, seed):
    assert (v_list, b, r, k, T, time_budget, seed) == ([1, 1, 2], 4, 3, 3, 2, 5, 23)
    rows = [set(range(4)) - {i} for i in range(4)]
    return rows, [2, 1, 2, 0], 0, 0, {2: 6}

  monkeypatch.setattr(data_placement.logger, "add", lambda *args, **kwargs: None)
  monkeypatch.setattr(backend, "tabu_search_sw_unbalanced", search)
  data_placement.main(["-type", "EC", "-v", "4", "-k", "3", "-pyomo", solver,
                       "--num-switches", "1,1,2", "--EC-tolerance", "2",
                       "-T", "5", "-seed", "23", "-o", str(tmp_path)])

  output = tmp_path / "DataPlacementSwitchModel-EC-v_4-b_4-r_3-k_3-S_3-vlist_1_1_2-T_2"
  metadata = pickle.loads((output / "switch_metadata.pickle").read_bytes())
  assert metadata["new_to_old_disk"] == {1: 4, 2: 2, 3: 1, 4: 3}
  assert metadata["switch_assignment"] == {1: 0, 2: 1, 3: 2, 4: 2}
  assert metadata["switch_ranges"] == {0: (1, 1), 1: (2, 2), 2: (3, 4)}
  incidence = pickle.loads((output / "incidence_matrix.pickle").read_bytes())
  assert (1, 4) not in incidence and (1, 1) in incidence
  traffic = pickle.loads((output / "peer_traffic_map.pickle").read_bytes())
  assert len(traffic) == 12 and set(traffic.values()) == {2}
  assert (output / "data_placement.html").is_file()
