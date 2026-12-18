#!/usr/bin/env python3
"""Blob directory write race: whole-blob replacement under heavy contention.

Runs against a mount with blob_dir enabled. A small set of blobs (--files) is hit
by many workers (--workers), each of which picks a blob at random and replaces it
wholesale. This is the stress version of test_blob_dir.py::test_concurrent_replace
and exercises whole-generation publication via direct OPEN or atomic-put CREATE.
By default both write entries run in
separate directories. --write-entry atomic-put selects only
.hf3fs_put and fsync for both seeding and racing replacements. Reads and
verification use the real target names. Published/Superseded success does not
select the final winner by return order:

  * Every replacement session runs open(O_CREAT|O_TRUNC) - write - commit - close,
    and every one must *succeed*: retiring a peer's generation is not an error.
    Direct sessions commit on close; atomic-put sessions commit via fsync first.
  * The committed generation is exactly one of the sessions, whole. The daemon
    serializes the index-chunk update with an etag CAS, so a loser must neither
    corrupt the winner nor leave a half-written blob behind.
  * A read after the writers go quiet must therefore decode as one single writer's
    version, byte for byte, with a self-consistent size -- mixed, torn, truncated
    or "frankenstein" content is the bug this test is hunting.

Content is self-describing. Each version is (header, payload) where the header
names the (file_index, writer_id, seq) that produced it and the payload is a
deterministic function of that same trio. Any blob read back can therefore be
decoded and replayed byte for byte from its own header alone: the test never has
to hold the workers' payloads in memory, and --mode procs needs no shared state
to verify results produced in 256 different address spaces.

Two phases (per the workload spec): A) every worker replaces one random blob
once, so all workers have started a session; B) --rounds further rounds of the
same, which is where the CAS contention actually lives. After the quiet point,
every blob is read --verify-rounds times and each read must decode to a version
some worker really wrote, and must be byte-identical across reads.

Exit status is non-zero on the first broken invariant; with --keep (or on any
failure) the blobs are left in place for inspection.

Usage:
    blob_dir_stress_race.py /mnt/3fs/workdir --write-entry atomic-put --workers 256
    blob_dir_stress_race.py /mnt/3fs/workdir --write-entry atomic-put --mode procs
"""

import argparse
import os
import random
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import blob_dir_common as C

# --------------------------------------------------------------------------
# self-describing blob content

# magic, file_index, writer_id, seq, payload_size -- "<" so there is no padding
# and the layout is identical on every machine that runs the test.
HEADER = struct.Struct("<8sIIQQ")
MAGIC = b"BDRACE01"

# Writer id reserved for the pre-test seeding pass. Real workers are 0..n-1, so a
# seeded generation can never be mistaken for one a worker produced.
SEED_WRITER = 0xFFFFFFFF


def _parse_size(text):
    """Parse a byte size with an optional unit: 4096, 512K, 1MiB, 1.5M, 2G."""
    s = str(text).strip().lower().replace("_", "")
    cut = 0
    while cut < len(s) and (s[cut].isdigit() or s[cut] == "."):
        cut += 1
    num, unit = s[:cut], s[cut:].strip()
    if not num:
        raise argparse.ArgumentTypeError(f"invalid size {text!r}")
    units = {
        "": 1,
        "b": 1,
        "k": 1 << 10,
        "kb": 1 << 10,
        "kib": 1 << 10,
        "m": 1 << 20,
        "mb": 1 << 20,
        "mib": 1 << 20,
        "g": 1 << 30,
        "gb": 1 << 30,
        "gib": 1 << 30,
    }
    if unit not in units:
        raise argparse.ArgumentTypeError(f"unknown size unit {unit!r} in {text!r} (use B/K/KiB/M/MiB/G)")
    return int(float(num) * units[unit])


