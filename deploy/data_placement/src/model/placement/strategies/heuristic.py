"""Shared adapter for incidence-producing heuristic backends."""

from loguru import logger

from src.model.placement.exceptions import InfeasibleModel, SolverTimeout
from src.model.placement.incidence import from_row_sets


def traffic_score(dist):
  """Rank pair-count histograms by peak, spread, then population variance."""
  count = sum(dist.values())
  total = sum(x * n for x, n in dist.items())
  squares = sum(x * x * n for x, n in dist.items())
  # Cyclic histograms count shifts, while C++ counts pairs. Normalize both.
  variance = (count * squares - total * total) / (count * count)
  peak = max(dist)
  return peak, peak - min(dist), variance


def search_incidence(model, search_fn, name, timelimit):
  """Run a backend without building a Pyomo instance or mutating the model."""
  v, b, r, k = model.v, model.b, model.r, model.k
  logger.info(
    f"{name} search (asymmetric BIBD): v={v}, b={b}, r={r}, k={k}, "
    f"budget={timelimit}s")
  try:
    row_sets, lam_range, dist = search_fn(
      v, b, r, k, time_budget=timelimit, seed=model.random_seed)
  except ValueError as ex:
    raise InfeasibleModel(f"{name} search: {ex}") from ex
  if row_sets is None:
    raise SolverTimeout(
      f"{name} search produced no solution within {timelimit}s")
  logger.info(
    f"{name} search done: lambda_range={lam_range}, dist={dist}")

  return from_row_sets(row_sets)


def solve_via_search(model, search_fn, name, timelimit, verbose):
  """Run a backend with the common row-set contract and validate its incidence."""
  incidence = search_incidence(model, search_fn, name, timelimit)
  instance = model.validate_incidence(incidence, name, verbose=verbose)
  model.last_solution_optimal = False
  return instance


def fit_relax_window_to(model, instance, name):
  """Widen the model's traffic window enough to admit a heuristic result."""
  peer_traffic = model.get_peer_traffic(instance).values()
  lam = model.max_recovery_traffic_on_peer
  needed_ub = max(0, max(peer_traffic) - lam)
  needed_lb = max(0, lam - min(peer_traffic))
  if needed_ub > model.relax_ub or needed_lb > model.relax_lb:
    new_lb = max(model.relax_lb, needed_lb)
    new_ub = max(model.relax_ub, needed_ub)
    logger.info(
      f"{name} widened relax window to fit solution: "
      f"(lb={model.relax_lb}, ub={model.relax_ub}) -> "
      f"(lb={new_lb}, ub={new_ub})")
    model.relax_lb = new_lb
    model.relax_ub = new_ub
