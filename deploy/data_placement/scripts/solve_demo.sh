#!/usr/bin/env bash
# Generate the five-node CR and 3+2 EC example without applying it to a cluster.
set -euo pipefail
cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.."

if (( $# > 1 )) || [[ $# == 1 && $1 != --force ]]; then
    echo "Usage: $0 [--force]" >&2
    exit 2
fi
force=${1:-}

out=output/demo
mkdir -p "$out"
exec > >(tee output/solve_demo.log) 2>&1

# The placement logger appends by default. Start fresh on a forced run.
if [[ $force == --force ]]; then
    : > "$out/data_placement.log"
fi

first=1001
last=1005
range="$first-$last"
cluster=(--node_id_begin "$first" --node_id_end "$last" --num_nodes_per_host 1 --num_disks_per_node 16)
cr_model="$out/DataPlacementModel-CR-v_5-b_10-r_6-k_3-λ_3-lb_1-ub_0"
ec_model="$out/DataPlacementModel-EC-v_5-b_5-r_5-k_5-λ_5-lb_1-ub_0"
cr_matrix="$cr_model/incidence_matrix.pickle"
ec_matrix="$ec_model/incidence_matrix.pickle"
cr_dir="$cr_model/$range"
ec_dir="$ec_model/$range"

if [[ $force == --force || ! -s "$cr_matrix" ]]; then
    uv run --locked python src/model/data_placement.py -ql -relax -type CR \
        --num_nodes 5 --replication_factor 3 --num_targets_per_disk 6 \
        --init_timelimit 600 --output_path "$out"
fi
if [[ $force == --force || ! -s "$ec_matrix" ]]; then
    uv run --locked python src/model/data_placement.py -ql -relax -type EC \
        --num_nodes 5 --group_size 5 --num_targets_per_disk 5 --output_path "$out"
fi

uv run --locked python src/setup/gen_chain_table.py "${cluster[@]}" \
    --chain_table_type CR --num_targets_per_disk 6 -cp 10 -tp 10 \
    --incidence_matrix_path "$cr_matrix" --output_path "$cr_dir"
uv run --locked python src/setup/gen_chain_table.py "${cluster[@]}" \
    --chain_table_type EC --num_targets_per_disk 5 -cp 50 -tp 50 \
    --incidence_matrix_path "$ec_matrix" --output_path "$ec_dir"

# Each of the 80 mapping groups pairs two CR chains with five EC chains.
cr_count=$(awk 'END {print NR - 1}' "$cr_dir/generated_chain_table.csv")
ec_count=$(awk 'END {print NR - 1}' "$ec_dir/generated_chain_table.csv")
if (( cr_count != 160 || ec_count != 400 )); then
    echo "Expected 160 CR and 400 EC chains, got $cr_count CR and $ec_count EC" >&2
    exit 1
fi

cr_options=(--cr_matrix "$cr_matrix" --cr_targets_per_disk 6 --cr_target_id_prefix 10)
uv run --locked python src/setup/visualize_chain_table.py "${cluster[@]}" "${cr_options[@]}" \
    --output "$out/chain_tables_cr_$range.html"
uv run --locked python src/setup/visualize_chain_table.py "${cluster[@]}" "${cr_options[@]}" \
    --ec_matrix "$ec_matrix" --ec_targets_per_disk 5 --ec_target_id_prefix 50 \
    --output "$out/chain_tables_ec_$range.html"
