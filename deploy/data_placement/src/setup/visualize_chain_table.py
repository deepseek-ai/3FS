"""Interactive Plotly visualization of CR / EC chain tables built by generate_chains().

Regenerates the chain tables with the same inputs as gen_chain_table.py and writes
one self-contained HTML page (plotly.js inlined). CR chains hold metadata and EC
groups hold payload; both tables are emitted stripe -> disk -> column, so disk slot
k = (stripe k // num_disks, disk k % num_disks) is one contiguous run in each table,
and with the same host_stripe the k-th CR run and the k-th EC run cover the same
disks. The page shows:

  1. Cluster map       - every node, by stripe x NUMA slot x host; the selected node,
                         its CR column (chain peers) and its EC column (group peers).
  2. Disk slots        - every target of both tables by chain-table position, scaled so
                         one disk slot has the same width in each table.
  3. Disk slot detail  - the selected slot's CR chains and EC groups side by side on the
                         slot's disks (shared rows = same physical disk).
  4. Column detail     - the chains of the selected node's CR column and EC column on
                         one disk index, with a table view.

A cluster grown by capacity upgrades is described with one --batch per deployment, in
order: NODES:CR_PREFIX[:EC_PREFIX] (NODES = comma-separated ids or ranges; the prefix is
used for both target and chain ids). Each batch is generated
on its own and the tables are concatenated, which reproduces the deployed chain tables
even when a later batch has smaller node ids than an earlier one. Without --batch, the
--node_id_* and --{cr,ec}_*_prefix options describe a single batch.
"""
import argparse
from collections import Counter, namedtuple
import html
import json
import os
from pathlib import Path
import pickle
from typing import Dict, List, Optional, Tuple

import plotly.offline

try:
  from src.setup.gen_chain_table import Chain, generate_chains, resolve_node_id_list
except ModuleNotFoundError:  # run as `uv run python src/setup/visualize_chain_table.py`
  from gen_chain_table import Chain, generate_chains, resolve_node_id_list


TEMPLATE_PATH = Path(__file__).with_name("chain_table_viz_template.html")
TABLE_TYPES = ("CR", "EC")

# One deployment of nodes: sorted node ids and {table type: (target_id_prefix, chain_id_prefix)}.
Batch = namedtuple("Batch", ["node_ids", "prefixes"])


def parse_node_spec(spec: str) -> List[int]:
  """'10081-10480,15001-15080' -> sorted node ids."""
  node_ids = []
  for item in spec.split(","):
    lo, separator, hi = item.strip().partition("-")
    try:
      first = int(lo)
      last = int(hi) if separator else first
    except ValueError:
      raise ValueError(f"invalid node range {item!r}") from None
    if not 0 <= first <= last < 1_000_000:
      raise ValueError(f"invalid node range {item!r}: expected 0 <= first <= last < 1000000")
    node_ids.extend(range(first, last + 1))
  return sorted(resolve_node_id_list(-1, -1, node_ids))


def parse_batch(spec: str, table_types: List[str]) -> Batch:
  """'NODES:CR_PREFIX[:EC_PREFIX]' -> Batch; a prefix is required for every table in table_types."""
  nodes, *prefixes = spec.split(":")
  assert len(prefixes) <= len(TABLE_TYPES), f"--batch {spec}: expected NODES:CR_PREFIX[:EC_PREFIX]"
  given = {t: int(p) for t, p in zip(TABLE_TYPES, prefixes) if p.strip()}
  missing = [t for t in table_types if t not in given]
  assert not missing, f"--batch {spec}: missing {'/'.join(missing)} prefix (format NODES:CR_PREFIX:EC_PREFIX)"
  return Batch(parse_node_spec(nodes), {t: (given[t], given[t]) for t in table_types})


def node_ranges_label(node_ids: List[int]) -> str:
  """[1, 2, 3, 7, 8] -> '1–3, 7–8'."""
  ids, runs = sorted(node_ids), []
  for nid in ids:
    if runs and nid == runs[-1][1] + 1:
      runs[-1][1] = nid
    else:
      runs.append([nid, nid])
  return ", ".join(f"{a}–{b}" if a != b else str(a) for a, b in runs)


