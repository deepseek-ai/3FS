"""Command-line options for the placement solver."""

import argparse

import psutil

from src.model.placement.strategies import HEURISTIC_SOLVERS, PYOMO_SOLVERS


def _parse_v_list(s):
  out = [int(x) for x in s.split(",") if x.strip()]
  if not out or any(x <= 0 for x in out):
    raise argparse.ArgumentTypeError(
      f"invalid --switch-sizes {s!r}: must be a comma-separated list of positive integers (e.g. 5,5,5,5,5)")
  return out


def build_parser():
  parser = argparse.ArgumentParser(prog="data_placement.py", description="3FS data placement",
                                   formatter_class=argparse.RawDescriptionHelpFormatter)
  selection = parser.add_argument_group(
    "Solver selection",
    "Pyomo solvers\n"
    f"  {', '.join(PYOMO_SOLVERS)}\n\n"
    "Heuristic solvers (skip the Pyomo solve step)\n"
    "  auto          tabuSW with switch sizes, tabu for symmetric EC or -j 1,\n"
    "                otherwise compare tabu and tabuV2 in parallel\n"
    "  tabu          C++ tabu search\n"
    "  tabuV2        C++ tabu search with sparsity-weighted scoring\n"
    "  tabuSW        C++ switch-aware tabu search\n"
    "  blocksdesign  R blocksdesign::blocks()")
  choices = PYOMO_SOLVERS + tuple(sorted(HEURISTIC_SOLVERS))
  selection.add_argument("-solver", "--solver", choices=choices, default="cbc",
                         metavar="NAME", help="Placement solver (default %(default)s)")
  # Older scripts use the Pyomo names for heuristics too.
  selection.add_argument("-pyomo", "--pyomo_solver", dest="solver", choices=choices,
                         default=argparse.SUPPRESS, help=argparse.SUPPRESS)

  common = parser.add_argument_group("Placement and search options")
  common.add_argument("-type", "--chain_table_type", required=True, choices=["CR", "EC"],
                      help="Chain replication (CR) or erasure coding (EC)")
  common.add_argument("-j", "--solver_threads", type=int, default=max(1, (psutil.cpu_count(logical=False) or 1) // 2),
                      help="Number of solver threads")
  common.add_argument(
    "-par", "--parallel_windows", type=int, default=1,
    help="Solve N relaxation windows concurrently and keep the tightest feasible one. "
         "Use 1 for sequential search (default) or 0 for automatic selection (solver_threads//4). "
         "Each worker gets solver_threads//N cores.")
  common.add_argument("-v", "--num_nodes", type=int, required=True, help="Number of storage nodes")
  common.add_argument("-r", "--num_targets_per_disk", type=int, default=None, help="Number of storage targets on each disk")
  common.add_argument("-min_r", "--min_targets_per_disk", type=int, default=1, help="Min number of storage targets on each disk")
  common.add_argument("-k", "--replication_factor", "--group_size", dest="group_size", type=int, default=3,
                      help="Replication factor or erasure coding group size")
  common.add_argument("-b", "--num_chains", "--num_groups", dest="num_groups", type=int, default=None, help="Number of chains or EC groups")
  common.add_argument("-lb", "--relax_lb", type=int, default=1, help="Relax the lower bound of peer recovery traffic")
  common.add_argument("-ub", "--relax_ub", type=int, default=0, help="Relax the upper bound of peer recovery traffic")
  common.add_argument("-relax", "--auto_relax", action="store_true", help="Auto relax the lower/upper bound of peer recovery traffic when timeout")
  common.add_argument("-bibd", "--bibd_only", action="store_true", help="Only create balanced incomplete block design (BIBD)")
  common.add_argument("-nolb", "--remove_lb", action="store_true", help="Remove the lower bound on peer recovery traffic")
  common.add_argument("-t", "--init_timelimit", type=int, default=120,
                      help="Initial timeout in seconds. With auto_relax, a short timeout lets the search relax bounds sooner.")
  common.add_argument("-T", "--max_timelimit", type=int, default=3600*2, help="Maximum timeout in seconds")
  common.add_argument("-o", "--output_path", default="output", help="Path of output files")
  common.add_argument("-V", "--verbose", action="store_true", help="Show verbose output")
  common.add_argument("-seed", "--random_seed", type=int, default=None, help="Random seed for solvers that support it")

  pyomo = parser.add_argument_group("Pyomo model options")
  pyomo.add_argument("-ql", "--qlinearize", action="store_true", help="Enable linearization of quadratic equations")
  pyomo.add_argument("-qobj", "--quadratic_obj", action="store_true", help="Use quadratic objective instead of traffic constraints")
  pyomo.add_argument(
    "-mingap", "--minimize_peer_traffic_gap", action="store_true",
    help="Minimize the difference between maximum and minimum peer recovery traffic "
         "while keeping the lower bound. This linear objective works with HiGHS and CBC.")
  pyomo.add_argument("-heff", "--mip_heuristic_effort", type=float, default=None,
                     help="HiGHS heuristic effort in [0,1] (default 0.05). Higher values spend more time seeking feasible solutions.")
  pyomo.add_argument(
    "-symd", "--break_disk_symmetry", action="store_true",
    help="Assign disk 1 to groups 1..r to remove disk-permutation symmetry without weakening the LP relaxation.")
  pyomo.add_argument(
    "-symg", "--break_group_symmetry", action="store_true",
    help="Assign disks 1..k to the first group to remove group-permutation symmetry without weakening the LP relaxation.")
  pyomo.add_argument("-sym", "--break_symmetry", action="store_true", help="Enable both --break_disk_symmetry and --break_group_symmetry")

  switch = parser.add_argument_group("Switch topology (auto or tabuSW)")
  switch.add_argument(
    "--switch-sizes", "--num-switches", dest="v_list", type=_parse_v_list, metavar="N1,N2,...",
    help="Comma-separated machine counts per switch in node order (e.g. 5,5,5,5,5 or 3,4,5,6,7). "
         "Required for tabuSW. --num-switches is a deprecated alias.")
  switch.add_argument(
    "--EC-tolerance", dest="ec_tolerance", type=int, metavar="T",
    help="Maximum nodes from any one switch in each EC group. Required for tabuSW.")
  return parser


def parse_args(argv=None):
  parser = build_parser()
  args = parser.parse_args(argv)
  if args.break_symmetry:
    args.break_disk_symmetry = args.break_group_symmetry = True
  if args.parallel_windows == 0:
    # HiGHS plateaus at about four cores per solve on this model.
    args.parallel_windows = max(1, args.solver_threads // 4)

  if args.solver == "auto" and args.v_list is not None:
    args.solver = "tabuSW"
  if args.solver == "tabuSW":
    _validate_switch_args(parser, args)
  elif args.v_list is not None:
    parser.error(
      f"--switch-sizes requires -solver tabuSW or -solver auto "
      f"(got --solver={args.solver!r})")
  elif args.ec_tolerance is not None:
    parser.error("--EC-tolerance requires --switch-sizes")
  return args


def _validate_switch_args(parser, args):
  if args.v_list is None:
    parser.error("-solver tabuSW requires --switch-sizes v_1,v_2,...,v_S")
  if args.ec_tolerance is None:
    parser.error("--EC-tolerance is required when --switch-sizes is set")
  v = sum(args.v_list)
  if args.num_nodes != v:
    parser.error(
      f"-v/--num_nodes={args.num_nodes} disagrees with "
      f"sum(--switch-sizes)={v}; set -v {v} or fix --switch-sizes.")

  # With no explicit r, the model finds an exact design for the given v.
  r, k = args.num_targets_per_disk, args.group_size
  if r is not None:
    b = args.num_groups if args.num_groups is not None else (v * r) // k
    if v * r != b * k:
      parser.error(f"Infeasible params for switch tabu: v*r={v*r} != b*k={b*k}")
