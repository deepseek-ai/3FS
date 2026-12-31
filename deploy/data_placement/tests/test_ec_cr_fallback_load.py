import pytest

from src.setup.ec_cr_fallback_load import analyze


DISKS = [(node, 0) for node in range(6)]
CR = [[DISKS[i], DISKS[i + 1]] for i in range(4)]
EC = [[disk] for disk in DISKS]


def test_complete_groups():
  width, shard, normal, hottest, per_failure, _ = analyze(CR, EC, cr_group_size=2, k=2)
  assert width == 3
  assert shard == 1
  assert normal == dict.fromkeys(DISKS, 1)
  assert sum(hottest.values()) == sum(per_failure.values()) == len(DISKS)


def test_partial_cr_group_with_integral_ec_width():
  # 6 * 2 / 3 is integral, but the second group would need a fourth CR chain.
  with pytest.raises(ValueError, match="3 CR chains"):
    analyze(CR[:3], EC, cr_group_size=2, k=2)


def test_partial_ec_group():
  with pytest.raises(ValueError, match="5 EC chains"):
    analyze(CR, EC[:5], cr_group_size=2, k=1)


@pytest.mark.parametrize("size, k, message", [
  (0, 1, "cr_group_size"),
  (2, 0, "data_fragments"),
  (2, 3, "data_fragments"),
])
def test_invalid_group_parameters(size, k, message):
  with pytest.raises(ValueError, match=message):
    analyze(CR, EC, cr_group_size=size, k=k)
