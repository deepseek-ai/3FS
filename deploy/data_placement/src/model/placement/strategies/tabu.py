"""Tabu strategy orchestration and cyclic-candidate selection."""

from collections import Counter
from concurrent.futures import ThreadPoolExecutor

from loguru import logger

from src.model.placement.exceptions import (
  InfeasibleModel,
  InvalidSolution,
  SolverError,
  SolverTimeout,
)
from src.model.placement.incidence import peer_traffic, validate_shape
from src.model.placement.strategies import cyclic
from src.model.placement.strategies.heuristic import (
  fit_relax_window_to,
  search_incidence,
  solve_via_search,
  traffic_score,
)


def solve_auto(model, threads, timelimit, verbose):
  """Choose a flat strategy after any omitted placement parameters are derived."""
  if not model.all_targets_used:
    raise InfeasibleModel(
      f"auto requires v*r={model.num_targets_total} == b*k={model.num_targets_used}. "
      "Use -solver cbc for layouts with unused targets.")
  if threads < 2 or (model.chain_table_type == "EC" and model.r == model.k):
    logger.info("auto selected tabu")
    return solve(model, timelimit, verbose)

  from src.model import asymmetric_bibd_tabu_cpp, asymmetric_bibd_tabu_v2_cpp

  searches = {
    "tabu": asymmetric_bibd_tabu_cpp.tabu_search,
    "tabuV2": asymmetric_bibd_tabu_v2_cpp.tabu_search,
  }
  # Only the two single-threaded C++ processes run concurrently. Keep Pyomo
  # validation and all updates to the model on the calling thread.
  candidates = []
  failures = []
  with ThreadPoolExecutor(max_workers=2) as pool:
    jobs = {
      name: pool.submit(search_incidence, model, search, name, timelimit)
      for name, search in searches.items()
    }
    for name, job in jobs.items():
      try:
        incidence = job.result()
        validate_shape(incidence, model.v, model.b, model.r, model.k)
      except (InfeasibleModel, SolverTimeout, SolverError, InvalidSolution, AssertionError,
              OSError, RuntimeError) as ex:
        logger.warning(f"auto skipped {name}: {ex}")
        failures.append(ex)
        continue
      score = traffic_score(Counter(peer_traffic(incidence, model.v).values()))
      logger.info(f"auto {name} (peak, spread, variance)={score}")
      candidates.append((score, name, incidence))

  # Stable ties prefer tabu regardless of completion order.
  initial_window = model.relax_lb, model.relax_ub
  for _, name, incidence in sorted(candidates, key=lambda candidate: candidate[0]):
    try:
      instance = model.validate_incidence(incidence, name, verbose=verbose)
    except InvalidSolution as ex:
      model.relax_lb, model.relax_ub = initial_window
      logger.warning(f"auto skipped {name}: validation failed")
      failures.append(ex)
      continue
    model.last_solution_optimal = False
    logger.success(f"auto selected {name}")
    return instance

  if all(isinstance(ex, SolverTimeout) for ex in failures):
    raise SolverTimeout("both tabu searches timed out")
  raise SolverError(f"no usable tabu candidate: {failures}")


def _use_cyclic(model, initial_window):
  model.relax_lb, model.relax_ub = initial_window
  fit_relax_window_to(model, model._cyclic_instance, "cyclic")
  model.check_solution(model._cyclic_instance)
  model.last_solution_optimal = False
  return model._cyclic_instance


def solve(model, timelimit, verbose):
  if not hasattr(model, "_cyclic_instance"):
    model._cyclic_instance = cyclic.try_difference_set(model)

  initial_window = model.relax_lb, model.relax_ub
  if model._cyclic_instance is not None:
    values = model.get_peer_traffic(model._cyclic_instance).values()
    cyclic_score = traffic_score(Counter(values))
    logger.info(f"cyclic candidate (peak, spread, variance)={cyclic_score}")
    # With fixed total traffic, floor/ceil counts attain all three minima.
    if cyclic_score[1] <= 1:
      return _use_cyclic(model, initial_window)

  from src.model.asymmetric_bibd_tabu_cpp import tabu_search
  try:
    tabu_instance = solve_via_search(
      model, tabu_search, "tabu", timelimit, verbose)
  except (InfeasibleModel, SolverTimeout, InvalidSolution) as ex:
    if model._cyclic_instance is None:
      raise
    logger.info(f"tabu search failed ({ex}); falling back to cyclic candidate")
    return _use_cyclic(model, initial_window)

  if model._cyclic_instance is None:
    return tabu_instance

  tabu_values = model.get_peer_traffic(tabu_instance).values()
  tabu_score = traffic_score(Counter(tabu_values))
  logger.info(f"tabu candidate (peak, spread, variance)={tabu_score}")
  if cyclic_score < tabu_score:
    logger.success(f"cyclic beats tabu ({cyclic_score} < {tabu_score})")
    return _use_cyclic(model, initial_window)
  return tabu_instance


def solve_v2(model, timelimit, verbose):
  from src.model.asymmetric_bibd_tabu_v2_cpp import tabu_search

  return solve_via_search(model, tabu_search, "tabuV2", timelimit, verbose)