def build_content(file_index, writer_id, seq, payload_size):
    """Render the version identified by (file_index, writer_id, seq).

    The trio is the whole identity of a version: (file_index, writer_id, seq) in
    the header plus a payload regenerated from it. Two writers can never produce
    the same bytes, so a torn write cannot accidentally look intact.
    """
    payload = C.fill_content(payload_size, C.content_seed(file_index, writer_id, seq))
    return HEADER.pack(MAGIC, file_index, writer_id, seq, payload_size) + payload


def decode_content(buf):
    """Parse a blob read back from the directory -> (file_index, writer_id, seq, payload).

    Raises ValueError with the raw header in the message when the bytes are not a
    version this test wrote -- the caller turns that into a diagnostic.
    """
    if len(buf) < HEADER.size:
        raise ValueError(f"shorter than the {HEADER.size}-byte header ({len(buf)} bytes)")
    magic, file_index, writer_id, seq, payload_size = HEADER.unpack_from(buf, 0)
    if magic != MAGIC:
        raise ValueError(f"bad magic {magic!r}; header={buf[:HEADER.size].hex()}")
    payload = buf[HEADER.size :]
    if len(payload) != payload_size:
        raise ValueError(f"header declares {payload_size} payload bytes, blob carries {len(payload)}")
    return file_index, writer_id, seq, payload


def _first_mismatch(a, b):
    """Offset of the first differing byte, or -1 when a == b.

    Only the common prefix is scanned, so a length difference alone reports `n`
    (the first byte the shorter buffer does not have) rather than a bogus in-buffer
    index. Chunked compare keeps a 1MiB scan off the byte-at-a-time path.
    """
    n = min(len(a), len(b))
    step = 1 << 16
    for off in range(0, n, step):
        end = min(off + step, n)
        if a[off:end] != b[off:end]:
            for k in range(off, end):
                if a[k] != b[k]:
                    return k
    return n if len(a) != len(b) else -1


# --------------------------------------------------------------------------
# workers


def _make_worker(entries, args, seq_base, nwrites):
    """Build the closure run by every worker; returns a picklable summary.

    In --mode procs fork() hands the closure to each child without pickling it,
    but everything it *returns* crosses a multiprocessing queue: sets and dicts
    of ints plus a latency histogram, nothing payload-sized. Blob content is
    regenerated per write from the tiny (size, seed) pair rather than shipped
    around, so 256 processes do not multiply 256 MiB of buffers by anything.
    """
    nfiles = len(entries)

    def worker(wid):
        # Seed the per-worker RNG from (master seed, worker id). A single parent
        # Random would be forked into 256 identical copies, every child would
        # pick the same blob sequence, and the race would be over before it began.
        rng = random.Random(C.content_seed(args.seed, "worker", wid))
        writes = set()
        hits = {}
        hist = C.LatencyHist()
        nbytes = 0
        seq = seq_base
        for _ in range(nwrites):
            file_index = rng.randrange(nfiles)
            size = args.size
            if args.size_jitter > 0:
                # Unequal version lengths are what makes a stale tail or a stale
                # header detectable: with every version the same size, a leftover
                # fragment can hide inside a valid-looking blob.
                size = int(size * (1.0 + rng.uniform(-args.size_jitter, args.size_jitter)))
            data = build_content(file_index, wid, seq, max(1, size - HEADER.size))
            t0 = time.perf_counter()
            C.put(entries[file_index], data, io_size=args.write_slice, write_entry=args.write_entry)
            hist.add(time.perf_counter() - t0)
            writes.add((file_index, wid, seq))
            hits[file_index] = hits.get(file_index, 0) + 1
            nbytes += len(data)
            seq += 1
        return {"writes": writes, "hits": hits, "bytes": nbytes, "hist": hist}

    return worker


