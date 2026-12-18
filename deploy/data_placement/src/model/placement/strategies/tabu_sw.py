"""Switch-aware placement with a hard per-group, per-switch EC tolerance."""

import os
import pickle
import time
from collections import Counter
from typing import NamedTuple

import pandas as pd
import plotly.express as px
from loguru import logger

from src.model import asymmetric_bibd_tabu_sw_unbalanced_cpp as backend
from src.model.cyclic_ads_tabu_sw import tabu_search_multistart, violations_of
from src.model.placement.exceptions import InfeasibleModel, SolverTimeout
from src.model.placement.incidence import from_row_sets, peer_traffic, traffic_stats
from src.model.placement.strategies.heuristic import traffic_score


class _Candidate(NamedTuple):
  row_sets: list[set[int]]
  switches: list[int]
  lam_range: int
  violations: int
  dist: dict[int, int]

  @property
  def score(self):
    return self.violations, traffic_score(self.dist)


def _warmup_budget(model, v_list, T, time_budget):
  """Only symmetric designs with a feasible sliding window can benefit."""
  v, k = model.v, model.k
  w = max(v_list)
  if v != model.b or model.r != k or w >= v or k * w > v * T:
    return 0.0
  budget = min(time_budget / 3.0, 30.0)
  return budget if time_budget - budget >= 5.0 else 0.0


def _cyclic_warmup(model, v_list, T, budget):
  v, k, w = model.v, model.k, max(v_list)
  logger.info(f"cyclic-ADS SW warmup: budget={budget:.1f}s (w=max(v_list)={w}, T={T})")
  kwargs = {} if model.random_seed is None else {"base_seed": model.random_seed}
  result = tabu_search_multistart(
    v, k, time_budget=budget, max_switch_size=w, ec_tolerance=T, **kwargs)
  D = result["D"]
  if D is None:
    logger.info("cyclic-ADS warmup produced no solution")
    return None

  # Recompute violations on the actual switch partition. Smaller switches
  # can have fewer violations than the fixed-width cyclic windows.
  rows = [{(i + d) % v for d in D} for i in range(v)]
  switches = [s for s, size in enumerate(v_list) for _ in range(size)]
  counts = Counter((group, s) for row, s in zip(rows, switches) for group in row)
  violations = violations_of(counts.values(), T)
  logger.info(f"cyclic-ADS warmup: viol={violations}, "
              f"lam_range={result['range']}, dist={result['dist']}")
  return _Candidate(rows, switches, result["range"], violations, result["dist"])


def _search(model, v_list, T, time_budget):
  v, b, r, k = model.v, model.b, model.r, model.k
  warmup = None
  tabu_time = time_budget
  budget = _warmup_budget(model, v_list, T, time_budget)
  if budget > 0:
    start = time.monotonic()
    warmup = _cyclic_warmup(model, v_list, T, budget)
    # Return any unused warmup time to the C++ search.
    elapsed = time.monotonic() - start
    logger.info(f"cyclic-ADS warmup elapsed={elapsed:.1f}s")
    tabu_time = max(0.0, time_budget - elapsed)
  logger.info(f"switch tabu (C++, tabuSW): v_list={v_list}, v={v}, b={b}, r={r}, k={k}, "
              f"S={len(v_list)}, T={T}, budget={tabu_time:.1f}s, seed={model.random_seed}")
  try:
    result = backend.tabu_search_sw_unbalanced(
      v_list, b, r, k, T, time_budget=tabu_time, seed=model.random_seed)
  except ValueError as ex:
    raise InfeasibleModel(f"switch tabu infeasible: {ex}") from ex

  chosen = _Candidate(*result) if result[0] is not None else None
  if warmup is not None and (chosen is None or warmup.score < chosen.score):
    chosen = warmup
  if chosen is None:
    raise SolverTimeout(f"switch tabu produced no solution within {tabu_time}s")
  if chosen.violations > 0:
    raise InfeasibleModel(
      f"switch tabu returned an infeasible assignment: "
      f"{chosen.violations} EC-tolerance violations remain after {time_budget}s "
      f"(v_list={v_list}, b={b}, r={r}, k={k}, T={T}). "
      f"Increase --EC-tolerance, adjust --switch-sizes, or --max_timelimit.")
  label = "cyclic-ADS warmup" if chosen is warmup else "C++ tabu"
  logger.success(f"selected {label}: violations={chosen.violations}, "
                 f"lambda_range={chosen.lam_range}, dist={chosen.dist}")
  return chosen


