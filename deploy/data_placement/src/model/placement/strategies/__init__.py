"""Placement solver strategy implementations."""

PYOMO_SOLVERS = ("cbc", "appsi_highs", "scip")
HEURISTIC_SOLVERS = frozenset({"auto", "tabu", "tabuV2", "blocksdesign", "tabuSW"})
