# Expanding the cluster

Add whole host stripes and append their chains. Generate the new hosts as a
separate batch so even lower or interleaved node IDs leave existing rows intact.
See [Chain table layout](chain_table_layout.md) for how stripes,
columns and ID prefixes relate.

1. Reuse each table's incidence matrix, disk and target counts, nodes per host
   and stripe size. For aligned CR and EC tables, use the same host list and
   stripe size for both. The stripe size must be a multiple of both matrix
   sizes, and the number of new hosts must be a multiple of the stripe size.
2. Run [`gen_chain_table.py`](../src/setup/gen_chain_table.py) for **only the
   new nodes** in a fresh output directory. If prefixes are consecutive, add
   the number of existing columns in each table to its original `-cp` and
   `-tp`. Otherwise, choose unused ranges for the new batch. Check for
   collisions across all batches and tables.
3. Create only the new targets and run `upload-chains` with the new batch's
   `generated_chains.csv`. Check that the new targets are serving.
4. Use `dump-chain-table` to save the deployed table. For a CR/EC mapping,
   specify the mapped version with `--version`. Append the new
   `generated_chain_table.csv` rows, skipping the second header. Verify that
   the original rows are unchanged and all chain IDs are unique. Run
   `upload-chain-table` with the **complete combined CSV** and the same table ID.
5. For an existing CR/EC mapping, expand both tables by the same number of
   mapping groups. Run `update-cr-ec-mapping` with `--mapping-id`,
   `--cr-chain-table-version` and `--ec-chain-table-version` using the new
   versions. The update requires both tables to retain every old chain ID at
   its original position.

## Example expansion from five to ten hosts

In the [five-node example](../README.md#setting-up-a-five-node-cluster-with-cr-and-ec), each host runs one
node. Adding five hosts appends one stripe of 160 CR chains. Reuse the original
matrix and keep the first 160 rows unchanged. Row numbers exclude the header.

| Batch | Node IDs | `-cp` | `-tp` | Rows in the combined table |
| --- | --- | --- | --- | --- |
| Original | 1001–1005 | 10 | 10 | 1–160 |
| Expansion | 1006–1010 | 11 | 11 | 161–320 |
