import argparse
import os.path
from collections import Counter, defaultdict, namedtuple
import pickle
import sys
from typing import Dict, List, Literal, Tuple


Target = namedtuple("Target", ["target_id", "node_id", "disk_index"])
Chain = namedtuple("Chain", ["chain_id", "target_list"])

CHAIN_ID_MAX = 2**31 - 1
TARGET_ID_MAX = 2**63 - 1

def calc_target_id(target_id_prefix: int, node_id: int, disk_index: int, target_index: int):
  # target_id structure: [prefix][node_id(6 digits)][disk(3 digits)][target_index(2 digits)]
  # The complete target_id must fit in a signed int64.
  return ((target_id_prefix * 1_000_000 + node_id) * 1_000 + (disk_index+1)) * 100 + (target_index+1)


def generate_chains_for_column(
    chain_table_type: Literal["EC", "CR"],
    node_id_list: List[int],
    node_to_host: Dict[int, int],
    num_disks_per_node: int,
    num_targets_per_disk: int,
    target_id_prefix: int,
    chain_id_prefix: int,
    incidence_matrix: Dict[Tuple[int, int], bool],
):
  """Generate chains for a single group of N nodes using the given incidence matrix.

  node_id_list must already be interleaved by the caller.
  Validates that no chain has multiple targets on the same physical host
  using the node_to_host mapping (node_id -> host_index).
  """
  assert 0 < num_disks_per_node < 1000, "num_disks_per_node must be in [1, 999]"
  assert 0 < num_targets_per_disk < 100, "num_targets_per_disk must be in [1, 99]"
  assert target_id_prefix >= 0, "target_id_prefix must be nonnegative"
  assert chain_id_prefix >= 0, "chain_id_prefix must be nonnegative"
  num_nodes = len(node_id_list)
  nodes, groups = zip(*sorted(incidence_matrix.keys()))
  group_sizes = list(Counter(groups).values())
  group_size = group_sizes[0]
  assert max(nodes) == num_nodes, f"{max(nodes)=} != {num_nodes=}"
  assert all(s == group_size for s in group_sizes[1:]), f"not all group sizes the same: {group_sizes}"
  assert len(incidence_matrix) % group_size == 0, f"{len(incidence_matrix)=} % {group_size=} != 0"
  assert len(incidence_matrix) == num_nodes * num_targets_per_disk, f"{len(incidence_matrix)=} != {num_nodes=} * {num_targets_per_disk=}"

  # target_pos below slices the sorted group IDs into fixed-width rows.
  # Checking only the total would let one node's entries spill into the next.
  row_sizes = Counter(nodes)
  for node in range(1, num_nodes + 1):
    if row_sizes[node] != num_targets_per_disk:
      raise ValueError(f"incidence matrix node {node} has {row_sizes[node]} targets per disk, "
                       f"expected {num_targets_per_disk}")

  chain_target_list: Dict[int, List[Target]] = defaultdict(list)

  for disk_index in range(num_disks_per_node):
    group_target_list: Dict[int, List[Target]] = defaultdict(list)

    for node_idx, node_id in enumerate(node_id_list):
      for target_index in range(num_targets_per_disk):
        target_id = calc_target_id(target_id_prefix, node_id, disk_index, target_index)
        assert target_id <= TARGET_ID_MAX, f"target_id {target_id} exceeds max value ({TARGET_ID_MAX})"

        target_pos = node_idx * num_targets_per_disk + target_index
        group_idx = groups[target_pos]

        target = Target(target_id, node_id, disk_index)
        group_target_list[group_idx].append(target)

    assert all(len(target_ids) == group_size for target_ids in group_target_list.values())
    assert num_nodes * num_targets_per_disk == len(group_target_list) * group_size

    for group_idx, targets in group_target_list.items():
      host_ids = [node_to_host[t.node_id] for t in targets]
      assert len(host_ids) == len(set(host_ids)), \
        f"group {group_idx} has multiple targets on the same host: " \
        f"{[(t.node_id, node_to_host[t.node_id]) for t in targets]}"

    # convert group_target_list to chain_target_list based on chain_table_type
    if chain_table_type == "EC":
      # each slot in the group corresponds to one chain
      target_generator = enumerate(
        ([target]
         for _, target_list in sorted(group_target_list.items())
         for target in target_list),
        start=1)
    else:
      # each group corresponds to one chain
      target_generator = group_target_list.items()

    for chain_idx, targets in target_generator:
      assert 1 <= chain_idx < 1000, f"chain_idx {chain_idx} must be in [1, 999]"
      chain_id = (chain_id_prefix * 1_000 + (disk_index+1)) * 1_000 + chain_idx
      assert chain_id <= CHAIN_ID_MAX, f"chain_id {chain_id} exceeds int32 max value ({CHAIN_ID_MAX})"
      chain_target_list[chain_id] = targets

  global_target_list = [target for targets in chain_target_list.values() for target in targets]
  num_targets_on_node = list(Counter(target.node_id for target in global_target_list).values())
  num_targets_on_disk = list(Counter((target.node_id, target.disk_index) for target in global_target_list).values())
  assert len(global_target_list) == len(set(global_target_list)) == num_nodes * num_disks_per_node * num_targets_per_disk
  assert all(x == num_targets_on_node[0] for x in num_targets_on_node[1:])
  assert all(x == num_targets_on_disk[0] for x in num_targets_on_disk[1:])

  # Group chains by disk_index (chain_ids sorted within each disk).
  chains_by_disk: Dict[int, List[Chain]] = defaultdict(list)
  for chain_id, target_list in sorted(chain_target_list.items()):
    chains_by_disk[target_list[0].disk_index].append(Chain(chain_id, target_list))
  return chains_by_disk


