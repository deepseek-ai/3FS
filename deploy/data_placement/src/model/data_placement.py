import math
import pickle
import subprocess
import time
import psutil
import os.path
import pandas as pd
import pyomo.environ as po
import plotly.express as px
from concurrent.futures import ProcessPoolExecutor, as_completed
from typing import Dict, Literal, Tuple
from loguru import logger
from pyomo.opt import SolverStatus, TerminationCondition, SolutionStatus

from src.model.placement.cli import parse_args
from src.model.placement.strategies import PYOMO_SOLVERS
from src.model.placement.exceptions import (
  InfeasibleModel,
  InvalidSolution,
  SolverError,
  SolverTimeout,
)


def _solve_window(model, solver, threads, timelimit, output_root, verbose, lb, ub):
  # Scout worker for the parallel-window portfolio. Runs in its own process, so the
  # relax window it writes onto `model` is process-local and cannot race the parent
  # or sibling workers. Each window gets its own output dir (path_name encodes lb/ub),
  # so the per-solve solver log never collides. On success it saves its own solution
  # into that dir, so the parent can adopt the tightest feasible window's artifacts
  # without re-solving (HiGHS plateaus at ~4 cores, so a full-core re-solve gains
  # nothing and just doubles the winner's solve time).
  model.relax_lb, model.relax_ub = lb, ub
  output_path = os.path.join(output_root, model.path_name)
  os.makedirs(output_path, exist_ok=True)
  try:
    instance = model.solve(solver, threads, timelimit, output_path, verbose)
    model.save_solution(instance, output_path)
    model.visualize_solution(instance, output_path)
    return (lb, ub, True)
  except (InfeasibleModel, SolverTimeout, SolverError, InvalidSolution):
    return (lb, ub, False)