def run(model, v_list, ec_tolerance, timelimit, output_root):
  """Solve once and save a validated placement in contiguous switch order."""
  time_budget = float(timelimit)
  result = _search(model, v_list, ec_tolerance, time_budget)

  # Stable sorting preserves disk order within each switch. All artifacts
  # use the new numbering, with the original disk IDs recorded in metadata.
  order = sorted(range(model.v), key=result.switches.__getitem__)
  incidence = from_row_sets([result.row_sets[i] for i in order])
  assignment = backend.build_switch_assignment([result.switches[i] for i in order])
  model.validate_incidence(incidence, "tabuSW")
  model.check_switch_solution(incidence, assignment, v_list, ec_tolerance)

  ranges = {}
  start = 1
  for switch, size in enumerate(v_list):
    ranges[switch] = (start, start + size - 1)
    start += size

  traffic = peer_traffic(incidence, model.v)
  stats = traffic_stats(traffic)
  metadata = {
    "chain_table_type": model.chain_table_type,
    "v": model.v, "b": model.b, "r": model.r, "k": model.k,
    "v_list": list(v_list),
    "num_switches": len(v_list),
    "ec_tolerance": ec_tolerance,
    "violations": result.violations,
    "lam_range": result.lam_range,
    "lam_dist": result.dist,
    "min_peer_traffic": stats["min"],
    "avg_peer_traffic": stats["avg"],
    "max_peer_traffic": stats["max"],
    "seed": model.random_seed,
    "time_budget": time_budget,
    "switch_assignment": assignment,
    "new_to_old_disk": {new: old + 1 for new, old in enumerate(order, 1)},
    "switch_ranges": ranges,
  }
  _save_solution(output_root, incidence, traffic, metadata)


def _save_solution(output_root, incidence, traffic, metadata):
  vlist_str = "_".join(map(str, metadata["v_list"]))
  subdir = ("DataPlacementSwitchModel-{chain_table_type}-v_{v}-b_{b}-r_{r}-k_{k}"
            "-S_{num_switches}-vlist_{vlist_str}-T_{ec_tolerance}").format(
              vlist_str=vlist_str, **metadata)
  output_path = os.path.join(output_root, subdir)
  os.makedirs(output_path, exist_ok=True)
  for name, data in (("incidence_matrix", incidence), ("peer_traffic_map", traffic),
                     ("switch_metadata", metadata)):
    with open(os.path.join(output_path, f"{name}.pickle"), "wb") as fout:
      pickle.dump(data, fout)
  _plot(incidence, metadata, output_path)
  logger.success(f"saved switch placement to: {output_path}")


def _plot(incidence, metadata, output_path):
  v, b = metadata["v"], metadata["b"]
  disks_x, groups_y = zip(*incidence)
  incidence_df = pd.DataFrame({"disk": disks_x, "group": groups_y})
  title = ("SwitchModel {chain_table_type}, v={v}, b={b}, r={r}, k={k}, "
           "v_list={v_list}, T={ec_tolerance}, violations={violations}, "
           "min/avg/max peer traffic: {min_peer_traffic:.1f}/{avg_peer_traffic:.1f}/"
           "{max_peer_traffic:.1f}").format(**metadata)
  fig = px.scatter(incidence_df, x="disk", y="group", title=title)
  palette = px.colors.qualitative.Plotly
  for s, (lo, hi) in metadata["switch_ranges"].items():
    colour = palette[s % len(palette)]
    fig.add_shape(
      type="rect",
      x0=lo - 0.5, x1=hi + 0.5,
      y0=0.5, y1=b + 0.5,
      line=dict(color=colour, width=2),
      fillcolor=colour, opacity=0.12,
      layer="below")
    fig.add_annotation(
      x=(lo + hi) / 2.0, y=b + 0.9,
      text=f"SW {s}", showarrow=False,
      font=dict(color=colour, size=12),
      yanchor="bottom")
  fig.update_layout(
    xaxis_title="Nodes (reordered by switch)",
    yaxis_title="Groups",
    xaxis=dict(tickmode="array", tickvals=list(range(1, v + 1))),
    yaxis=dict(tickmode="array", tickvals=list(range(1, b + 1))),
  )
  fig.write_html(os.path.join(output_path, "data_placement.html"), include_plotlyjs=True)
