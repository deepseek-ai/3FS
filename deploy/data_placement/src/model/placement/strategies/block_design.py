"""Combinatorial block-design strategy adapter."""

from src.model.placement.strategies.heuristic import solve_via_search


def solve(model, timelimit, verbose):
  from src.model.blocksdesign_r import blocksdesign_search

  return solve_via_search(
    model, blocksdesign_search, "blocksdesign", timelimit, verbose)
