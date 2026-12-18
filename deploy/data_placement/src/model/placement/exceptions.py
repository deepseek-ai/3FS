"""Stable exception types shared by placement strategies."""


class InfeasibleModel(Exception):
  pass


class SolverTimeout(Exception):
  pass


class SolverError(Exception):
  pass


class InvalidSolution(Exception):
  pass
