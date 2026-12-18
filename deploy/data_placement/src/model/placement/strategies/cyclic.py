"""Cyclic difference-set construction used by the tabu portfolio."""

import time
from itertools import combinations
from math import comb

from loguru import logger


def try_difference_set(model):
  """Return a populated symmetric cyclic candidate, or None when inapplicable."""
  if model.chain_table_type != "EC":
    return None
  if model.num_nodes != model.num_groups \
      or model.num_targets_per_disk != model.group_size:
    logger.info(
      "cyclic diff set skipped: design is not symmetric "
      f"(v={model.num_nodes}, b={model.num_groups}, "
      f"r={model.num_targets_per_disk}, k={model.group_size})")
    return None

  v, k = model.num_nodes, model.group_size
  if k <= 0 or k >= v:
    return None

  known_cyclic_sets = {}
  if (v, k) in known_cyclic_sets:
    logger.info(f"cyclic difference set: v={v}, k={k}, using known ADS")
    return build_circulant_instance(model, v, known_cyclic_sets[(v, k)])

  num_combinations = comb(v - 1, k)
  exhaustive = num_combinations <= 5_000_000
  time_budget = 30.0
  logger.info(
    f"cyclic difference set search: v={v}, k={k}, "
    f"C({v - 1},{k})={num_combinations}, exhaustive={exhaustive}")

  best_range = 999
  best_set = None
  best_dist = None
  started = time.monotonic()
  positions = list(range(1, v))

  if exhaustive:
    for candidate in combinations(positions, k):
      candidate_range, dist = _lambda_distribution(v, k, candidate)
      if candidate_range < best_range:
        best_range = candidate_range
        best_set = set(candidate)
        best_dist = dist
        logger.debug(f"  range={candidate_range}, dist={best_dist}")
        if candidate_range <= 1:
          break
  else:
    from src.model.cyclic_ads_tabu_sw import tabu_search_multistart

    result = tabu_search_multistart(v, k, time_budget=time_budget)
    best_set = result["D"]
    best_range = result["range"]
    best_dist = result["dist"]

  elapsed = time.monotonic() - started
  if best_set is None:
    logger.warning(f"cyclic search found no feasible D after {elapsed:.1f}s")
    return None
  logger.info(
    f"cyclic search done: v={v}, k={k}, lambda range={best_range}, "
    f"dist={best_dist}, elapsed={elapsed:.1f}s")
  return build_circulant_instance(model, v, best_set)


def _lambda_distribution(v, k, candidate):
  in_set = [False] * v
  for value in candidate:
    in_set[value] = True
  frequencies = [0] * (k + 2)
  for distance in range(1, v):
    count = sum(1 for value in candidate if in_set[(value + distance) % v])
    frequencies[count] += 1
  low = next(i for i, count in enumerate(frequencies) if count)
  high = next(i for i in range(k + 1, -1, -1) if frequencies[i])
  return high - low, {
    i: count for i, count in enumerate(frequencies) if count
  }


def build_circulant_instance(model, v, difference_set):
  incidence = {
    (row + 1, (row + offset) % v + 1): True
    for row in range(v)
    for offset in difference_set
  }
  instance = model.build_model(feasibility_model=True)
  model._seed_from_incidence(instance, incidence)
  return instance