def generate_chains(
    chain_table_type: Literal["EC", "CR"],
    node_id_list: List[int],
    num_nodes_per_host: int,
    num_disks_per_node: int,
    num_targets_per_disk: int,
    target_id_prefix: int,
    chain_id_prefix: int,
    incidence_matrix: Dict[Tuple[int, int], bool],
    host_stripe: int = -1,
    **kwargs):
  """
  Generate chain tables from an incidence matrix.

  The incidence matrix defines a placement pattern for N nodes.
  If len(node_id_list) is a multiple of N, the same pattern is
  replicated across each group of N nodes with incremented prefixes
  (target_id_prefix and chain_id_prefix increment by 1 per group).

  host_stripe is measured in physical HOSTS and must be a multiple of the
  incidence-matrix node count N. Within each stripe, nodes are interleaved so
  that consecutive abstract positions map to different physical hosts (the
  num_nodes_per_host NUMA nodes of a host occupy the same slot across the
  stripe), preventing any chain from having multiple targets on the same host.
  Striping in whole hosts keeps each stripe a self-contained block, so the
  column->node assignment is append-only under cluster expansion: adding hosts
  appends new stripes without disturbing existing columns (and thus chain_ids).

  Example (num_nodes_per_host=2, host_stripe=2 hosts, matrix N=2 -> 1 host-block/stripe):
    sorted:  [H0N0, H0N1, H1N0, H1N1, H2N0, H2N1, H3N0, H3N1]
    ->       [H0N0, H1N0, H0N1, H1N1, H2N0, H3N0, H2N1, H3N1]
             |------- stripe 0 -------|------- stripe 1 -------|

  Example:
    # incidence_matrix solved for 5 nodes, 50 nodes, 2 nodes per host
    uv run python src/setup/gen_chain_table.py -type CR \\
      -b 10015 -e 10064 -d 20 -r 6 -n 2 -tp 10 -cp 10 \\
      -mat output/.../incidence_matrix.pickle
  """
  node_id_list = sorted(node_id_list)
  num_nodes_total = len(node_id_list)
  assert num_nodes_total % num_nodes_per_host == 0, \
    f"{num_nodes_total=} is not divisible by {num_nodes_per_host=}"

  # Build host mapping from original sorted order (before interleaving)
  node_to_host = {nid: idx // num_nodes_per_host for idx, nid in enumerate(node_id_list)}
  num_hosts = num_nodes_total // num_nodes_per_host

  nodes_in_matrix, _ = zip(*sorted(incidence_matrix.keys()))
  num_nodes_in_matrix = max(nodes_in_matrix)
  assert num_nodes_total % num_nodes_in_matrix == 0, \
    f"{num_nodes_total=} is not a multiple of the incidence matrix size {num_nodes_in_matrix=}"
  assert num_hosts % num_nodes_in_matrix == 0, \
    f"{num_hosts=} (hosts) is not divisible by {num_nodes_in_matrix=} (nodes per incidence matrix group)"

  if host_stripe is None or host_stripe < 0:
    host_stripe = num_nodes_in_matrix
  assert host_stripe % num_nodes_in_matrix == 0, \
    f"{host_stripe=} is not a multiple of the incidence matrix size {num_nodes_in_matrix=}"
  assert num_hosts % host_stripe == 0, \
    f"{num_hosts=} is not divisible by {host_stripe=}"

  num_stripes = num_hosts // host_stripe
  num_columns = num_nodes_total // num_nodes_in_matrix
  host_blocks_per_stripe = host_stripe // num_nodes_in_matrix
  columns_per_stripe = host_blocks_per_stripe * num_nodes_per_host

  # nodes_by_stripe[stripe][col_in_stripe] = the num_nodes_in_matrix node ids of one column.
  # Iterate stripes, then NUMA slot, then host blocks of num_nodes_in_matrix hosts; the inner
  # list is one column (distinct hosts -> host isolation). Each stripe is a self-contained
  # block of whole hosts, so the column->node assignment is append-only under cluster expansion.
  nodes_by_stripe = [
    [
      [node_id_list[(stripe_idx * host_stripe + block * num_nodes_in_matrix + host_in_block) * num_nodes_per_host + slot]
       for host_in_block in range(num_nodes_in_matrix)]
      for slot in range(num_nodes_per_host)
      for block in range(host_blocks_per_stripe)
    ]
    for stripe_idx in range(num_stripes)
  ]

  chains_by_stripe = []
  for stripe_idx, stripe_columns in enumerate(nodes_by_stripe):
    stripe_chains = []
    for col_in_stripe, column in enumerate(stripe_columns):
      col_idx = stripe_idx * columns_per_stripe + col_in_stripe
      stripe_chains.append(generate_chains_for_column(
        chain_table_type=chain_table_type,
        node_id_list=column,
        node_to_host=node_to_host,
        num_disks_per_node=num_disks_per_node,
        num_targets_per_disk=num_targets_per_disk,
        target_id_prefix=target_id_prefix + col_idx,
        chain_id_prefix=chain_id_prefix + col_idx,
        incidence_matrix=incidence_matrix,
      ))
    chains_by_stripe.append(stripe_chains)

  # Emit chains in stripe -> disk -> column order.
  all_chains = [
    chain
    for stripe_chains in chains_by_stripe
    for disk_index in range(num_disks_per_node)
    for chains_by_disk in stripe_chains
    for chain in chains_by_disk[disk_index]
  ]

  all_chain_ids = [c.chain_id for c in all_chains]
  all_target_ids = [t.target_id for c in all_chains for t in c.target_list]
  print(f"Generated {len(all_chains):,} {chain_table_type} chains for "
        f"{num_columns:,} columns of {num_nodes_in_matrix:,} nodes each")
  print(f"  total {num_nodes_total:,} nodes, {num_hosts:,} physical hosts")
  print(f"  host_stripe: {host_stripe:,} hosts, {columns_per_stripe:,} column(s)/stripe")
  print(f"  chain_id  range: [{min(all_chain_ids):,}, {max(all_chain_ids):,}]")
  print(f"  target_id range: [{min(all_target_ids):,}, {max(all_target_ids):,}]")
  return all_chains


def resolve_node_id_list(node_id_begin: int, node_id_end: int, node_id_list: List[int]) -> List[int]:
  """Return the node id list from either a [begin, end] range or an explicit list, validated."""
  if node_id_begin >= 0 and node_id_end >= 0:
    assert node_id_begin <= node_id_end, "node_id_begin exceeds node_id_end"
    assert node_id_end < 1_000_000
    assert node_id_begin < 1_000_000
    node_id_list = list(range(node_id_begin, node_id_end + 1))
  else:
    assert node_id_list, "list of node ids is empty"

  assert all(0 <= nid < 1_000_000 for nid in node_id_list), \
    "node ids must be in [0, 1_000_000)"
  assert len(node_id_list) == len(set(node_id_list)), "node ids must be unique"
  return node_id_list


def main():
  parser = argparse.ArgumentParser(description="Generate 3FS chain tables and target commands")
  parser.add_argument("-type", "--chain_table_type",  type=str, required=True, choices=["EC", "CR"], help="CR - Chain Replication; EC - Erasure Coding")
  parser.add_argument("-b", "--node_id_begin", type=int, default=-1, help="The first node id")
  parser.add_argument("-e", "--node_id_end", type=int, default=-1, help="The last node id (inclusive)")
  parser.add_argument("-l", "--node_id_list", type=int, nargs="+", help="The list of node ids")
  parser.add_argument("-n", "--num_nodes_per_host", type=int, required=True, help="Number of storage nodes on each physical host")
  parser.add_argument("-d", "--num_disks_per_node", type=int, required=True, help="Number of disk on each storage node")
  parser.add_argument("-r", "--num_targets_per_disk", type=int, required=True, help="Number of storage targets on each disk")
  parser.add_argument("-tp", "--target_id_prefix", type=int, default=10, help="Prefix of generated target id")
  parser.add_argument("-cp", "--chain_id_prefix", type=int, default=10, help="Prefix of generated chain id")
  parser.add_argument("-hs", "--host_stripe", type=int, default=-1, help="Stripe size in hosts for chain emission order; a multiple of the incidence-matrix node count, default = matrix node count")
  parser.add_argument("-mat", "--incidence_matrix_path",  type=str, required=True, help="Incidence matrix generated by data placement model")
  parser.add_argument("-o", "--output_path", default="output", help="Path of output files")
  args = parser.parse_args()

  with open(args.incidence_matrix_path, "rb") as fin:
    incidence_matrix = pickle.load(fin)
  assert len(incidence_matrix) < 1_00_000

  if args.node_id_list is not None:
    if args.node_id_begin >= 0 or args.node_id_end >= 0:
      parser.error("use either --node_id_list or --node_id_begin and --node_id_end")
  elif not 0 <= args.node_id_begin <= args.node_id_end < 1_000_000:
    parser.error("provide a node list or inclusive range within 0..999999")
  if not 1 <= args.num_disks_per_node < 1000 or not 1 <= args.num_targets_per_disk < 100:
    parser.error("expected 1 to 999 disks per node and 1 to 99 targets per disk")
  args.node_id_list = resolve_node_id_list(args.node_id_begin, args.node_id_end, args.node_id_list)

  try:
    chain_list = generate_chains(**vars(args), incidence_matrix=incidence_matrix)
  except ValueError as error:
    parser.error(str(error))

  os.makedirs(args.output_path, exist_ok=True)

  with open(os.path.join(args.output_path, "generated_chains.csv"), "w") as fout:
    num_targets = len(chain_list[0].target_list)
    print(",".join(["ChainId"] + ["TargetId"] * num_targets), file=fout)
    for chain in chain_list:
      print(f"{chain.chain_id},{','.join(str(target.target_id) for target in chain.target_list)}", file=fout)

  with open(os.path.join(args.output_path, "generated_chain_table.csv"), "w") as fout:
    print("ChainId", file=fout)
    for chain in chain_list:
      print(f"{chain.chain_id}", file=fout)

  with open(os.path.join(args.output_path, "create_target_cmd.txt"), "w") as fout:
    for chain in chain_list:
      for target in chain.target_list:
        print(f"create-target --node-id {target.node_id} --disk-index {target.disk_index} --target-id {target.target_id} --chain-id {chain.chain_id}", file=fout)

  with open(os.path.join(args.output_path, "remove_target_cmd.txt"), "w") as fout:
    for chain in chain_list:
      for target in chain.target_list:
        print(f"offline-target --node-id {target.node_id} --target-id {target.target_id}", file=fout)
        print(f"remove-target --node-id {target.node_id} --target-id {target.target_id}", file=fout)


if __name__ == "__main__":
  main()
