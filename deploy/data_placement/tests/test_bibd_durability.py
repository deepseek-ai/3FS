import math
import pickle
from itertools import combinations

import pytest

from src.model import bibd_durability as durability


def test_demo_cr_and_ec_cover_the_same_triples():
    cr = [sum(1 << i for i in triple) for triple in combinations(range(5), 3)]
    ec = [0b11111] * 5
    # Each of the ten triples can lose its last disk in three ways.
    rate = 10 * 3 * 0.02**3 / 365**2
    for masks in (cr, ec, cr + ec):
        result = durability.compute(masks, 5, len(masks), 2, 0.02, 1)
        assert result['fatal_sets_per_placement'] == 10
        assert result['placements'] == 1
        assert result['annual_loss_rate'] == pytest.approx(rate, rel=1e-13, abs=0)
        assert result['annual_loss_prob'] == pytest.approx(-math.expm1(-rate), rel=1e-13, abs=0)
        assert result['nines'] == 8
    assert result['annual_block_loss_prob'][3] == pytest.approx(-math.expm1(-rate / 10), rel=1e-13, abs=0)
    assert result['annual_block_loss_prob'][5] == result['annual_loss_prob']


def test_partial_overlap_and_repeated_disk_slots():
    # Two 3-disk groups share the pair (1, 2). Losing that pair counts only once.
    result = durability.compute([0b0111, 0b1110], 4, 2, 1, 0.002, 2 / 24, num_disks=400)
    assert result['fatal_sets_per_placement'] == 5
    assert result['placements'] == 100
    rate = 5 * 2 * 0.002**2 * 2 / 8760
    assert result['annual_placement_loss_prob'] == pytest.approx(-math.expm1(-rate), rel=1e-13, abs=0)
    assert result['annual_loss_prob'] == pytest.approx(-math.expm1(-100 * rate), rel=1e-13, abs=0)


def test_no_redundancy_and_zero_failure_rate():
    # With no redundancy, the first failure loses data regardless of repair time.
    result = durability.compute([1, 2, 1], 2, 3, 0, 0.02, 0.25, num_disks=100)
    assert result['annual_loss_prob'] == pytest.approx(1 - math.exp(-2))
    assert result['durability'] == pytest.approx(math.exp(-2))
    assert result['nines'] == 0
    zero = durability.compute([7], 3, 1, 2, 0, 1)
    assert zero['annual_loss_prob'] == 0
    assert zero['durability'] == 1
    assert zero['nines'] == math.inf


def test_small_loss_probability_survives_rounding():
    result = durability.compute([15], 4, 1, 3, 0.002, 2 / 24)
    rate = 4 * 0.002**4 * (2 / 8760)**3
    assert result['annual_loss_prob'] == pytest.approx(rate, rel=1e-13, abs=0)
    assert result['nines'] == 21


@pytest.mark.parametrize('afr', [0.02, 0.2])
def test_warns_for_large_failure_rate_times_repair_time(afr):
    with pytest.warns(RuntimeWarning, match=r'AFR \* repair years .*>= 0\.01'):
        result = durability.compute([7], 3, 1, 2, afr, 182.5)
    assert result['annual_loss_rate'] == pytest.approx(3 * afr * (afr / 2)**2)


@pytest.mark.filterwarnings('error')
def test_no_warning_below_threshold_or_without_redundancy():
    durability.compute([7], 3, 1, 2, 0.02, 182)
    durability.compute([1], 1, 1, 0, 1, 365)


def test_cli_combines_aligned_inputs(tmp_path, capsys):
    cr = tmp_path / 'cr.pickle'
    cr.write_bytes(pickle.dumps({(i, 1): True for i in (1, 2, 5)}))
    ec = tmp_path / 'ec.csv'
    ec.write_text('1,1,1,1,1\n')
    args = ['-i', str(cr), '-i', str(ec), '-t', '2']
    durability.main([*args, '-N', '80'])
    out = capsys.readouterr().out
    durability.main([*args, '--num-disks', '80'])
    assert capsys.readouterr().out == out
    assert 'continuous-time' in out
    assert 'placements: 16' in out
    assert 'fatal sets per placement: 10' in out
    assert 'annual_block_loss_prob (k=3)' in out
    assert 'annual_block_loss_prob (k=5)' in out
    assert 'per_period_loss_prob' not in out
    ec.write_text('1,1,1,1\n')
    with pytest.raises(SystemExit):
        durability.main(['-i', str(cr), '-i', str(ec), '-t', '2'])
    assert 'same number of nodes' in capsys.readouterr().err


@pytest.mark.parametrize('args, message', [
    (['-t', '-1'], 'Tolerance'),
    (['-t', '3'], 'Tolerance'),
    (['-f', '-0.01'], 'Annual failure rate'),
    (['-f', 'nan'], 'Annual failure rate'),
    (['-d', '0'], 'Replacement days'),
    (['-d', 'inf'], 'Replacement days'),
    (['-f', '1', '-d', '365'], 'AFR * repair years'),
    (['--num-disks', '0'], 'positive multiple'),
    (['--num-disks', '7'], 'positive multiple'),
])
def test_invalid_options(tmp_path, capsys, args, message):
    blocks = tmp_path / 'blocks.csv'
    blocks.write_text('0,1,2\n')
    with pytest.raises(SystemExit) as exc:
        durability.main(['-i', str(blocks), '-t', '2', *args])
    assert exc.value.code == 2
    assert message in capsys.readouterr().err
