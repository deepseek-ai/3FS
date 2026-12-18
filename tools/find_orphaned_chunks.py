#!/usr/bin/env python3
"""Find orphaned chunks: chunks in a chunkmeta dump whose inode does not exist in an
inode dump. Replaces the C++ `find-orphaned-chunks` admin command.

Inputs:
  --chunkmeta-path  directory written by `dump-chunkmeta` (parquet files named
                    {chainId}-{targetId}.parquet, see writeChunkMetaParquet in
                    src/client/cli/admin/DumpChunkMeta.cc for the schema)
  --inode-path      directory written by `dump-inodes` in parquet format
                    (columns include `timestamp` and `inode_id`)

Output: one JSON file per chain-target that has orphaned chunks, consumed by the
`remove-chunks` admin command (OrphanedChunkTable in src/client/cli/admin/RemoveChunks.cc):

  {
    "timestamp": <chunkmeta dump time, seconds since epoch>,
    "chainId": <uint32>,
    "targetId": <uint64>,
    "chunks": [{"chunkId": "<uppercase hex, '-' every 4 bytes>", "length": <uint32>}, ...]
  }

Safety: refuses to run when the chunkmeta dump is not strictly older than the inode
snapshot, since a chunk written after the inode snapshot would look orphaned.

Non-file chunks are never reported as orphaned: file chunk ids have the tenant/reserved
bytes zeroed (hex form starts with '0000'), anything else belongs to a foreign namespace.
This tool checks that prefix itself rather than trusting the dump's inodeId column, which
matters in both directions:

  - Blob clusters: a blob chunk id is a file chunk id whose first byte is a type tag
    (Data 0x00, Meta 0x01, GC 0x02, EC fragment 0x03), so dump-chunkmeta resolves an inode
    for all four types. Meta/GC/EC chunks are owned by the blob layer, not by the inode
    they name, and must never be deleted from here -- the '0000' prefix check is what
    excludes them. KvCache chunks (0x10~0x13) have no inode and get a NULL inodeId.
  - Older dumps: some earlier builds recorded a bogus inodeId for ids that failed to
    parse at all; the same prefix check handles those.
"""

import argparse
import glob
import json
import os
import sys
import time

import duckdb


def eprint(*args):
    print(*args, file=sys.stderr, flush=True)


def connect(threads, memory_limit):
    conn = duckdb.connect()
    conn.sql(f"set threads to {threads}")
    conn.sql(f"set memory_limit = '{memory_limit}'")
    return conn


def detect_column_type(conn, parquet_glob, column):
    row = conn.sql(
        f"select column_type from (describe select {column} from read_parquet('{parquet_glob}') limit 0)"
    ).fetchone()
    return row[0]


def peek_inodes(conn, inode_glob, inode_ids):
    ids = ",".join(str(int(x, 16)) for x in inode_ids)
    conn.sql(f"select * from read_parquet('{inode_glob}') where inode_id in ({ids})").show()