def _merge_results(nfiles, results):
    """Fold per-worker summaries into the global picture the verifier needs.

    run_workers() returns results in worker-id order, so the index is the writer
    id -- which is also how the per-file phase-A writer distribution is built.
    """
    writes = set()
    hits = [0] * nfiles
    writers = [set() for _ in range(nfiles)]
    nbytes = 0
    hists = []
    for wid, r in enumerate(results):
        if r is None:
            continue
        writes |= r["writes"]
        nbytes += r["bytes"]
        hists.append(r["hist"])
        for file_index, n in r["hits"].items():
            hits[file_index] += n
            writers[file_index].add(wid)
    return writes, hits, writers, nbytes, C.merge_hists(hists)


# --------------------------------------------------------------------------
# final verification


class VerifyError(AssertionError):
    """A settled blob is not one intact version; the message is the diagnosis."""


def verify_settled_blob(path, file_index, known_writes, rounds):
    """Read one quiet blob `rounds` times and pin down exactly which version won.

    Every read must decode to a version some worker actually wrote, replay byte
    for byte, agree with st_size, and be identical to every other read. Returns
    the winning (writer_id, seq, size).
    """
    try:
        st = os.stat(path)
    except OSError as ex:
        raise VerifyError(f"blob {file_index} ({path}): stat failed -- {ex}") from ex

    first = None
    for rnd in range(rounds):
        try:
            buf = C.get(path)
        except OSError as ex:
            raise VerifyError(f"blob {file_index} ({path}): read failed on round {rnd} -- {ex}") from ex

        where = f"blob {file_index} ({path}) round {rnd}"
        try:
            fi, wid, seq, payload = decode_content(buf)
        except ValueError as ex:
            raise VerifyError(f"{where}: content does not decode -- {ex}; st_size={st.st_size}") from ex

        if fi != file_index:
            raise VerifyError(
                f"{where}: header says file_index={fi}, but this is blob {file_index}; " f"writer={wid} seq={seq}"
            )
        if st.st_size != len(buf):
            raise VerifyError(
                f"{where}: st_size={st.st_size} but {len(buf)} bytes were read back " f"(writer={wid} seq={seq})"
            )

        # Replay the payload from the header alone: this is the byte-for-byte
        # check that catches mixed or truncated content, since no other writer's
        # bytes can reproduce this trio's stream.
        expected = C.fill_content(len(payload), C.content_seed(fi, wid, seq))
        if payload != expected:
            off = _first_mismatch(payload, expected)
            same = 0 if off < 0 else off
            raise VerifyError(
                f"{where}: TORN/MIXED content -- header claims writer={wid} seq={seq} "
                f"payload={len(payload)}B, st_size={st.st_size}, expected={len(expected)}B; "
                f"first mismatch at payload offset {off} "
                f"(blob offset {HEADER.size + same if off >= 0 else HEADER.size}); "
                f"header={buf[:HEADER.size].hex()} "
                f"got={payload[max(0, same - 4):same + 12].hex()} "
                f"want={expected[max(0, same - 4):same + 12].hex()}"
            )

        if (fi, wid, seq) not in known_writes:
            raise VerifyError(
                f"{where}: committed version (file={fi}, writer={wid}, seq={seq}) was never "
                "written by any worker -- a stale or fabricated generation won the race"
            )

        if first is None:
            first = (wid, seq, len(buf), buf)
        elif buf != first[3]:
            d = _first_mismatch(buf, first[3])
            raise VerifyError(
                f"{where}: content changed between reads with no writer running -- "
                f"round 0 won (writer={first[0]}, seq={first[1]}, {first[2]}B), this round "
                f"decoded (writer={wid}, seq={seq}, {len(buf)}B); first difference at offset {d}"
            )

    return {"writer": first[0], "seq": first[1], "size": first[2]}


# --------------------------------------------------------------------------
# main


