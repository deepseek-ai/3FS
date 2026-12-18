# Choosing a placement solver

For 3FS placement, start with `tabu`. Use `tabuSW` when you need switch-level
fault tolerance. To let the program choose, use [`-solver auto`](#automatic-selection).

Use `-solver NAME` or `--solver NAME` with `src/model/data_placement.py`.
The default is `cbc`. Existing commands using `-pyomo` or `--pyomo_solver` still work.
See the [README](../README.md) for basic usage.

| Solver | When to choose | Main advantage |
| --- | --- | --- |
| `tabu` | General CR or EC placement, especially symmetric EC (`r = k`) | Balances peer traffic and tries a cyclic difference set for symmetric EC |
| `tabuV2` | Asymmetric layouts (`r ≠ k`) where `tabu` struggles | Focuses on rare extreme traffic values |
| `tabuSW` | Groups must tolerate a switch failure | Caps the number of nodes from each switch in every group |
| `blocksdesign` | Benchmarking or comparing statistical design efficiency | Provides an independent design using R |
| Pyomo (`cbc`, `appsi_highs`, `scip`) | Integer programming, especially for layouts with unused targets | CBC and HiGHS solve the linearized model. SCIP can solve the nonlinear model directly |

We used AI assistance to implement the tabu solvers and integrate the R package `blocksdesign`.

The heuristics search for placements in C++ or R. Python validates the results
with the Pyomo model. SCIP requires a separate `scip` executable on `PATH`.

## Automatic selection

With `-solver auto`, the program derives `r` if you omit it, then follows
the first matching rule below.

The **group size** (`-k`) is the number of nodes in one chain or EC group.
For CR, count all replicas (3-way replication means `-k 3`). For EC, add
data and parity fragments (4 data + 2 parity means `-k 6`).

> **Note:** `auto` requires every target to belong to exactly one group
> (`v` nodes × `r` targets per disk = `b` groups × `k` nodes per group).
> Use `cbc` if some targets must remain unused.

```text
Need switch-level fault tolerance?
├── Yes → tabuSW (set --switch-sizes and --EC-tolerance)
└── No
    ├── EC and r = k → tabu
    └── Otherwise
        ├── One thread (-j 1) → tabu
        └── Two or more threads → run tabu and tabuV2 in parallel
                                  and keep the better placement
```

If you supply `--switch-sizes`, you must also set `--EC-tolerance`. A failed
switch-aware search never falls back to a flat placement.

```bash
uv run python src/model/data_placement.py -solver auto -type EC \
    -v 25 -k 10 -r 8 -j 2 -T 30

uv run python src/model/data_placement.py -solver auto -type EC \
    -v 25 -k 10 -r 8 --switch-sizes 5,5,5,5,5 --EC-tolerance 2 -T 30
```

For flat layouts, each C++ search gets the same per-attempt budget, initially
`min(-t, -T)` seconds. Automatic selection skips parallel relaxation windows
(`-par`). The symmetric EC cyclic search runs separately and can finish the
solve early if its spread is at most one. Switch searches use `-T` seconds.

## How solutions are ranked

Peer traffic counts how many groups each pair of nodes shares, including zero.
Compare feasible placements in order and stop at the first difference.

1. **Lowest peak** (`max_peer_traffic`) reduces the worst-case recovery load on any peer.
2. **Smallest spread** (`lambda_range`, maximum minus minimum) balances work across peers.
3. **Lowest variance** favors more even traffic when both extremes tie.

On an exact tie, `auto` prefers `tabu` over `tabuV2`.

The parallel search logs both scores and saves only the winner. If one
search times out or returns an invalid matrix, the other can still win.
Use `-solver blocksdesign` explicitly to compare against R.

## Heuristic tabu solvers

For asymmetric-BIBD instances where MIP is too slow, select one of three
tabu-search variants. Their C++ binaries live under `build/` and compile
automatically from `src/cpp/` on first use.

| Solver     | C++ binary                                    | Topology     | Notes                                                                       |
| ---------- | --------------------------------------------- | ------------ | --------------------------------------------------------------------------- |
| `tabu`     | `build/asymmetric_bibd_tabu`                  | flat         | Endpoint-weighted `dev2` tie-break; Nguyen-style interchange + repair moves |
| `tabuV2`   | `build/asymmetric_bibd_tabu_v2`               | flat         | Sparsity-weighted focus + soft-anchor `dev2`; sampling and scoring aligned  |
| `tabuSW`   | `build/asymmetric_bibd_tabu_sw_unbalanced`    | switch-aware | Heterogeneous per-switch sizes; needs `--switch-sizes` and `--EC-tolerance` |

`tabuSW` requires `--switch-sizes v_1,v_2,...,v_S` (S > 1); the other two are
for the non-switch (flat) layout. `--num-switches` is a deprecated alias for
`--switch-sizes`.

Examples:

```bash
# tabu — flat CR layout
uv run python src/model/data_placement.py -solver tabu -type CR \
    -v 25 --replication_factor 3 --num_targets_per_disk 6 \
    -relax --max_timelimit 30

# tabuV2 — flat EC layout, use when tabu converges slowly
uv run python src/model/data_placement.py -solver tabuV2 -type EC \
    -v 25 -k 11 -r 11 -relax --max_timelimit 60

# tabuSW — switch topology
uv run python src/model/data_placement.py -solver tabuSW -type EC \
    -v 25 -k 10 -r 8 --switch-sizes 5,5,5,5,5 --EC-tolerance 2 --max_timelimit 30
```

Common options used by all three:

- `-type CR|EC` — Chain Replication or Erasure Coding
- `-v` / `-k` / `-r` — BIBD `(v, k, r)`; `k` maps to `--replication_factor` for CR or `--group_size` for EC
- `-relax` — auto-widen `(lb, ub)` to whatever the heuristic actually achieves
- `--max_timelimit N` — wall-clock budget (seconds) handed to the tabu binary

## Optional: `blocksdesign` heuristic solver

`-solver blocksdesign` calls R's `blocksdesign::blocks()` through
[`blocksdesign_r.py`](../src/model/blocksdesign_r.py). Only this solver requires R.

### Install R and blocksdesign

Run these commands from `deploy/data_placement` as your normal user. `uv run`
prepares the Python environment and launches the installer. The installer
gets R and its packages from CRAN. You can also invoke it directly with Bash.

```bash
uv run bash scripts/install_r_deps.sh
uv run bash scripts/install_r_deps.sh --check
```

The installer and solver look for `Rscript` in the same order.

1. The executable specified by `RSCRIPT`, if set. Use `export RSCRIPT=/path/to/Rscript`
   before running both commands and the solver to select a specific installation.
2. `Rscript` on `PATH`, including R installed by a system package manager.
3. `~/.local/share/data_placement/R/bin/Rscript`. If missing, the installer
   downloads [R 4.5.3 from CRAN](https://cran.r-project.org/src/base/R-4/),
   verifies its SHA-256 checksum and builds it there without sudo.

The script installs `blocksdesign` and its dependencies from CRAN into R's
personal library. It skips installation if the package already loads.
`--check` only verifies the selected installation.

On Debian or Ubuntu, you can skip the R source build by installing system R
and the C++ build tools first.

```bash
sudo apt-get install r-base-dev build-essential
```

For the user-local source build, the following packages provide the build
tools and headers on Debian or Ubuntu. Skip this step if they are already installed.

```bash
sudo apt-get install build-essential gfortran curl ca-certificates \
    libcurl4-openssl-dev libpcre2-dev zlib1g-dev libbz2-dev liblzma-dev
```

Set `CRAN_REPO` to use a different CRAN mirror or `R_BUILD_JOBS` to change the
number of parallel R build jobs (default 8).