def main():
    parser = argparse.ArgumentParser(description="find orphaned chunks from dump-chunkmeta / dump-inodes output")
    parser.add_argument("-i", "--inode-path", required=True, help="inode dump directory (parquet)")
    parser.add_argument("-m", "--chunkmeta-path", required=True, help="chunkmeta dump directory (parquet)")
    parser.add_argument("-o", "--orphaned-dir", default="orphaned", help="output directory, must not exist")
    parser.add_argument("-n", "--inode-ids", nargs="*", default=[],
                        help="peek mode: print these inodes (hex) from the inode dump, then exit")
    parser.add_argument("-x", "--ignore-chunkid-prefix", default="F",
                        help="ignore chunk ids starting with this hex prefix (dashes stripped before matching)")
    parser.add_argument("-v", "--only-chunkid-prefix", default="",
                        help="only report chunk ids starting with this hex prefix")
    parser.add_argument("-S", "--skip-safety-check", action="store_true")
    parser.add_argument("-t", "--threads", type=int, default=16)
    parser.add_argument("--memory-limit", default="32G")
    args = parser.parse_args()

    inode_glob = os.path.join(args.inode_path, "*.parquet")
    chunkmeta_glob = os.path.join(args.chunkmeta_path, "*.parquet")
    for pattern in (inode_glob, chunkmeta_glob):
        assert glob.glob(pattern), f"no parquet files match {pattern}"

    conn = connect(args.threads, args.memory_limit)

    if args.inode_ids:
        peek_inodes(conn, inode_glob, args.inode_ids)
        return

    assert not os.path.exists(args.orphaned_dir), f"output directory already exists: {args.orphaned_dir}"

    # safety check: every chunkmeta file must be dumped strictly before the inode snapshot
    inode_min_time = conn.sql(f"select min(timestamp) from read_parquet('{inode_glob}')").fetchone()[0]
    chunkmeta_max_time = conn.sql(f"select max(timestamp) from read_parquet('{chunkmeta_glob}')").fetchone()[0]
    eprint(f"inode snapshot time >= {time.ctime(inode_min_time)}, chunkmeta dump time <= {time.ctime(chunkmeta_max_time)}")
    if chunkmeta_max_time >= inode_min_time:
        if not args.skip_safety_check:
            eprint("FATAL: chunkmeta dump is not older than the inode snapshot; "
                   "re-dump inodes or pass --skip-safety-check if you know what you are doing")
            sys.exit(1)
        eprint("WARNING: safety check skipped")

    chunkid_type = detect_column_type(conn, chunkmeta_glob, "chunkmeta_chunkId")
    # normalized uppercase hex without '-', used for prefix filters and the output id
    if chunkid_type == "VARCHAR":
        cid_hex = "replace(chunkmeta_chunkId, '-', '')"
    else:
        cid_hex = "hex(chunkmeta_chunkId)"

    # inodeId is a '0x%016x' hex string like the inode dump's inode_id column, except in
    # dumps written by some earlier builds, which recorded it as a UBIGINT;
    # normalize to the hex string form so the anti join below compares like with like
    # (a plain CAST of the UBIGINT would yield a decimal string that never matches)
    inodeid_type = detect_column_type(conn, chunkmeta_glob, "inodeId")
    if inodeid_type == "VARCHAR":
        inode_hex = "m.inodeId"
    else:
        inode_hex = "'0x' || lower(lpad(hex(m.inodeId), 16, '0'))"

    ignore_prefix = args.ignore_chunkid_prefix.replace("-", "").upper()
    only_prefix = args.only_chunkid_prefix.replace("-", "").upper()
    ignored_cond = []
    if ignore_prefix:
        ignored_cond.append(f"starts_with(cid_hex, '{ignore_prefix}')")
    if only_prefix:
        ignored_cond.append(f"not starts_with(cid_hex, '{only_prefix}')")
    ignored_cond = " or ".join(ignored_cond) or "false"

    # file chunk ids have the tenant and reserved bytes zeroed (see meta::ChunkId in
    # src/fbs/meta/Schema.h); anything else is a foreign namespace we must not touch.
    # This is the load-bearing guard of this tool: it is what keeps blob chunks (Meta 0x01,
    # GC 0x02, EC fragment 0x03 -- all of which now carry a resolved inodeId) and KvCache
    # chunks (0x10~0x13) out of the delete list, since only 0x00 passes both bytes.
    is_file_chunk = f"starts_with({cid_hex}, '0000')"

    total, null_inode, non_file = conn.sql(f"""
        select count(*),
               count(*) filter (inodeId is null),
               count(*) filter (inodeId is not null and not {is_file_chunk})
        from read_parquet('{chunkmeta_glob}')
    """).fetchone()
    # non_file is expected to be large on a blob cluster: dump-chunkmeta resolves the inode of
    # Meta/GC/EC chunks too (they share the file chunk layout apart from the type byte), and the
    # guard above excludes them here. Older dumps also land in this bucket for a different
    # reason -- they recorded a bogus inodeId for ids that failed to parse at all.
    eprint(f"processing {total} chunks; never reported as orphaned: {null_inode} with null inodeId "
           f"(ids outside the blob namespace), {non_file} non-file ids with an inodeId "
           f"(blob Meta/GC/EC chunks, or bogus values from older dumps)")

    conn.sql(f"""
        create table candidates as
        select chainId, targetId, timestamp, {cid_hex} as cid_hex, chunkmeta_length as length
        from read_parquet('{chunkmeta_glob}') m
        anti join read_parquet('{inode_glob}') i on {inode_hex} = i.inode_id
        where m.inodeId is not null and {is_file_chunk}
    """)

    ignored, ignored_bytes = conn.sql(
        f"select count(*), coalesce(sum(length), 0) from candidates where {ignored_cond}"
    ).fetchone()
    conn.sql(f"create table orphaned as select * from candidates where not ({ignored_cond})")
    orphaned, orphaned_bytes = conn.sql("select count(*), coalesce(sum(length), 0) from orphaned").fetchone()

    eprint(f"ignored {ignored}/{total} orphaned chunks ({ignored_bytes / 2**30:.3f} GB)")
    eprint(f"found {orphaned}/{total} orphaned chunks ({orphaned_bytes / 2**30:.3f} GB)")

    os.makedirs(args.orphaned_dir)
    groups = conn.sql("select chainId, targetId, max(timestamp) from orphaned group by 1, 2 order by 1, 2").fetchall()
    for chain_id, target_id, timestamp in groups:
        rows = conn.sql(
            f"select cid_hex, length from orphaned where chainId = {chain_id} and targetId = {target_id}"
        ).fetchall()
        # re-insert the '-' every 4 bytes to match ChunkId::describe(); remove-chunks
        # accepts both but the dashed form is what every other tool prints
        chunks = [{"chunkId": "-".join(cid[i:i + 8] for i in range(0, len(cid), 8)), "length": length}
                  for cid, length in rows]
        out_path = os.path.join(args.orphaned_dir, f"{chain_id}-{target_id}.json")
        with open(out_path, "w") as f:
            json.dump({"timestamp": timestamp, "chainId": chain_id, "targetId": target_id, "chunks": chunks}, f)
        eprint(f"{len(chunks)} orphaned chunks on {target_id}@{chain_id} saved to {out_path}")

    eprint(f"{orphaned} orphaned chunks in {len(groups)} files saved to {args.orphaned_dir}")


if __name__ == "__main__":
    main()
