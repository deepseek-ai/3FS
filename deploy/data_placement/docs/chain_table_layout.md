# Chain table layout

## How chains are ordered

A **host stripe** is a block of physical hosts. Within a stripe, each
**column** contains one storage node from each of `N` distinct hosts,
where `N` is the number of nodes in the incidence matrix. The generator
applies the matrix independently to each column at each disk index.

`generated_chain_table.csv` and `generated_chains.csv` use the same row
order. The host stripe changes slowest and the chain index changes fastest.

1. **Host stripe.** Finish all disks in one stripe before moving to the next.
2. **Disk index.** Within each stripe, visit disk 0 across all columns, then
   disk 1 across all columns, and so on.
3. **Column.** For each disk, visit the stripe's columns in order of increasing prefix.
   Each column keeps its ID prefixes across all disks.
4. **Chain index.** Within each column on that disk, emit chains in increasing
   chain index order. Each CR group produces one chain. Each EC group produces
   consecutive single-target chains. Both follow column node order within a group.

The generator sorts storage node IDs and treats each consecutive set of
`--num_nodes_per_host` IDs as one physical host. Make sure this matches the
hardware. Each stripe spans `--host_stripe` hosts, which defaults to `N`.

To form columns, the generator takes node index 0 on every host in the
stripe and splits those nodes into consecutive blocks of `N` hosts, one
column per block. It repeats this for node index 1, and so on. Within each
column, matrix rows follow host order.

For example, take a five-node matrix, ten hosts per stripe, two nodes per
host and two disks per node. The diagram labels columns `C0`, `C1`, and so on.
**`C0` means column 0.** It contains the first storage node (node index 0)
on each of hosts 0–4. If node IDs start at 1001 and are consecutive, those
five nodes are 1001, 1003, 1005, 1007 and 1009.

With `-cp 10`, the chain ID prefix is `10 + column index`. The chains for
`C0` use prefix 10 at both disk indices. Column numbering continues across stripes, so the
second stripe starts with `C4` and prefix 14.

```text
Stripe 0       Hosts 0-4       Hosts 5-9
             +---------------+---------------+
Node index 0 | C0, prefix 10 | C1, prefix 11 |
             +---------------+---------------+
Node index 1 | C2, prefix 12 | C3, prefix 13 |
             +---------------+---------------+

CSV order (read left to right, then down)
                 Disk 0                 Disk 1
Stripe 0     [C0  C1  C2  C3]       [C0  C1  C2  C3]
Stripe 1     [C4  C5  C6  C7]       [C4  C5  C6  C7]
```

Each `C` entry applies the table's incidence matrix once and produces a
block of consecutive CSV rows with distinct chain and target IDs.
On disk 0, `C0` and `C1` repeat the same placement pattern on different
nodes. On disks 0 and 1, `C0` repeats it on different disks of the same nodes.

With the [demo's placement settings](../README.md#setting-up-a-five-node-cluster-with-cr-and-ec),
`C0` on disk 0 spans 10 CR rows (three replicas per chain) or 25 EC rows
(five groups of five single-target chains).

**Do not sort the table by chain ID.** For the layout above, this gives
the wrong order because it puts columns before disks and can separate CR
and EC rows that cover the same disk slot. Keep the rows in the order the
generator writes them (host stripe, disk index, column, then chain index).

## Choosing ID prefixes for CR and EC

`gen_chain_table.py` treats `--chain_id_prefix` (`-cp`) and `--target_id_prefix`
(`-tp`) as starting values. Both default to `10` and increase by one per column.
For each table, calculate `C = total storage nodes / nodes in the incidence matrix`.
Each starting prefix `P` uses the inclusive range `[P, P + C - 1]`.

- Choose non-overlapping chain prefix ranges for CR and EC. Do the same for
  target prefixes. Allow room for future columns when planning expansion.
- To stay below the [default EC resync target ID range](../../../configs/ec_worker_main.toml)
  `[10^13, 2 × 10^13)`, keep `target_id_prefix + C - 1 < 100`. If you changed
  the resync range, check the generated target IDs against your configured range.

For example, 10 storage nodes with a 5-node matrix give two columns. Use
`-cp 10 -tp 10` for CR (prefixes 10–11) and `-cp 50 -tp 50` for EC (50–51).
With `-cp 11 -tp 99` for EC, chain prefix 11 overlaps CR and target prefix
100 falls in the default resync range. The generator reports neither conflict.
