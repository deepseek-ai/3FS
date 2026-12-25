# How to generate chain tables

Install [uv](https://docs.astral.sh/uv/getting-started/installation/) and run
the following command from `deploy/data_placement` to set up Python 3.12 and
install the project in `.venv`. No environment activation or `PYTHONPATH`
changes are needed.

```bash
uv sync --locked
```

The default environment includes CBC and HiGHS. SCIP requires a separate
`scip` executable on `PATH`. The tabu solvers need `g++` with C++17 support.

To set up Python and the optional R solver in one command, run

```bash
uv run --locked bash scripts/install_r_deps.sh
```

uv prepares the Python environment and runs the [R installer](docs/solvers.md#install-r-and-blocksdesign).
The installer reuses an existing R installation or builds R from CRAN.

## Running unit tests

From `deploy/data_placement`, run the full suite with two parallel workers.

```bash
uv run --locked python -m pytest --forked -n 2 tests/
```

## Setting up a five-node cluster with CR and EC

Run [the demo script](scripts/solve_demo.sh) to generate both placements,
chain tables, target commands and HTML visualizations in one step.

```bash
./scripts/solve_demo.sh
```

By default, the script reuses existing incidence matrices. Run
`./scripts/solve_demo.sh --force` to solve both placements again and regenerate
all demo files under `output/demo/`. Each model directory holds the placement
matrix, peer traffic map and placement HTML. Its `1001-1005/` subdirectory
holds the chain CSVs and target commands for that node range.

Each run displays stdout and stderr in the terminal and overwrites
`output/solve_demo.log` with the combined output. Deployment uses the
`admin_cli` steps below.

### Set up chain replication (CR)

Start with a small 3FS cluster.

- 3 replicas for each chunk
- 5 storage nodes: `1001 ... 1005`, one storage node per physical host
- 16 SSDs attached to each node
- 6 CR targets on each SSD

First generate a placement with the default solver, `cbc`.

```bash
$ uv run python src/model/data_placement.py -ql -relax -type CR --num_nodes 5 --replication_factor 3 \
    --num_targets_per_disk 6 --init_timelimit 600 --output_path output/demo

...

2026-11-02 12:29:50.516 | SUCCESS  | __main__:_solve_model:368 - optimal solution:
- Status: ok
  ...
  Termination condition: optimal
  Termination message: Model was solved to optimality (subject to tolerances), and an optimal solution is available.
  ...

2026-11-02 12:29:50.517 | DEBUG    | __main__:check_solution:768 - 1,2: 3.0
2026-11-02 12:29:50.517 | DEBUG    | __main__:check_solution:768 - 1,3: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 1,4: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 1,5: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 2,1: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 2,3: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 2,4: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 2,5: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 3,1: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 3,2: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 3,4: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 3,5: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 4,1: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 4,2: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 4,3: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 4,5: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 5,1: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 5,2: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 5,3: 3.0
2026-11-02 12:29:50.518 | DEBUG    | __main__:check_solution:768 - 5,4: 3.0
2026-11-02 12:29:50.518 | INFO     | __main__:check_solution:778 - min_peer_traffic=3.0 avg_peer_traffic=3.0 max_peer_traffic=3.0
2026-11-02 12:29:50.518 | INFO     | __main__:check_solution:779 - total_traffic=60.0 max_total_traffic=60
2026-11-02 12:29:52.953 | SUCCESS  | __main__:run:277 - saved solution to: output/demo/DataPlacementModel-CR-v_5-b_10-r_6-k_3-λ_3-lb_1-ub_0
```

Note that some combinations of `--num_nodes` and `--replication_factor` may have no solution.

A **column** is a group of storage nodes to which the generator applies
the placement pattern. Here, nodes 1001–1005 form one column.
The generator repeats the same five-node pattern at each of the 16 disk
indices, producing 10 chains per disk index and 160 chains in total.

Next, generate the chain table and the commands to create or remove storage targets.

```bash
$ uv run python src/setup/gen_chain_table.py --chain_table_type CR --node_id_begin 1001 --node_id_end 1005 \
    --num_nodes_per_host 1 --num_disks_per_node 16 --num_targets_per_disk 6 \
    --incidence_matrix_path "output/demo/DataPlacementModel-CR-v_5-b_10-r_6-k_3-λ_3-lb_1-ub_0/incidence_matrix.pickle" \
    --output_path "output/demo/DataPlacementModel-CR-v_5-b_10-r_6-k_3-λ_3-lb_1-ub_0/1001-1005"
Generated 160 CR chains for 1 columns of 5 nodes each
  total 5 nodes, 5 physical hosts
  host_stripe: 5 hosts, 1 column(s)/stripe
  chain_id  range: [10,001,001, 10,016,010]
  target_id range: [1,000,100,100,101, 1,000,100,501,606]

$ ls -1 "output/demo/DataPlacementModel-CR-v_5-b_10-r_6-k_3-λ_3-lb_1-ub_0/1001-1005"
create_target_cmd.txt
generated_chain_table.csv
generated_chains.csv
remove_target_cmd.txt
```

To visualize the 160 CR chains, reuse the same incidence matrix and cluster
settings. The visualizer regenerates the chains without reading the CSV files.

```bash
uv run python src/setup/visualize_chain_table.py --node_id_begin 1001 --node_id_end 1005 \
    --num_nodes_per_host 1 --num_disks_per_node 16 --cr_targets_per_disk 6 \
    --cr_matrix "output/demo/DataPlacementModel-CR-v_5-b_10-r_6-k_3-λ_3-lb_1-ub_0/incidence_matrix.pickle" \
    -o output/demo/chain_tables_cr_1001-1005.html
```

Open `output/demo/chain_tables_cr_1001-1005.html` in a browser. Click a node in the
cluster map to highlight its peers, or click a dot in the disk slot overview
to see how the chains span the five nodes at that disk index.

To apply the generated targets and chain table with `admin_cli`, run each command in `create_target_cmd.txt` in fail-fast mode, then upload the chains and table:

```bash
while IFS= read -r cmd; do
    admin_cli --cfg admin_cli.toml -- $cmd || exit 1
done < "output/demo/DataPlacementModel-CR-v_5-b_10-r_6-k_3-λ_3-lb_1-ub_0/1001-1005/create_target_cmd.txt"
admin_cli --cfg admin_cli.toml -- upload-chains \
    "output/demo/DataPlacementModel-CR-v_5-b_10-r_6-k_3-λ_3-lb_1-ub_0/1001-1005/generated_chains.csv"
admin_cli --cfg admin_cli.toml -- upload-chain-table 1 \
    "output/demo/DataPlacementModel-CR-v_5-b_10-r_6-k_3-λ_3-lb_1-ub_0/1001-1005/generated_chain_table.csv" --desc cr
```

### Add erasure coding (EC)

Keep CR table `1` and add **3+2 EC** on the same five hosts. Each EC group
stores three data fragments and two parity fragments, one per host. Add
five EC targets per SSD alongside the six CR targets. Use prefix `50` for
both EC chain and target IDs to keep them separate from CR prefix `10`.

```bash
uv run python src/model/data_placement.py -ql -relax -type EC --num_nodes 5 \
    --group_size 5 --num_targets_per_disk 5 --output_path output/demo

uv run python src/setup/gen_chain_table.py --chain_table_type EC --node_id_begin 1001 --node_id_end 1005 \
    --num_nodes_per_host 1 --num_disks_per_node 16 --num_targets_per_disk 5 \
    -cp 50 -tp 50 \
    --incidence_matrix_path "output/demo/DataPlacementModel-EC-v_5-b_5-r_5-k_5-λ_5-lb_1-ub_0/incidence_matrix.pickle" \
    --output_path "output/demo/DataPlacementModel-EC-v_5-b_5-r_5-k_5-λ_5-lb_1-ub_0/1001-1005"
```

The mapping pairs **two consecutive CR chains** with **five consecutive EC
chains** in table order. Both tables must have the same number of groups.

| Table | Chains | Chains per mapping group | Groups |
| --- | ---: | ---: | ---: |
| CR (1) | 160 | 2 | 80 |
| EC (2) | 400 | 5 | 80 |

To inspect both tables side by side, open `output/demo/chain_tables_ec_1001-1005.html`
after running the visualizer.

```bash
uv run python src/setup/visualize_chain_table.py --batch 1001-1005:10:50 \
    --num_nodes_per_host 1 --num_disks_per_node 16 \
    --cr_matrix "output/demo/DataPlacementModel-CR-v_5-b_10-r_6-k_3-λ_3-lb_1-ub_0/incidence_matrix.pickle" \
    --cr_targets_per_disk 6 \
    --ec_matrix "output/demo/DataPlacementModel-EC-v_5-b_5-r_5-k_5-λ_5-lb_1-ub_0/incidence_matrix.pickle" \
    --ec_targets_per_disk 5 -o output/demo/chain_tables_ec_1001-1005.html
```

Create only the new EC targets, upload their single-target chains and
register EC table `2`.

```bash
while IFS= read -r cmd; do
    admin_cli --cfg admin_cli.toml -- $cmd || exit 1
done < "output/demo/DataPlacementModel-EC-v_5-b_5-r_5-k_5-λ_5-lb_1-ub_0/1001-1005/create_target_cmd.txt"
admin_cli --cfg admin_cli.toml -- upload-chains \
    "output/demo/DataPlacementModel-EC-v_5-b_5-r_5-k_5-λ_5-lb_1-ub_0/1001-1005/generated_chains.csv" || exit 1
admin_cli --cfg admin_cli.toml -- upload-chain-table 2 \
    "output/demo/DataPlacementModel-EC-v_5-b_5-r_5-k_5-λ_5-lb_1-ub_0/1001-1005/generated_chain_table.csv" --desc ec
```

Wait for `admin_cli --cfg admin_cli.toml -- list-chains` to show all targets as
`SERVING-UPTODATE`. Then create mapping `1`. These commands assume both tables
are at version `1`. Use the versions returned by `upload-chain-table` if they differ.

```bash
admin_cli --cfg admin_cli.toml -- add-cr-ec-mapping \
    --cr-chain-table-id 1 --cr-chain-table-version 1 --cr-group-size 2 \
    --ec-chain-table-id 2 --ec-chain-table-version 1 \
    --data-fragments 3 --parity-fragments 2 1
admin_cli --cfg admin_cli.toml -- list-cr-ec-mapping
```

## Validating and diffing chain tables

Before uploading chains, run [`validate_chain_table.py`](src/setup/validate_chain_table.py)
against the CSVs produced by `gen_chain_table.py`. The tool checks CSV syntax,
ChainId/TargetId bounds (`CHAIN_ID_MAX = 2^31-1`, `TARGET_ID_MAX = 2^63-1`),
uniqueness, chain length, same-node fault-domain isolation, optional same-host
isolation (consecutive node IDs grouped by `--nodes-per-host`, matching
`gen_chain_table.py`'s `num_nodes_per_host`), chain-table references, and
node/disk target balance.

Target IDs use the same encoding as the generator:
`[prefix][node_id(6 digits)][disk(3 digits)][target_index(2 digits)]`.

```bash
uv run python src/setup/validate_chain_table.py validate \
    --chains "output/demo/DataPlacementModel-CR-v_5-b_10-r_6-k_3-λ_3-lb_1-ub_0/1001-1005/generated_chains.csv" \
    --chain-table "output/demo/DataPlacementModel-CR-v_5-b_10-r_6-k_3-λ_3-lb_1-ub_0/1001-1005/generated_chain_table.csv" \
    --nodes-per-host 1 \
    --expected-chain-length 3 \
    --max-node-imbalance 0
```

`--chain-table` is optional. When given, every `ChainId` in
`generated_chain_table.csv` must exist in `generated_chains.csv`; unreferenced
chains are reported as warnings. `--json` writes a structured report to stdout.
The command exits `0` when there are no errors and `1` otherwise.

Use `--nodes-per-host 2` (and `--node-id-begin` if node IDs do not start at the
minimum observed ID) when each physical host runs multiple storage nodes, so a
chain that places two targets on the same host is rejected.

After cluster expansion or placement regeneration, diff two `generated_chains.csv`
files to see added, removed, modified, and replica-reordered chains, plus
per-node target-count deltas:

```bash
uv run python src/setup/validate_chain_table.py diff \
    --old output/before/generated_chains.csv \
    --new output/after/generated_chains.csv
```

`--fail-on-changes` exits `1` if any chain was added, removed, or modified
(including replica reorder). `--json` emits the same summary counts
(`unchanged_chains`, `added_chains`, `removed_chains`, `modified_chains`,
`reordered_only_chains`, `targets_added`, `targets_removed`) with per-chain
details.

Both subcommands are also importable library functions (`validate_chain_table`,
`diff_chain_tables`, `decode_target_id`).

## More documentation

- [Choosing a placement solver](docs/solvers.md) covers solver options, automatic selection and solution ranking.
- [Chain table layout](docs/chain_table_layout.md) explains how chains are ordered and how to choose CR and EC ID prefixes.
- [Expanding the cluster](docs/cluster_expansion.md) shows how to add hosts while preserving existing chain IDs and chain order.
- [Durability analysis](docs/durability_analysis.md) describes how to estimate the annual probability of data loss due to independent disk failures.