def generate_cluster_chains(chain_table_type: str, batches: List[Batch], **kwargs) -> List[Chain]:
  """Generate each batch's chains with its own nodes and prefixes, concatenated in deployment order."""
  chains = []
  for batch in batches:
    target_id_prefix, chain_id_prefix = batch.prefixes[chain_table_type]
    chains.extend(generate_chains(chain_table_type=chain_table_type, node_id_list=batch.node_ids,
                                  target_id_prefix=target_id_prefix, chain_id_prefix=chain_id_prefix, **kwargs))
  chain_ids = [c.chain_id for c in chains]
  target_ids = [t.target_id for c in chains for t in c.target_list]
  assert len(set(chain_ids)) == len(chain_ids), f"{chain_table_type}: batches produce duplicate chain ids (overlapping prefixes?)"
  assert len(set(target_ids)) == len(target_ids), f"{chain_table_type}: batches produce duplicate target ids"
  return chains


def _matrix_shape(incidence_matrix: Dict[Tuple[int, int], bool]) -> Tuple[int, int]:
  """Return (number of nodes N, group size) of an incidence matrix."""
  nodes, groups = zip(*incidence_matrix.keys())
  group_sizes = set(Counter(groups).values())
  assert len(group_sizes) == 1, f"not all group sizes the same: {group_sizes}"
  return max(nodes), group_sizes.pop()


