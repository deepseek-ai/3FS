"""Solver-independent incidence conversion, validation, and traffic helpers."""

from typing import Dict, Iterable, List, Mapping, Sequence, Set, Tuple


Incidence = Dict[Tuple[int, int], bool]
PeerTraffic = Dict[Tuple[int, int], int]


def from_row_sets(row_sets: Sequence[Set[int]]) -> Incidence:
  """Convert 0-indexed backend row sets to the public 1-indexed representation."""
  return {
    (disk + 1, group + 1): True
    for disk, groups in enumerate(row_sets)
    for group in groups
  }


def validate_shape(incidence: Mapping[Tuple[int, int], bool], v: int, b: int,
                   r: int, k: int) -> None:
  """Assert that an incidence has the expected bounds and row/column sums."""
  row_sum = [0] * (v + 1)
  col_sum = [0] * (b + 1)
  for disk, group in incidence:
    assert 1 <= disk <= v, f"disk id {disk} out of [1, {v}]"
    assert 1 <= group <= b, f"group id {group} out of [1, {b}]"
    row_sum[disk] += 1
    col_sum[group] += 1

  bad_rows = [(disk, row_sum[disk]) for disk in range(1, v + 1)
              if row_sum[disk] != r]
  bad_cols = [(group, col_sum[group]) for group in range(1, b + 1)
              if col_sum[group] != k]
  assert not bad_rows, \
      f"row-sum violations (expected r={r}): {bad_rows[:8]}" \
      f"{' ...' if len(bad_rows) > 8 else ''}"
  assert not bad_cols, \
      f"col-sum violations (expected k={k}): {bad_cols[:8]}" \
      f"{' ...' if len(bad_cols) > 8 else ''}"


def peer_traffic(incidence: Mapping[Tuple[int, int], bool],
                 num_nodes: int) -> PeerTraffic:
  """Compute ordered-pair concurrence, including pairs with zero traffic."""
  traffic = {
    (disk, peer): 0
    for disk in range(1, num_nodes + 1)
    for peer in range(1, num_nodes + 1)
    if disk != peer
  }
  group_disks: Dict[int, List[int]] = {}
  for disk, group in incidence:
    group_disks.setdefault(group, []).append(disk)
  for disks in group_disks.values():
    for disk in disks:
      for peer in disks:
        if disk != peer:
          traffic[(disk, peer)] += 1
  return traffic


def traffic_stats(traffic: Mapping[Tuple[int, int], float]) -> dict:
  values = list(traffic.values())
  total = sum(values)
  return dict(
    min=min(values),
    avg=total / len(values),
    max=max(values),
    total=total,
  )


def load_txt(lines: Iterable[str]) -> Incidence:
  """Parse lines of 0/1 characters into the public incidence representation."""
  incidence = {}
  for disk, line in enumerate((line.strip() for line in lines if line.strip()), 1):
    for group, value in enumerate(line, 1):
      if value == "1":
        incidence[(disk, group)] = True
  return incidence
