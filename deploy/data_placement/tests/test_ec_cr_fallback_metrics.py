from itertools import combinations

import pytest

from src.setup.ec_cr_fallback_load import analyze


@pytest.mark.parametrize("num_disks, k, peak, ratio, changed_count", [
  (2, 1, 6, 1.0, 3),  # The other disk index still gets six writes per disk.
  (1, 1, 3, 0.5, 3),  # Every survivor loses half its load.
  (2, 2, 3, 1.0, 0),  # Three CR writes replace three EC writes on each peer.
  (2, 3, 3, 1.5, 3),  # A peer is hotter than any unaffected disk.
])
def test_surviving_disk_loads(num_disks, k, peak, ratio, changed_count):
  cr, ec = [], []
  for index in range(num_disks):
    disks = [(node, index) for node in range(4)]
    # Six two-replica chains map to three four-shard groups.
    cr.extend([a, b] for a, b in combinations(disks, 2))
    ec.extend([d] for _ in range(3) for d in disks)

  _, _, normal, hottest, per_failure, changed = analyze(cr, ec, cr_group_size=2, k=k)
  assert len(normal) == 4 * num_disks
  assert sum(hottest.values()) == sum(per_failure.values()) == len(normal)
  assert {(load, relative) for _, _, load, relative, _ in hottest} == {(peak, ratio)}
  assert changed == {changed_count: len(normal)}


def test_fractional_shards_cancel_whole_replica_writes():
  cr, ec = [], []
  for start in range(10):
    group = [((start + i) % 10, 0) for i in range(5)]
    cr.extend([group[:3], [group[0], group[1], group[3]]])
    ec.extend([d] for d in group)

  # For a failure at node 0, eight peers lose shards. Node 2 gains two CR
  # writes and loses three shards of 2/3 each. Every other failure is a rotation.
  _, _, _, _, _, changed = analyze(cr, ec, cr_group_size=2, k=3)
  assert changed == {7: 10}