def main():
    parser = argparse.ArgumentParser(
        description="Race many blob-directory workers on a few entries; every settled blob "
        "must be exactly one worker's complete version (not ordered by completion).",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    C.add_common_args(parser)
    parser.add_argument("--files", type=int, default=10, help="number of blobs to race on")
    parser.add_argument("--workers", type=int, default=256, help="concurrent writers (threads or processes)")
    parser.add_argument("--rounds", type=int, default=8, help="phase B: extra replacements per worker")
    parser.add_argument("--size", type=_parse_size, default="1MiB", help="blob size, suffixable (512K, 1MiB, 2G)")
    parser.add_argument(
        "--size-jitter",
        type=float,
        default=0.25,
        help="per-version size spread as a fraction of --size; 0 makes every version equal length",
    )
    parser.add_argument("--verify-rounds", type=int, default=2, help="times to re-read each settled blob")
    parser.add_argument(
        "--timeout",
        type=float,
        default=600.0,
        help="abort each phase after this many seconds (0 = no limit); a hung FUSE op is "
        "reported instead of hanging the test forever",
    )
    parser.add_argument(
        "--write-slice",
        type=_parse_size,
        default="256KiB",
        help="cap one pwrite at this many bytes, so sessions commit after several writes",
    )
    args = parser.parse_args()

    for case in C.write_cases(args):
        C.print_phase(f"testing write-entry={case.write_entry}")
        result = run(case)
        if result:
            return result
    return 0


def run(args):
    if args.files < 1:
        sys.exit("error: --files must be >= 1")
    if args.workers < 1:
        sys.exit("error: --workers must be >= 1")
    if args.rounds < 0:
        sys.exit("error: --rounds must be >= 0")
    if args.verify_rounds < 1:
        sys.exit("error: --verify-rounds must be >= 1")
    if args.size <= HEADER.size + 1:
        sys.exit(f"error: --size must exceed the {HEADER.size}-byte header")
    if not 0.0 <= args.size_jitter < 1.0:
        sys.exit("error: --size-jitter must be in [0, 1)")

    t_start = time.time()
    try:
        workdir, bd = C.resolve_workdir(args)
    except OSError as ex:
        sys.exit(
            f"error: cannot create a blob directory under {args.workdir}: {ex}\n" "Is this mount blob-dir enabled?"
        )
    C.guard_mount(bd)

    entries = [os.path.join(bd, f"race_{i:03d}") for i in range(args.files)]
    # Seed every blob before forking: in --mode procs the children only replace
    # existing entries, so the namespace must be complete before the pool starts,
    # and an empty name would otherwise be created by whoever got there first,
    # making round one a create instead of the replacement we want to race.
    # excl=False on purpose: it is also the idempotent reset that makes a re-run
    # over a --keep leftover start from a known state.
    seed_payload = max(1, args.size - HEADER.size)
    for i, path in enumerate(entries):
        C.put(path, build_content(i, SEED_WRITER, 0, seed_payload), excl=False, write_entry=args.write_entry)

    print(
        f"{args.files} blobs under {bd}, {args.workers} {args.mode} workers, "
        f"phase A 1 write each + phase B {args.rounds} writes each = "
        f"{(1 + args.rounds) * args.workers} replacement sessions, write-entry={args.write_entry}"
    )

    # ---- phase A: every worker replaces one random blob once ----------------
    C.print_phase(f"phase A: {args.workers} workers x 1 random blob", t_start)
    # --timeout bounds each phase: with 256 sessions racing on 10 index chunks,
    # a wedged FUSE op is exactly the failure this test exists to surface, and
    # reporting it beats hanging the harness. 0 disables the bound.
    res_a, dt_a = C.run_workers(
        args.mode,
        args.workers,
        _make_worker(entries, args, 0, 1),
        desc="phase A",
        timeout=args.timeout or None,
    )
    writes_a, hits_a, writers_a, bytes_a, hist_a = _merge_results(args.files, res_a)
    touched = sum(1 for w in writers_a if w)
    C.print_phase(
        f"phase A done: {touched}/{args.files} blobs written, {C.fmt_bytes(bytes_a)} "
        f"in {dt_a:.1f}s ({C.fmt_rate(bytes_a, dt_a)})",
        t_start,
    )
    C.print_latency(hist_a)

    # ---- phase B: the contention rounds -------------------------------------
    # seq continues past phase A's 0 so a worker's version ids stay unique across
    # the whole run; the tuple is what the verifier matches against.
    C.print_phase(f"phase B: {args.workers} workers x {args.rounds} replacements", t_start)
    res_b, dt_b = C.run_workers(
        args.mode,
        args.workers,
        _make_worker(entries, args, 1, args.rounds),
        desc="phase B",
        timeout=args.timeout or None,
    )
    writes_b, hits_b, _, bytes_b, hist_b = _merge_results(args.files, res_b)
    C.print_phase(
        f"phase B done: {sum(hits_b)} replacements, {C.fmt_bytes(bytes_b)} "
        f"in {dt_b:.1f}s ({C.fmt_rate(bytes_b, dt_b)})",
        t_start,
    )
    C.print_latency(hist_b)

    writes = writes_a | writes_b
    hits = [a + b for a, b in zip(hits_a, hits_b)]
    nbytes = bytes_a + bytes_b
    hist = C.merge_hists([hist_a, hist_b])

    # ---- the quiet point: verify --------------------------------------------
    # No writer is running any more, so every read must be stable and complete.
    C.print_phase(f"quiet: verifying {args.files} blobs x {args.verify_rounds} reads", t_start)

    # A blob nobody touched would still hold its seed version, and "the seed
    # survived" says nothing about the race, so refuse to call that a pass.
    starved = [i for i, n in enumerate(hits) if n == 0]
    if starved:
        sys.exit(
            f"error: no worker ever wrote blob(s) {starved}; the workload is too small to say "
            f"anything -- raise --workers or --rounds\n"
            f"left in place for inspection: {bd}"
        )

    winners = [None] * args.files
    failures = []
    for i in range(args.files):
        try:
            winners[i] = verify_settled_blob(entries[i], i, writes, args.verify_rounds)
        except VerifyError as ex:
            failures.append(str(ex))

    if failures:
        print(f"\n{len(failures)} of {args.files} blobs failed verification:", file=sys.stderr)
        for msg in failures:
            print(f"  {msg}", file=sys.stderr)
        print(f"\nleft in place for inspection: {bd}", file=sys.stderr)
        return 1

    # ---- report -------------------------------------------------------------
    print()
    print(f"{'file':>4}  {'writes':>7}  {'winner':>7}  {'seq':>5}  {'size':>10}")
    for i in range(args.files):
        w = winners[i]
        print(f"{i:>4}  {hits[i]:>7}  {w['writer']:>7}  {w['seq']:>5}  {C.fmt_bytes(w['size']):>10}")

    # Phase A's writer distribution is the clearest evidence that the load really
    # did spread over all workers and all blobs rather than piling onto one.
    spread = [len(w) for w in writers_a]
    print()
    print(f"phase A distinct writers per blob: {spread} (min={min(spread)} max={max(spread)})")
    total = dt_a + dt_b
    print(
        f"total: {len(writes)} distinct versions committed, {sum(hits)} replacement sessions, "
        f"{C.fmt_bytes(nbytes)} written in {total:.1f}s ({C.fmt_rate(nbytes, total)})"
    )
    C.print_latency(hist)

    if args.keep:
        print(f"kept {args.files} blobs under {bd}")
    else:
        # Only clean up after a clean pass; a failure above returns early and
        # leaves the evidence behind.
        for path in entries:
            try:
                os.unlink(path)
            except OSError as ex:
                print(f"warning: could not remove {path}: {ex}", file=sys.stderr)
        print(f"removed {args.files} blobs under {bd} (use --keep to inspect them)")
    print(f"blob dir write race: OK (write-entry={args.write_entry})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