def build_table_data(
    chain_table_type: str,
    chains: List[Chain],
    node_order: List[int],
    num_nodes_per_host: int,
    num_disks_per_node: int,
    host_stripe: int,
    incidence_matrix: Dict[Tuple[int, int], bool],
) -> dict:
  """Flatten one chain table (in emission order) into compact JSON-able arrays.

  node_order is the cluster node order: each batch's node ids sorted, batches in deployment
  order (a single batch is just the sorted ids). Positions in it define hosts (pos // nph) and
  stripes. Columns are recovered from the chain_id prefix (chain_id // 1e6) in emission order;
  stripe / block / NUMA slot are derived from the column's node positions and asserted.
  """
  node_pos = {nid: i for i, nid in enumerate(node_order)}
  num_nodes = len(node_order)
  assert len(node_pos) == num_nodes, "duplicate node ids"
  matrix_nodes, group_size = _matrix_shape(incidence_matrix)
  if host_stripe is None or host_stripe < 0:  # same default as generate_chains()
    host_stripe = matrix_nodes
  num_hosts = num_nodes // num_nodes_per_host
  num_columns = num_nodes // matrix_nodes

  chain_ids, chain_cols, chain_disks, chain_groups = [], [], [], []
  target_nodes, target_ids = [], []
  column_nodes = [set() for _ in range(num_columns)]
  column_ids: Dict[int, int] = {}  # chain id prefix -> column index, in emission order
  targets_per_chain = len(chains[0].target_list)

  for chain in chains:
    col = column_ids.setdefault(chain.chain_id // 1_000_000, len(column_ids))
    disk = chain.target_list[0].disk_index
    chain_idx = chain.chain_id % 1_000
    assert 0 <= col < num_columns, f"chain {chain.chain_id}: column {col} out of range"
    assert (chain.chain_id // 1_000) % 1_000 == disk + 1, f"chain {chain.chain_id}: disk mismatch"
    assert len(chain.target_list) == targets_per_chain
    chain_ids.append(chain.chain_id)
    chain_cols.append(col)
    chain_disks.append(disk)
    # CR: one chain per matrix group. EC: group g owns chain_idx (g-1)*k+1 .. g*k.
    chain_groups.append(chain_idx if chain_table_type == "CR" else (chain_idx - 1) // group_size + 1)
    for target in chain.target_list:
      assert target.disk_index == disk
      pos = node_pos[target.node_id]
      column_nodes[col].add(pos)
      target_nodes.append(pos)
      target_ids.append(str(target.target_id))  # int64 ids exceed JS safe integers

  columns = []
  column_prefix = {col: prefix for prefix, col in column_ids.items()}
  node_col = [-1] * num_nodes
  for col, nodes in enumerate(column_nodes):
    nodes = sorted(nodes)  # sorted node position == incidence-matrix node order
    assert len(nodes) == matrix_nodes, f"column {col} has {len(nodes)} nodes, expected {matrix_nodes}"
    hosts = [p // num_nodes_per_host for p in nodes]
    slots = {p % num_nodes_per_host for p in nodes}
    stripes = {h // host_stripe for h in hosts}
    blocks = {(h % host_stripe) // matrix_nodes for h in hosts}
    assert len(set(hosts)) == len(hosts), f"column {col} has two nodes on one host"
    assert len(slots) == len(stripes) == len(blocks) == 1, f"column {col} spans slots/stripes/blocks"
    columns.append(dict(id=column_prefix[col], stripe=stripes.pop(), block=blocks.pop(),
                        slot=slots.pop(), nodes=nodes))
    for p in nodes:
      node_col[p] = col
  assert all(c >= 0 for c in node_col), "some nodes are not in any column"

  # Disk slot k = (stripe k // num_disks, disk k % num_disks): the stripe's nodes on one disk index.
  # Emission order is stripe -> disk -> column, so each slot is one contiguous run of slot_block chains.
  num_stripes = num_hosts // host_stripe
  num_slots = num_stripes * num_disks_per_node
  assert len(chains) % num_slots == 0, f"{len(chains)=} is not a multiple of {num_slots=}"
  slot_block = len(chains) // num_slots
  for i, (col, disk) in enumerate(zip(chain_cols, chain_disks)):
    slot = i // slot_block
    assert (columns[col]["stripe"], disk) == divmod(slot, num_disks_per_node), \
      f"chain {chain_ids[i]} at position {i} is outside disk slot {slot}"

  return dict(
    type=chain_table_type,
    role={"CR": "metadata", "EC": "payload"}[chain_table_type],
    matrixNodes=matrix_nodes,
    groupSize=group_size,
    targetsPerChain=targets_per_chain,
    hostStripe=host_stripe,
    numStripes=num_stripes,
    slotBlock=slot_block,
    numDisks=num_disks_per_node,
    columns=columns,
    nodeCol=node_col,
    chains=dict(id=chain_ids, col=chain_cols, disk=chain_disks, group=chain_groups,
                node=target_nodes, tid=target_ids),
  )


def _slot_targets(table: dict, slot: int) -> set:
  """(node position, disk) pairs covered by one disk slot's contiguous chain run."""
  k, block, ch = table["targetsPerChain"], table["slotBlock"], table["chains"]
  return {(ch["node"][j], ch["disk"][j // k]) for j in range(slot * block * k, (slot + 1) * block * k)}


def check_alignment(tables: List[dict]) -> Tuple[bool, str]:
  """Whether every table maps disk slot k onto the same (node, disk) set (CR metadata <-> EC payload)."""
  if len(tables) < 2:
    return False, "only one chain table"
  ref = tables[0]
  for t in tables[1:]:
    if (t["hostStripe"], t["numStripes"]) != (ref["hostStripe"], ref["numStripes"]):
      return False, (f"host_stripe differs: {ref['type']}={ref['hostStripe']} vs {t['type']}={t['hostStripe']}; "
                     f"pass the same --host_stripe to both tables")
    for slot in range(ref["numStripes"] * ref["numDisks"]):
      if _slot_targets(ref, slot) != _slot_targets(t, slot):
        return False, f"disk slot {slot}: {ref['type']} and {t['type']} cover different disks"
  return True, ""


def render_html(batches: List[Batch], num_nodes_per_host: int, tables: List[dict],
                output_path: str, title: Optional[str] = None) -> str:
  """Write the self-contained interactive HTML page and return its path."""
  node_order = [nid for batch in batches for nid in batch.node_ids]
  tables = sorted(tables, key=lambda t: t["type"] != "CR")  # CR (metadata) first
  if title is None:
    title = (f"{' + '.join(t['type'] for t in tables)} chain tables · "
             f"nodes {node_ranges_label(node_order)}")
  aligned, align_note = check_alignment(tables)
  batch_info, start = [], 0
  for batch in batches:
    batch_info.append(dict(label=node_ranges_label(batch.node_ids), start=start, end=start + len(batch.node_ids),
                           prefixes={t: p[1] for t, p in batch.prefixes.items()}))
    start += len(batch.node_ids)
  data = dict(
    title=title,
    cluster=dict(nodeIds=node_order, nph=num_nodes_per_host,
                 numHosts=len(node_order) // num_nodes_per_host,
                 numDisks=tables[0]["numDisks"], batches=batch_info),
    aligned=aligned,
    alignNote=align_note,
    tables=tables,
  )
  data_json = json.dumps(data, separators=(",", ":")).replace("</", "<\\/")
  page = (TEMPLATE_PATH.read_text()
          .replace("__TITLE__", html.escape(title))
          .replace("__DATA_JSON__", data_json)
          .replace("__PLOTLYJS__", plotly.offline.get_plotlyjs()))
  os.makedirs(os.path.dirname(os.path.abspath(output_path)), exist_ok=True)
  with open(output_path, "w") as fout:
    fout.write(page)
  return output_path


def main():
  parser = argparse.ArgumentParser(description="Visualize CR / EC chain tables as an interactive HTML page")
  parser.add_argument("--batch", action="append", metavar="NODES:CR_PREFIX[:EC_PREFIX]",
                      help="One deployment batch, repeated in deployment order, e.g. 10081-10480,15001-15080:200:600. "
                           "The prefix is used for target and chain ids. Replaces --node_id_* and --*_prefix.")
  parser.add_argument("-b", "--node_id_begin", type=int, default=-1, help="The first node id")
  parser.add_argument("-e", "--node_id_end", type=int, default=-1, help="The last node id")
  parser.add_argument("-l", "--node_id_list", type=int, nargs="+", help="The list of node ids")
  parser.add_argument("-n", "--num_nodes_per_host", type=int, required=True, help="Number of storage nodes on each physical host")
  parser.add_argument("-d", "--num_disks_per_node", type=int, required=True, help="Number of disks on each storage node")
  parser.add_argument("-hs", "--host_stripe", type=int, default=-1, help="Stripe size in hosts (same as gen_chain_table.py)")
  for kind, default_prefix in (("cr", 10), ("ec", 100)):
    upper = kind.upper()
    parser.add_argument(f"--{kind}_matrix", type=str, help=f"{upper} incidence matrix pickle")
    parser.add_argument(f"--{kind}_targets_per_disk", type=int, help=f"{upper} number of targets on each disk")
    parser.add_argument(f"--{kind}_target_id_prefix", type=int, default=default_prefix, help=f"{upper} target id prefix")
    parser.add_argument(f"--{kind}_chain_id_prefix", type=int, default=None, help=f"{upper} chain id prefix (default: target id prefix)")
  parser.add_argument("-o", "--output", default="output/chain_table.html", help="Output HTML path")
  parser.add_argument("--title", default=None, help="Page title")
  args = parser.parse_args()

  table_types = [t for t in TABLE_TYPES if getattr(args, f"{t.lower()}_matrix")]
  assert table_types, "pass at least one of --cr_matrix / --ec_matrix"

  if args.batch:
    assert args.node_id_begin < 0 and args.node_id_end < 0 and not args.node_id_list, \
      "--batch replaces --node_id_begin/--node_id_end/--node_id_list"
    try:
      batches = [parse_batch(spec, table_types) for spec in args.batch]
    except ValueError as error:
      parser.error(f"--batch: {error}")
  else:
    prefixes = {}
    for t in table_types:
      target_id_prefix = getattr(args, f"{t.lower()}_target_id_prefix")
      chain_id_prefix = getattr(args, f"{t.lower()}_chain_id_prefix")
      prefixes[t] = (target_id_prefix, target_id_prefix if chain_id_prefix is None else chain_id_prefix)
    node_ids = resolve_node_id_list(args.node_id_begin, args.node_id_end, args.node_id_list)
    batches = [Batch(sorted(node_ids), prefixes)]
  node_order = [nid for batch in batches for nid in batch.node_ids]
  assert len(set(node_order)) == len(node_order), "a node id appears in more than one batch"

  tables = []
  for t in table_types:
    targets_per_disk = getattr(args, f"{t.lower()}_targets_per_disk")
    assert targets_per_disk, f"--{t.lower()}_targets_per_disk is required with --{t.lower()}_matrix"
    with open(getattr(args, f"{t.lower()}_matrix"), "rb") as fin:
      incidence_matrix = pickle.load(fin)
    chains = generate_cluster_chains(
      t, batches,
      num_nodes_per_host=args.num_nodes_per_host,
      num_disks_per_node=args.num_disks_per_node,
      num_targets_per_disk=targets_per_disk,
      incidence_matrix=incidence_matrix,
      host_stripe=args.host_stripe)
    tables.append(build_table_data(
      chain_table_type=t,
      chains=chains,
      node_order=node_order,
      num_nodes_per_host=args.num_nodes_per_host,
      num_disks_per_node=args.num_disks_per_node,
      host_stripe=args.host_stripe,
      incidence_matrix=incidence_matrix))

  path = render_html(batches, args.num_nodes_per_host, tables, args.output, args.title)
  print(f"Wrote {path} ({os.path.getsize(path) / 1e6:.1f} MB)")


if __name__ == "__main__":
  main()