class DataPlacementModel(object):

  def __init__(
      self,
      chain_table_type: Literal["EC", "CR"],
      num_nodes,
      group_size,
      num_groups=None,
      num_targets_per_disk=None,
      min_targets_per_disk=1,
      bibd_only=False,
      remove_lb=False,
      qlinearize=False,
      quadratic_obj=False,
      minimize_peer_traffic_gap=False,
      mip_heuristic_effort=None,
      random_seed=None,
      break_disk_symmetry=False,
      break_group_symmetry=False,
      relax_lb=1,
      relax_ub=0,
  ):
    if num_targets_per_disk is None:
      num_nodes, num_groups, num_targets_per_disk, group_size = DataPlacementModel.find_params(
        num_nodes,
        group_size,
        min_r=min_targets_per_disk,
        bibd_only=bibd_only,
        chain_table_type=chain_table_type)
    self.chain_table_type = chain_table_type
    self.num_nodes = num_nodes
    self.group_size = group_size
    self.num_targets_per_disk = num_targets_per_disk
    self.num_groups = num_groups or self.num_targets_total // self.group_size
    self.bibd_only = bibd_only
    # Three mutually exclusive ways to shape peer traffic; at most one may be set.
    assert sum([bool(bibd_only), bool(quadratic_obj), bool(minimize_peer_traffic_gap)]) <= 1, \
        f"at most one of bibd_only/quadratic_obj/minimize_peer_traffic_gap may be set " \
        f"({bibd_only=}, {quadratic_obj=}, {minimize_peer_traffic_gap=})"
    # Minimizing the peer-traffic gap keeps the LB constraint as a hard floor and squeezes the
    # spread within it; it does not force remove_lb (doing so dropped the floor and underperformed).
    self.remove_lb = remove_lb
    self.qlinearize = qlinearize
    self.quadratic_obj = quadratic_obj
    self.minimize_peer_traffic_gap = minimize_peer_traffic_gap
    self.mip_heuristic_effort = mip_heuristic_effort
    self.random_seed = random_seed
    self.break_disk_symmetry = break_disk_symmetry
    self.break_group_symmetry = break_group_symmetry
    self.relax_lb = relax_lb
    self.relax_ub = relax_ub
    self.last_solution_optimal = False

  def __repr__(self):
    v, b, r, k, λ = self.v, self.b, self.r, self.k, self.λ
    lb, ub = self.relax_lb, self.relax_ub
    return f"{self.__class__.__name__}-{self.chain_table_type}-{v=},{b=},{r=},{k=},{λ=},{lb=},{ub=}"

  __str__ = __repr__

  @property
  def path_name(self):
    return str(self).translate(str.maketrans(' ,:=', '---_'))

  @property
  def v(self):
    return self.num_nodes

  @property
  def b(self):
    return self.num_groups

  @property
  def r(self):
    return self.num_targets_per_disk

  @property
  def k(self):
    return self.group_size

  @property
  def λ(self):
    return self.max_recovery_traffic_on_peer

  @property
  def num_targets_used(self):
    return self.num_groups * self.group_size

  @property
  def num_targets_total(self):
    return self.num_nodes * self.num_targets_per_disk

  @property
  def all_targets_used(self):
    return self.num_targets_used == self.num_targets_total

  @property
  def balanced_peer_traffic(self):
    return self.all_targets_used and self.sum_recovery_traffic_per_failure % (self.num_nodes-1) == 0

  @property
  def recovery_traffic_factor(self):
    return (self.group_size - 1) if self.chain_table_type == "EC" else 1

  @property
  def recovery_traffic_fanout(self):
    return self.group_size - 1

  @property
  def sum_recovery_traffic_per_failure(self):
    return self.num_targets_per_disk * self.recovery_traffic_fanout

  @property
  def max_recovery_traffic_on_peer(self):
    return math.ceil(self.sum_recovery_traffic_per_failure / (self.num_nodes-1))

  @property
  def balanced_incomplete_block_design(self):
    return self.bibd_only and self.balanced_peer_traffic and self.relax_ub == 0

  @staticmethod
  def find_params(v, k, min_r=1, max_r=100, bibd_only=False, chain_table_type: Literal["EC", "CR"]="EC") -> Tuple[int,int,int,int]:
    traffic = (k - 1) if chain_table_type == "EC" else 1
    if bibd_only: min_r = max(min_r, k)
    for r in range(min_r, max_r):
      if v * r % k == 0 and r * traffic >= v - 1:
        b = v * r // k
        if not bibd_only or r * traffic % (v - 1) == 0:
          return v, b, r, k
    raise ValueError(f"cannot find valid params: {v=}, {k=}")

  @staticmethod
  def _relax_window(init_lb, init_ub, k, only_relax_ub=False):
    # Window schedule shared by the sequential loop and the parallel portfolio. k is the
    # 0-based attempt index: k=0 is the init window (nothing widened yet); each later step
    # alternates which side widens, reproducing (1,0)->(1,1)->(2,1)->(2,2)->... This is the
    # same arithmetic the sequential loop applied *after* a failure (lb=init+(loop+1)//2,
    # ub=init+(loop+2)//2 for the window tried on the next iteration).
    if only_relax_ub:
      # With remove_lb the lower-bound constraint is never emitted, so relax_lb is inert --
      # widening it just relabels an identical model, and a non-zero lb is misleading since
      # no LB exists. Pin lb to 0 and advance only ub, so each step is a distinct model.
      return 0, init_ub + k
    if k == 0:
      return init_lb, init_ub
    return init_lb + k // 2, init_ub + (k + 1) // 2

  def run(self, solver=None, threads=psutil.cpu_count(logical=False),
          parallel_windows=1, init_timelimit=120, max_timelimit=3600*2, auto_relax=False,
          output_root="output", verbose=False):
    # Auto compares placements directly. Parallel relaxation windows would
    # duplicate the same searches and multiply the requested thread budget.
    if solver != "auto" and auto_relax and not self.quadratic_obj and parallel_windows > 1:
      return self._run_parallel(solver, threads, init_timelimit, max_timelimit, output_root, verbose, parallel_windows)

    init_relax_lb = self.relax_lb
    init_relax_ub = self.relax_ub
    self.relax_lb, self.relax_ub = self._relax_window(init_relax_lb, init_relax_ub, 0, self.remove_lb)
    timelimit = 0
    num_loops = self.max_recovery_traffic_on_peer*2
    os.makedirs(output_root, exist_ok=True)
    # Per-window trace for programmatic callers (benchmarks); avoids scraping logs.
    # Each entry: dict(lb, ub, outcome in {optimal,timeout,infeasible}, seconds).
    self.run_trace = []
    logger.info(f"max recovery traffic on peer: {self.max_recovery_traffic_on_peer}")

    for loop in range(num_loops):
      window_start = time.monotonic()
      lb, ub = self.relax_lb, self.relax_ub

      try:
        logger.info(f"solving model with {solver} #{loop}: {self}")
        # The quadratic objective has no bounds to relax and re-solving the same
        # model gains nothing, so give it the whole budget in one shot. The relax
        # path instead escalates the per-attempt limit as it widens the bounds.
        if self.quadratic_obj:
          timelimit = max_timelimit
        else:
          timelimit = min(timelimit + init_timelimit, max_timelimit)
        instance = self.solve(solver, threads, timelimit, output_root, verbose)
      except (InfeasibleModel, SolverTimeout) as ex:
        outcome = "infeasible" if isinstance(ex, InfeasibleModel) else "timeout"
        self.run_trace.append(dict(lb=lb, ub=ub, outcome=outcome, seconds=time.monotonic() - window_start))
        logger.error(f"cannot find solution for current params: {ex}")
        if solver == "auto" and (isinstance(ex, InfeasibleModel) or loop + 1 == num_loops):
          raise
        if auto_relax and not self.quadratic_obj:
          self.relax_lb, self.relax_ub = self._relax_window(init_relax_lb, init_relax_ub, loop+1, self.remove_lb)
          continue
        else:
          raise ex
      else:
        outcome = "optimal" if self.last_solution_optimal else "feasible"
        self.run_trace.append(dict(lb=lb, ub=ub, outcome=outcome, seconds=time.monotonic() - window_start))
        self.solution_stats = self.peer_traffic_stats(instance)
        output_path = os.path.join(output_root, self.path_name)
        os.makedirs(output_path, exist_ok=True)
        self.save_solution(instance, output_path)
        self.visualize_solution(instance, output_path)
        logger.success(f"saved solution to: {output_path}")
        return instance

  def _run_parallel(self, solver, threads, init_timelimit, max_timelimit, output_root, verbose, parallel_windows):
    # Parallel-window portfolio. The sequential loop wastes ~N*timelimit waiting on the
    # tightest windows (which are infeasible-or-too-hard) before a looser one solves. Since
    # HiGHS plateaus at ~4 cores on this model, we instead probe `parallel_windows` windows
    # at once (threads//parallel_windows cores each), barrier on the batch, and keep the
    # TIGHTEST feasible (best balance -- a looser window admits max peer traffic up to
    # lambda+ub). Wall-clock collapses from the sum of per-window timeouts to one timeout.
    init_lb, init_ub = self.relax_lb, self.relax_ub
    num_loops = self.max_recovery_traffic_on_peer*2
    windows = [self._relax_window(init_lb, init_ub, k, self.remove_lb) for k in range(num_loops)]
    per_threads = max(1, threads // parallel_windows)
    os.makedirs(output_root, exist_ok=True)

    timelimit = 0
    idx = 0
    while idx < len(windows):
      batch = windows[idx:idx + parallel_windows]
      timelimit = min(timelimit + init_timelimit, max_timelimit)
      logger.info(f"solving {len(batch)} windows in parallel ({per_threads} cores each, t={timelimit}): {batch}")
      results = []
      with ProcessPoolExecutor(max_workers=len(batch)) as ex:
        futs = [ex.submit(_solve_window, self, solver, per_threads, timelimit, output_root, verbose, lb, ub)
                for (lb, ub) in batch]
        for fut in as_completed(futs):
          results.append(fut.result())

      # Batches march tightest->widest, so the tightest feasible in the first batch that has
      # any is the global tightest. Tie-break by smaller ub (less peer-traffic headroom).
      feasible = [(lb, ub) for (lb, ub, ok) in results if ok]
      if feasible:
        self.relax_lb, self.relax_ub = min(feasible, key=lambda w: (w[0] + w[1], w[1]))
        # The winning window's scout already saved its solution + visualization into the
        # canonical output_root/<path_name> dir, so adopt those artifacts directly instead
        # of re-solving (a full-core re-solve gains nothing -- HiGHS plateaus at ~4 cores).
        output_path = os.path.join(output_root, self.path_name)
        logger.success(f"tightest feasible window: lb={self.relax_lb}, ub={self.relax_ub}; saved solution to: {output_path}")
        return None
      idx += parallel_windows

    raise SolverTimeout(f"no feasible window found in {num_loops} candidates")

  logger.catch(reraise=True, message="failed to solve model")
  def solve(self, solver=None, threads=psutil.cpu_count(logical=False), timelimit=3600, output_path="output", verbose=False):
    if solver == "auto":
      from src.model.placement.strategies import tabu
      return tabu.solve_auto(self, threads, timelimit, verbose)
    if solver == "tabu":
      return self._solve_tabu(timelimit, verbose)
    if solver == "tabuV2":
      return self._solve_tabu_v2(timelimit, verbose)
    if solver == "blocksdesign":
      return self._solve_blocksdesign(timelimit, verbose)

    if solver not in PYOMO_SOLVERS:
      raise ValueError(f"Unsupported placement solver: {solver!r}")
    if solver in ("appsi_highs", "cbc"):
      # Linearize bilinear peer-traffic products for the two linear solvers.
      self.qlinearize = True

    instance = self.build_model(feasibility_model=not self.minimize_peer_traffic_gap)
    if verbose: instance.pprint()
    return self._solve_model(instance, solver, threads, timelimit, output_path, verbose)

  def _solve_model(self, instance, pyomo_solver, threads, timelimit, output_path, verbose):
    try:
      results = self.solve_model(instance, pyomo_solver, threads, timelimit, output_path)
    except subprocess.TimeoutExpired as ex:
      # The hard wall-clock backstop killed the solver subprocess (it overran timelimit+30s
      # without finishing). Treat it as a plain timeout so the auto_relax loop skips the window
      # instead of crashing the whole run.
      raise SolverTimeout("solver killed by wall-clock backstop") from ex
    except RuntimeError as ex:
      raise SolverError("unknown runtime error") from ex

    self.last_solution_optimal = False

    if (results.solver.status == SolverStatus.ok) and (results.solver.termination_condition == TerminationCondition.optimal):
        logger.success(f"optimal solution: {str(results.solver)}")
        self.last_solution_optimal = True
        instance.solutions.load_from(results)
    elif results.solver.termination_condition == TerminationCondition.infeasible:
        raise InfeasibleModel(f"infeasible: {str(results.solver)}")
    elif results.solver.termination_condition in (TerminationCondition.maxTimeLimit, TerminationCondition.maxIterations) or results.solver.status == SolverStatus.aborted:
        # A timeout with a usable incumbent is still a result worth keeping -- this
        # is the normal outcome for the quadratic objective, which rarely proves
        # optimality. Only raise if the solver found nothing. Native CBC signals a
        # time-limit stop as status=aborted / TC=intermediateNonInteger rather than
        # maxTimeLimit, so key on the aborted status too -- otherwise it would fall
        # through to SolverError, which the auto_relax loop does not catch.
        if self._has_incumbent(instance, results):
          logger.warning(f"time limit reached, using best incumbent: {str(results.solver)}")
        else:
          raise SolverTimeout(f"timeout: {str(results.solver)}")
    else:
        raise SolverError(f"error: {str(results.solver)}")

    if verbose: self.print_solution(instance)
    try:
      self.check_solution(instance)
    except AssertionError as ex:
      raise InvalidSolution from ex
    return instance

  def _solve_tabu(self, timelimit, verbose):
    from src.model.placement.strategies import tabu
    return tabu.solve(self, timelimit, verbose)

  def _solve_tabu_v2(self, timelimit, verbose):
    from src.model.placement.strategies import tabu
    return tabu.solve_v2(self, timelimit, verbose)

  def _solve_blocksdesign(self, timelimit, verbose):
    from src.model.placement.strategies import block_design
    return block_design.solve(self, timelimit, verbose)

  def _solve_via_search(self, search_fn, name, timelimit, verbose):
    from src.model.placement.strategies.heuristic import solve_via_search
    return solve_via_search(self, search_fn, name, timelimit, verbose)

  def validate_incidence(self, incidence, name, verbose=False):
    """Lift a heuristic incidence into a Pyomo feasibility model and validate it.

    Verifies row/column sums (each disk in exactly r groups, each group holds
    exactly k disks) directly on the incidence dict -- check_solution itself
    only inspects peer-traffic values and does not encode these BIBD structural
    constraints. Then builds a feasibility model, seeds it from `incidence`,
    widens (relax_lb, relax_ub) in-place to fit the heuristic's actual
    concurrence spread (so check_solution passes without manual -lb/-ub
    tuning), and finally runs check_solution. Raises `InvalidSolution` if the
    incidence does not satisfy the model constraints. Returns the built
    instance for downstream use.
    """
    from src.model.placement.incidence import validate_shape
    validate_shape(incidence, self.v, self.b, self.r, self.k)

    instance = self.build_model(feasibility_model=True)
    if verbose: instance.pprint()
    self._seed_from_incidence(instance, incidence)
    self._fit_relax_window_to(instance, name)
    try:
      self.check_solution(instance)
    except AssertionError as ex:
      raise InvalidSolution from ex
    return instance

  def _fit_relax_window_to(self, instance, name):
    from src.model.placement.strategies.heuristic import fit_relax_window_to
    return fit_relax_window_to(self, instance, name)

  def _seed_from_incidence(self, instance, incidence):
    # Populate the feasibility model from the heuristic's incidence matrix.
    for disk in instance.disks:
      for group in instance.groups:
        instance.disk_used_by_group[disk, group].value = 1 if incidence.get((disk, group)) else 0
    if self.qlinearize:
      for (disk, peer) in instance.disk_pairs:
        for group in instance.groups:
          x_d = incidence.get((disk, group), False)
          x_p = incidence.get((peer, group), False)
          instance.disk_in_same_group[disk, peer, group].value = 1 if (x_d and x_p) else 0
    if hasattr(instance, "min_peer_traffic"):
      peer_traffic = self.get_peer_traffic(instance)
      instance.min_peer_traffic.value = min(peer_traffic.values())
      instance.max_peer_traffic.value = max(peer_traffic.values())

  def build_model(self, feasibility_model):
    # feasibility_model=True uses the dummy objective; False adds the min-gap objective.
    logger.info(f"{self.bibd_only=} {self.quadratic_obj=} {self.minimize_peer_traffic_gap=} {feasibility_model=}")
    logger.info(f"{self.break_disk_symmetry=} {self.break_group_symmetry=}")
    logger.info(f"{self.num_nodes=} {self.num_groups=} {self.num_targets_per_disk=} {self.group_size=} {self.qlinearize=} {self.relax_lb=} {self.relax_ub=}")
    # v >= k
    assert self.num_nodes >= self.group_size, f"{self.num_nodes=} < {self.group_size=}"
    # Fisher's inequality
    if self.balanced_incomplete_block_design:
      # b >= v
      assert self.num_groups >= self.num_nodes, f"{self.num_groups=} < {self.num_nodes=}"
      # r >= k
      assert self.num_targets_per_disk >= self.group_size, f"{self.num_targets_per_disk=} < {self.group_size=}"

    logger.info(f"{self.sum_recovery_traffic_per_failure=} {self.max_recovery_traffic_on_peer=}")
    if self.sum_recovery_traffic_per_failure < self.num_nodes - 1:
      logger.warning(f"some disks do not share recovery traffic: {self.sum_recovery_traffic_per_failure=} < {self.num_nodes=} - 1")

    logger.info(f"{self.all_targets_used=} {self.balanced_peer_traffic=}")
    logger.info(f"{self.num_targets_used=} {self.num_targets_total=}")
    if self.num_targets_used < self.num_targets_total:
      logger.warning(f"some disks have unused targets: {self.num_targets_used=} < {self.num_targets_total=}")
    else:
      assert self.num_targets_used == self.num_targets_total, f"{self.num_targets_used=} > {self.num_targets_total=}"

    model = po.ConcreteModel()
    # index sets
    model.disks = po.RangeSet(1, self.num_nodes)
    model.target_idxs = po.RangeSet(1, self.num_targets_per_disk)
    model.targets = model.disks * model.target_idxs
    model.groups = po.RangeSet(1, self.num_groups)

    def disk_pairs_init(model):
      for disk in model.disks:
        for peer in model.disks:
          if peer > disk:
            yield (disk, peer)
    model.disk_pairs = po.Set(dimen=2, initialize=disk_pairs_init)

    # variables

    model.disk_used_by_group = po.Var(model.disks, model.groups, domain=po.Binary)
    if self.qlinearize:
      # Continuous in [0,1]: the McCormick constraints below pin this to {0,1}
      # whenever its disk_used_by_group endpoints are binary, so the solver never
      # has to branch on it. Declaring it Binary added v*C(v,2) integer vars to the
      # search for no reason.
      model.disk_in_same_group = po.Var(model.disk_pairs, model.groups, domain=po.UnitInterval)

    if self.break_group_symmetry:
      # Groups and disks are interchangeable, so WLOG pin group 1 to disks 1..k. Pure
      # variable fixing (tightens bounds, no LP weakening, unlike a lexicographic
      # ordering constraint).
      for disk in model.disks:
        model.disk_used_by_group[disk, 1].fix(1 if disk <= self.group_size else 0)

    if self.break_disk_symmetry:
      # Disk 1 is in exactly r groups (its row sum) and groups are interchangeable, so
      # WLOG pin disk 1 to groups 1..r. Independent of break_group_symmetry (both just
      # set cell [1,1]=1).
      for group in model.groups:
        model.disk_used_by_group[1, group].fix(1 if group <= self.num_targets_per_disk else 0)

    # constraints

    def calc_disk_in_same_group(model, disk, peer, group):
      return model.disk_used_by_group[disk,group] * model.disk_used_by_group[peer,group]

    def define_disk_in_same_group_lower_bound(model, disk, peer, group):
      return model.disk_used_by_group[disk,group] + model.disk_used_by_group[peer,group] <= model.disk_in_same_group[disk,peer,group] + 1

    def define_disk_in_same_group_upper_bound1(model, disk, peer, group):
      return model.disk_in_same_group[disk,peer,group] <= model.disk_used_by_group[disk,group]

    def define_disk_in_same_group_upper_bound2(model, disk, peer, group):
      return model.disk_in_same_group[disk,peer,group] <= model.disk_used_by_group[peer,group]

    if self.qlinearize:
      # McCormick envelope pinning y = x_d * x_p when the endpoints are binary.
      model.define_disk_in_same_group_lower_bound_eqn = po.Constraint(model.disk_pairs, model.groups, rule=define_disk_in_same_group_lower_bound)
      model.define_disk_in_same_group_upper_bound1_eqn = po.Constraint(model.disk_pairs, model.groups, rule=define_disk_in_same_group_upper_bound1)
      model.define_disk_in_same_group_upper_bound2_eqn = po.Constraint(model.disk_pairs, model.groups, rule=define_disk_in_same_group_upper_bound2)

    def each_disk_has_limited_capcity(model, disk):
      if self.all_targets_used:
        return po.quicksum(model.disk_used_by_group[disk,group] for group in model.groups) == self.num_targets_per_disk
      else:
        return po.quicksum(model.disk_used_by_group[disk,group] for group in model.groups) <= self.num_targets_per_disk
    model.each_disk_has_limited_capcity_eqn = po.Constraint(model.disks, rule=each_disk_has_limited_capcity)

    def enough_disks_assigned_to_each_group(model, group):
      return po.quicksum(model.disk_used_by_group[disk,group] for disk in model.disks) == self.group_size
    model.enough_disks_assigned_to_each_group_eqn = po.Constraint(model.groups, rule=enough_disks_assigned_to_each_group)

    def calc_peer_recovery_traffic(model, disk, peer):
      if self.qlinearize:
        return po.quicksum(model.disk_in_same_group[disk,peer,group] for group in model.groups)
      else:
        return po.quicksum(calc_disk_in_same_group(model, disk, peer, group) for group in model.groups)

    def peer_recovery_traffic_upper_bound(model, disk, peer):
      if self.balanced_incomplete_block_design:
        return calc_peer_recovery_traffic(model, disk, peer) == self.max_recovery_traffic_on_peer
      else:
        return calc_peer_recovery_traffic(model, disk, peer) <= self.max_recovery_traffic_on_peer + self.relax_ub

    # The upper bound is built first for every pair. Reuse its symbolic sum
    # instead of rebuilding all group terms for each additional bound.
    def peer_recovery_traffic_lower_bound(model, disk, peer):
      return model.peer_recovery_traffic_upper_bound_eqn[disk, peer].body >= max(0, self.max_recovery_traffic_on_peer - self.relax_lb)

    def quadratic_obj(model):
      return po.quicksum(calc_peer_recovery_traffic(model, disk, peer)**2 for disk, peer in model.disk_pairs)

    if self.quadratic_obj:
      logger.info(f"using quadratic objective to balance peer traffic")
      model.obj = po.Objective(rule=quadratic_obj, sense=po.minimize)
    else:
      logger.info(f"using constraint with threshold to balance peer traffic")
      model.peer_recovery_traffic_upper_bound_eqn = po.Constraint(model.disk_pairs, rule=peer_recovery_traffic_upper_bound)

      if not feasibility_model:
        # Squeeze the spread: z <= traffic(d,p) <= w for every pair, minimize w - z. At the
        # optimum w is the true max and z the true min, so this minimizes the realized range
        # of peer traffic, pulling both ends toward even. Linear, so HiGHS/CBC handle it.
        logger.info(f"minimizing the peer traffic gap (max - min)")
        model.min_peer_traffic = po.Var(domain=po.NonNegativeReals)
        model.max_peer_traffic = po.Var(domain=po.NonNegativeReals)
        def min_peer_traffic_bound(model, disk, peer):
          return model.min_peer_traffic <= model.peer_recovery_traffic_upper_bound_eqn[disk, peer].body
        def max_peer_traffic_bound(model, disk, peer):
          return model.max_peer_traffic >= model.peer_recovery_traffic_upper_bound_eqn[disk, peer].body
        model.min_peer_traffic_bound_eqn = po.Constraint(model.disk_pairs, rule=min_peer_traffic_bound)
        model.max_peer_traffic_bound_eqn = po.Constraint(model.disk_pairs, rule=max_peer_traffic_bound)
        model.obj = po.Objective(expr=model.max_peer_traffic - model.min_peer_traffic, sense=po.minimize)
      else:
        model.obj = po.Objective(expr=1)  # dummy objective

      if self.balanced_incomplete_block_design:
        logger.info(f"lower bound not needed for balanced incomplete block design (BIBD)")
      elif self.all_targets_used and not self.remove_lb:
        logger.info(f"lower bound imposed on peer traffic: {self.relax_lb=} {self.qlinearize=} {self.all_targets_used=}")
        model.peer_recovery_traffic_lower_bound_eqn = po.Constraint(model.disk_pairs, rule=peer_recovery_traffic_lower_bound)
      else:
        logger.info(f"lower bound not imposed on peer traffic: {self.relax_lb=} {self.qlinearize=} {self.all_targets_used=}")

    return model

  def solve_model(self, instance, pyomo_solver, threads, timelimit, output_path):
    log_file = os.path.join(output_path, f"{pyomo_solver}.log")
    if pyomo_solver == "scip":
      # Give SCIP time to write its best solution before the subprocess timeout.
      solver = po.SolverFactory(pyomo_solver)
      return solver.solve(instance, options={"limits/time": timelimit}, load_solutions=False, timelimit=timelimit + 60, tee=True, logfile=log_file)
    elif pyomo_solver == "cbc":
      # Use the CBC executable bundled with PuLP.
      from pulp.apis.coin_api import PULP_CBC_CMD
      solver = po.SolverFactory(pyomo_solver, executable=PULP_CBC_CMD().path)
      options = {"sec": timelimit, "threads": threads, "log": "1"}
      return solver.solve(instance, options=options, load_solutions=False, timelimit=timelimit + 30, tee=True, logfile=log_file)
    elif pyomo_solver == "appsi_highs":
      solver = po.SolverFactory(pyomo_solver)
      options = {"threads": str(threads), "parallel": "on", "log_file": log_file}
      # mip_heuristic_effort defaults to 0.05 in HiGHS; raising it spends more time in
      # feasibility-pump/RINS, which pays off for this feasibility-dominated model.
      # random_seed lets the caller pick a different search trajectory -- timeouts on
      # the feasibility boundary are high-variance, so a reseed can swing solve time.
      if self.mip_heuristic_effort is not None:
        options["mip_heuristic_effort"] = self.mip_heuristic_effort
      if self.random_seed is not None:
        options["random_seed"] = self.random_seed
      return solver.solve(instance, options=options, load_solutions=False, timelimit=timelimit, tee=True)

    raise ValueError(f"Unsupported Pyomo solver: {pyomo_solver!r}")

  def _has_incumbent(self, instance, results) -> bool:
    try:
      if len(results.solution) == 0:
        return False
      status = results.solution(0).status
      # A timed-out optimization can still have a feasible incumbent.
      if status not in (SolutionStatus.optimal, SolutionStatus.feasible, SolutionStatus.bestSoFar,
                        SolutionStatus.globallyOptimal, SolutionStatus.locallyOptimal,
                        SolutionStatus.stoppedByLimit):
        return False
      instance.solutions.load_from(results)
      # Check for an empty or incomplete solution even if the status is usable.
      assigned = sum(1 for d in instance.disks for g in instance.groups
                     if po.value(instance.disk_used_by_group[d, g]) > 0.5)
      return assigned == self.num_targets_used
    except Exception as ex:
      logger.warning(f"no loadable incumbent from timeout result: {ex}")
      return False

  def get_peer_traffic(self, instance) -> Dict[Tuple[int,int], int]:
    peer_traffic_map = {}
    for disk in instance.disks:
      for peer in instance.disks:
        if disk == peer: continue
        peer_traffic_map[(disk, peer)] = sum(
          po.value(instance.disk_used_by_group[disk,group]) *
          po.value(instance.disk_used_by_group[peer,group])
          for group in instance.groups)
    return peer_traffic_map

  def get_incidence_matrix(self, instance) -> Dict[Tuple[int, int], bool]:
    incidence_matrix = {}
    for disk in instance.disks:
      for group in instance.groups:
        val = instance.disk_used_by_group[disk,group]
        if math.isclose(po.value(val), 1):
          incidence_matrix[(disk,group)] = True
    if self.all_targets_used:
      assert len(incidence_matrix) % self.num_nodes == 0, f"{len(incidence_matrix)=} % {self.num_nodes=}"
    assert len(incidence_matrix) % self.num_groups == 0, f"{len(incidence_matrix)=} % {self.num_groups=}"
    return incidence_matrix

  def peer_traffic_stats(self, instance):
    from src.model.placement.incidence import traffic_stats
    return traffic_stats(self.get_peer_traffic(instance))

  @staticmethod
  def load_incidence_matrix_from_txt(txt_path):
    """Read an incidence matrix from a txt file (01 lines), return a dict
    compatible with the pickle format: {(disk, group): True, ...}, 1-indexed."""
    from src.model.placement.incidence import load_txt
    with open(txt_path) as f:
      return load_txt(f)

  def _try_cyclic_difference_set(self):
    from src.model.placement.strategies import cyclic
    return cyclic.try_difference_set(self)

  def _build_circulant_instance(self, v, D):
    from src.model.placement.strategies import cyclic
    return cyclic.build_circulant_instance(self, v, D)

  def check_solution(self, instance):
    has_peer_traffic_lower_bound = False
    for c in instance.component_objects(po.Constraint):
      if "peer_recovery_traffic_lower_bound_eqn" in str(c):
        has_peer_traffic_lower_bound = True

    peer_traffic_map = self.get_peer_traffic(instance)
    for (disk, peer), peer_traffic in peer_traffic_map.items():
      logger.debug(f"{disk},{peer}: {peer_traffic:.1f}")
      assert self.quadratic_obj or peer_traffic <= self.max_recovery_traffic_on_peer + self.relax_ub + 1e-5, f"{peer_traffic=} > {self.max_recovery_traffic_on_peer=} + {self.relax_ub}"
      if has_peer_traffic_lower_bound:
        assert self.quadratic_obj or peer_traffic >= max(0, self.max_recovery_traffic_on_peer - self.relax_lb) - 1e-5, f"{peer_traffic=} < {self.max_recovery_traffic_on_peer=} - {self.relax_lb}"

    min_peer_traffic = min(peer_traffic_map.values())
    max_peer_traffic = max(peer_traffic_map.values())
    total_traffic = sum(peer_traffic_map.values())
    avg_peer_traffic = total_traffic / len(peer_traffic_map)
    max_total_traffic = self.num_nodes * self.sum_recovery_traffic_per_failure
    logger.info(f"{min_peer_traffic=:.1f} {avg_peer_traffic=:.1f} {max_peer_traffic=:.1f}")
    logger.info(f"{total_traffic=} {max_total_traffic=}")

    peer_traffic_diff = max_peer_traffic - min_peer_traffic
    if has_peer_traffic_lower_bound:
      assert self.quadratic_obj or peer_traffic_diff <= self.relax_ub + self.relax_lb + 1e-5, f"{peer_traffic_diff=}"
    if self.balanced_incomplete_block_design:
      assert self.quadratic_obj or math.isclose(peer_traffic_diff, 0.0, abs_tol=1e-9), f"{peer_traffic_diff=}"

    assert total_traffic <= max_total_traffic + 1e-5, f"{total_traffic=} > {max_total_traffic=}"
    return total_traffic, min_peer_traffic, max_peer_traffic

  def check_switch_solution(self, incidence, switch_assignment,
                             v_list, ec_tolerance):
    """Verify the switch-topology constraint on an incidence + sw assignment.

    - `incidence` : dict {(disk_1idx, group_1idx): True}
    - `switch_assignment` : dict {disk_1idx: switch_0idx}
    - `v_list` : per-switch machine counts [v_1, ..., v_S], all positive.
      Switch s owns exactly v_list[s] disks; contiguous prefix-sum topology
      places disks 1..v_1 on switch 0, v_1+1..v_1+v_2 on switch 1, etc.
    - `ec_tolerance` : hard cap T on |{i in group j : sw[i] == s}|

    Asserts (in order):
      (a) switch_assignment covers every disk exactly once with sw in [0, S);
      (b) each switch s owns exactly v_list[s] disks (heterogeneous partition);
      (c) for every (group, switch) pair, at most T incidence entries.

    Returns 0 on success (asserts otherwise).
    """
    from src.model.cyclic_ads_tabu_sw import violations_of
    v = self.num_nodes
    num_switches = len(v_list)
    assert sum(v_list) == v, \
        f"sum(v_list)={sum(v_list)} != num_nodes={v}"
    assert len(switch_assignment) == v, \
        f"switch_assignment covers {len(switch_assignment)} disks; expected {v}"
    sw_sizes = {}
    for disk, s in switch_assignment.items():
      assert 1 <= disk <= v, f"disk id {disk} out of [1, {v}]"
      assert 0 <= s < num_switches, f"switch id {s} out of [0, {num_switches})"
      sw_sizes[s] = sw_sizes.get(s, 0) + 1

    # Partition sanity: each switch s owns exactly v_list[s] disks.
    for s in range(num_switches):
      cnt = sw_sizes.get(s, 0)
      assert cnt == v_list[s], \
          f"switch {s} owns {cnt} nodes; expected v_list[{s}]={v_list[s]}"

    # Per-(group, switch) count and cap enforcement.
    group_switch = {}
    for (disk, group) in incidence:
      s = switch_assignment[disk]
      group_switch[(group, s)] = group_switch.get((group, s), 0) + 1

    counts = list(group_switch.values())
    max_count = max(counts, default=0)
    violations = violations_of(counts, ec_tolerance)
    logger.info(f"switch check: v_list={v_list}, T={ec_tolerance}, "
                f"max per-(group, switch) count={max_count}, "
                f"violations={violations}")
    assert violations == 0, \
        f"EC-tolerance violated: {violations} excess assignments beyond " \
        f"T={ec_tolerance}"
    return violations

  def print_solution(self, instance):
    for disk in instance.disks:
      for group in instance.groups:
        val = instance.disk_used_by_group[disk,group]
        if math.isclose(po.value(val), 1):
          logger.info(f"{val}: {po.value(val)}")

  def save_solution(self, instance, output_path: str="output"):
    incidence_matrix = self.get_incidence_matrix(instance)
    with open(os.path.join(output_path, "incidence_matrix.pickle"), "wb") as fout:
      pickle.dump(incidence_matrix, fout)

    peer_traffic_map = self.get_peer_traffic(instance)
    with open(os.path.join(output_path, "peer_traffic_map.pickle"), "wb") as fout:
      pickle.dump(peer_traffic_map, fout)

  def visualize_solution(self, instance, output_path: str="output", write_html=True):
    incidence_matrix = self.get_incidence_matrix(instance)
    disks, groups = zip(*incidence_matrix.keys())
    incidence_df = pd.DataFrame(zip(disks, groups), columns=["disk", "group"])

    peer_traffic_map = self.get_peer_traffic(instance)
    min_peer_traffic = min(peer_traffic_map.values())
    avg_peer_traffic = sum(peer_traffic_map.values()) / len(peer_traffic_map)
    max_peer_traffic = max(peer_traffic_map.values())

    fig = px.scatter(
      incidence_df,
      x="disk",
      y="group",
      title=f"{self}, min/avg/max peer traffic: {min_peer_traffic:.1f}/{avg_peer_traffic:.1f}/{max_peer_traffic:.1f}")
    fig.update_layout(
      xaxis_title="Nodes",
      yaxis_title="Groups",
      xaxis = dict(
        tickmode = 'array',
        tickvals = list(range(1, self.num_nodes+1)),
      ),
      yaxis = dict(
        tickmode = 'array',
        tickvals = list(range(1, self.num_groups+1)),
      ),
    )

    if write_html:
      fig.write_html(os.path.join(output_path, f"data_placement.html"), include_plotlyjs=True)
    return fig


def _model_from_args(args):
  return DataPlacementModel(
    chain_table_type=args.chain_table_type,
    num_nodes=args.num_nodes,
    group_size=args.group_size,
    num_groups=args.num_groups,
    num_targets_per_disk=args.num_targets_per_disk,
    min_targets_per_disk=args.min_targets_per_disk,
    bibd_only=args.bibd_only,
    remove_lb=args.remove_lb,
    qlinearize=args.qlinearize,
    quadratic_obj=args.quadratic_obj,
    minimize_peer_traffic_gap=args.minimize_peer_traffic_gap,
    mip_heuristic_effort=args.mip_heuristic_effort,
    random_seed=args.random_seed,
    break_disk_symmetry=args.break_disk_symmetry,
    break_group_symmetry=args.break_group_symmetry,
    relax_lb=args.relax_lb,
    relax_ub=args.relax_ub,
  )


def main(argv=None):
  args = parse_args(argv)
  os.makedirs(args.output_path, exist_ok=True)
  logger.add(os.path.join(args.output_path, "data_placement.log"), level="DEBUG", enqueue=True)

  model = _model_from_args(args)
  if args.solver == "tabuSW":
    # Switch placement uses one search budget and saves the topology with the result.
    from src.model.placement.strategies import tabu_sw
    tabu_sw.run(model, args.v_list, args.ec_tolerance, args.max_timelimit, args.output_path)
  else:
    model.run(
      solver=args.solver,
      threads=args.solver_threads,
      parallel_windows=args.parallel_windows,
      init_timelimit=args.init_timelimit,
      max_timelimit=args.max_timelimit,
      auto_relax=args.auto_relax,
      output_root=args.output_path,
      verbose=args.verbose,
    )


if __name__ == "__main__":
  main()
