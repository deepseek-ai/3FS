# Durability analysis (`src/model/bibd_durability.py`)

The calculator estimates the annual probability of losing any block to
independent, permanent disk failures. Repairs start after each failure and
can overlap across calendar days. The model uses a continuous-time
rare-event approximation.

## Five-node demo

Run [the demo](../README.md#setting-up-a-five-node-cluster-with-cr-and-ec)
to generate the matrices. Here, `-i` selects the demo's three-way replication
(CR) matrix. It also accepts a CSV with one block per row, encoded as
either a 0/1 vector or a list of zero-based disk indices.

```bash
uv run python src/model/bibd_durability.py \
    -i output/demo/DataPlacementModel-CR-v_5-b_10-r_6-k_3-λ_3-lb_1-ub_0/incidence_matrix.pickle \
    -t 2 -f 0.02 -d 1
```

With three replicas, each block can tolerate two disk failures (`-t 2`)
because one surviving replica is enough. The example uses the default
annual failure rate (AFR) of 2% per disk (`-f 0.02`) and a mean repair time
of one day (`-d 1`), including detection and rebuild. For a six-hour repair
time, use `-d 0.25`.

The demo's 3+2 EC table also uses `-t 2` because any three of the five
fragments suffice to reconstruct a block.

```bash
uv run python src/model/bibd_durability.py \
    -i output/demo/DataPlacementModel-EC-v_5-b_5-r_5-k_5-λ_5-lb_1-ub_0/incidence_matrix.pickle \
    -t 2 -f 0.02 -d 1
```

Each command models one placement of five disks. For either table, any
three failed disks lose at least one block. The ten distinct fatal triples
give an annual loss probability of about `1.80146e-9` per placement.

## Multiple disk slots and tables

The [chain generator](chain_table_layout.md) repeats the matrix for each
column and disk index. The demo has one column and 16 disk indexes, so
`-N 80` models 16 disjoint copies of the five-disk placement.
Count each physical data disk once, even if it holds multiple targets or
serves both tables. The disk count defaults to the matrix width `v` and
must be a positive multiple of `v`.

Repeat `-i` to estimate the probability of losing data in **either** table
when both use the same tolerance and the same disk mapping. Each matrix
position must correspond to the same physical disk in each copy. The
calculator checks matrix widths but cannot verify the physical mapping.

```bash
uv run python src/model/bibd_durability.py \
    -i output/demo/DataPlacementModel-CR-v_5-b_10-r_6-k_3-λ_3-lb_1-ub_0/incidence_matrix.pickle \
    -i output/demo/DataPlacementModel-EC-v_5-b_5-r_5-k_5-λ_5-lb_1-ub_0/incidence_matrix.pickle \
    -t 2 -f 0.02 -d 1 -N 80
```

Both tables share the same ten fatal triples per placement. Counting each
triple once gives `annual_loss_prob` of about `2.88234e-8` across 80 disks.

```text
# BIBD Durability Analysis (continuous-time rare-event approximation)
# nodes per placement (v): 5
# blocks per placement (b): 15
# tolerance (t): 2
# annual disk failure rate: 0.02
# mean repair time (days): 1
# total disks: 80
# placements: 16
# fatal sets per placement: 10

annual_block_loss_prob (k=3)     1.801464e-10
annual_block_loss_prob (k=5)     1.801464e-09
annual_placement_loss_prob       1.801464e-09
annual_loss_rate                 2.882342e-08
annual_loss_prob                 2.882342e-08
durability                       0.99999997117658135
nines                            7
```

## Model and output

Let `F` be the annual disk failure rate and `D` the mean repair time in years
(`replacement_days / 365`). A minimal fatal set consists of `t + 1` disks in
one block. Any member can fail last, while the other `t` disks are under
repair. Each disk is under repair with probability approximately `F * D`.

For `M` distinct minimal fatal sets per placement, the estimated rates and
probabilities are

```text
rate_per_set = (t + 1) * F * (F * D)^t
annual_loss_rate = (num_disks / v) * M * rate_per_set
annual_loss_prob = 1 - exp(-annual_loss_rate)
durability = exp(-annual_loss_rate)
```

The calculator uses `-expm1(-rate)` to preserve small probabilities and
counts the leading nines from the loss probability. It also reports
`annual_block_loss_prob` for an individual block of each size `k` (with
`choose(k, t + 1)` fatal sets) and `annual_placement_loss_prob` for one
matrix copy. The former fixed-period loss metric has been removed.

The approximation assumes `F * D` is much smaller than one, independent
parallel repairs and rare overlaps between distinct fatal sets. It excludes
correlated failures, host and rack outages, and unrecoverable read errors.
It assumes every modeled block contains data.

For `t > 0`, the calculator warns when `F * D >= 0.01`, where it may
overestimate the loss too much, and rejects `F * D >= 1`. For `t = 0`, the
first failure loses data regardless of repair time, so neither check
applies.
