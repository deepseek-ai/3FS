#!/usr/bin/env python3
"""Blob directory random read/write stress: many files, many workers.

The workload is deliberately shaped by the blob directory's put semantics
(whole-generation replacement, direct_io, a read fd pins its generation -- see
blob_dir_common.py for the full contract). By default both write entries run in
separate directories. --write-entry direct selects close commits; atomic-put
selects .hf3fs_put and fsync for every setup/replacement write. Reads and
verification use the real target names:

  * We only ever *replace* a whole blob, never update one in place. Rewriting
    an entry is put(..., excl=False) = O_CREAT|O_TRUNC, which starts a fresh
    generation and swaps it in at commit.
  * Every blob is self-describing: a struct header (magic, file_index,
    writer_tag, version, payload_len) followed by fill_content()-derived
    payload. A reader that knows only (file_index, writer_tag, size) can
    regenerate the whole blob byte for byte, so correctness is checked without
    any shared state -- which is what makes --mode procs possible at all, and
    what lets the parent verify the final state long after the workers are
    gone.
  * Each file is covered by a read/write lock, so no read ever overlaps a write
    on the same file and no two writes ever overlap either; concurrent readers
    of one file are allowed. Without that rule an OPEN-path replacement racing
    a read would legitimately produce ENOENT/ESTALE on the pinned generation, and the
    test would be measuring the race rather than the storage path.

Sizes are drawn to straddle chunk boundaries (k * 512KiB, plus/minus one byte,
plus half-chunk offsets) so the multi-chunk read/write path gets exercised.

The locks are C.RWLockPool stripes, not lock files: the FUSE mount implements
neither flock nor POSIX record locks, and the parent allocates the pool before
forking so the children inherit the same semaphores. That means --mode procs
gets real cross-process exclusion with no filesystem support at all -- but only
because the pool is built before run_workers(), never inside a worker.

Usage:
    blob_dir_stress_rw.py /mnt/3fs/workdir --files 10000 --workers 64 --ops 200
    blob_dir_stress_rw.py /mnt/3fs/workdir --mode procs --workers 32
    blob_dir_stress_rw.py /mnt/3fs/workdir --write-entry atomic-put --workers 64
"""

import argparse
import collections
import contextlib
import os
import random
import struct
import sys
import time
import traceback

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import blob_dir_common as C

# --------------------------------------------------------------------------
# self-describing blob layout

# magic, file_index (u32), writer_tag (u64), version (u64), payload_len (u64)
BLOB_MAGIC = b"BLS1"
HDR_FMT = "<4sIQQQ"
HDR_SIZE = struct.calcsize(HDR_FMT)

# The tag of the generation written by the setup phase. It is a fixed constant
# because every worker must be able to recognise "this file was never
# rewritten" without asking anyone.
INITIAL_TAG = C.content_seed("blob-dir-stress-rw", "initial")

# 3FS's default chunk size; sizes are picked around multiples of it so the
# multi-chunk data path is never skipped by an unlucky size distribution.
CHUNK = 512 * 1024

Header = collections.namedtuple("Header", "file_index writer_tag version payload_len")


def unpack_header(buf):
    """Split a raw header into its magic and the decoded fields."""
    magic, file_index, writer_tag, version, payload_len = struct.unpack(HDR_FMT, buf)
    return magic, Header(file_index, writer_tag, version, payload_len)


def make_blob(file_index, writer_tag, size, version):
    """Build the whole blob: header + deterministic payload.

    This is the single source of truth for a version's bytes. Readers replay it
    from the header they just read, so any mismatch means the storage path
    returned something other than what was committed.
    """
    payload_len = size - HDR_SIZE
    payload = C.fill_content(payload_len, C.content_seed("payload", file_index, writer_tag))
    head = struct.pack(HDR_FMT, BLOB_MAGIC, file_index, writer_tag, version, payload_len)
    return head + payload


def first_mismatch(actual, expected):
    """Offset of the first differing byte, or -1 when the buffers are equal."""
    if actual == expected:
        return -1
    n = min(len(actual), len(expected))
    off = 0
    while off < n and actual[off] == expected[off]:
        off += 1
    return off


def parse_header(content, size, what):
    """Unpack and sanity check the header; `what` names the file in errors."""
    if size < HDR_SIZE or len(content) < HDR_SIZE:
        raise AssertionError(f"{what}: blob is {size} bytes, too short for a {HDR_SIZE}-byte header")
    magic, head = unpack_header(content[:HDR_SIZE])
    file_index, writer_tag, version, payload_len = head
    if magic != BLOB_MAGIC:
        raise AssertionError(
            f"{what}: bad magic {magic!r} (want {BLOB_MAGIC!r}); "
            f"st_size={size} file_index={file_index} version={version} tag={writer_tag:#018x}"
        )
    if payload_len != size - HDR_SIZE:
        raise AssertionError(
            f"{what}: header payload_len={payload_len} disagrees with st_size={size} "
            f"(header total {payload_len + HDR_SIZE}); file_index={file_index} "
            f"version={version} tag={writer_tag:#018x}"
        )
    return Header(file_index, writer_tag, version, payload_len)


def read_blob(path, io_size=None):
    """Read one whole blob through a single fd.

    One fd, one generation: st_size and the bytes that follow are always from
    the same generation even if the name gets replaced while we read. That is
    exactly the property the per-file lock is there to make unobservable, so a
    failure here is a lock bug, not a workload race.
    """
    fd = os.open(path, os.O_RDONLY)
    try:
        size = os.fstat(fd).st_size
        content = C.read_all(fd, size, io_size)
    finally:
        os.close(fd)
    assert len(content) == size, f"{path}: read {len(content)} bytes, st_size said {size}"
    return content, size


def verify_blob(content, size, want_index, what):
    """Assert the buffer is a complete, legal version of file `want_index`."""
    head = parse_header(content, size, what)
    if head.file_index != want_index:
        raise AssertionError(
            f"{what}: header carries file_index={head.file_index}, expected {want_index}; "
            f"version={head.version} tag={head.writer_tag:#018x} st_size={size}"
        )
    expected = make_blob(want_index, head.writer_tag, size, head.version)
    off = first_mismatch(content, expected)
    if off >= 0:
        got = content[off : off + 8].hex()
        want = expected[off : off + 8].hex()
        raise AssertionError(
            f"{what}: content does not match the committed version; first difference at "
            f"offset {off} of {size} (in {'header' if off < HDR_SIZE else 'payload'}), "
            f"got {got} want {want}; file_index={want_index} version={head.version} "
            f"tag={head.writer_tag:#018x}"
        )
    return head


def current_version(path):
    """Version of the generation currently named `path` -- read before a put.

    The version is a logical clock (see the write path), so a new generation
    must be able to order itself against the one it replaces, and the only
    place that ordering is recorded is the old blob itself.
    """
    fd = os.open(path, os.O_RDONLY)
    try:
        size = os.fstat(fd).st_size
        if size < HDR_SIZE:
            raise AssertionError(f"{path}: existing blob is only {size} bytes, no header")
        head = os.pread(fd, HDR_SIZE, 0)
    finally:
        os.close(fd)
    return unpack_header(head)[1].version


# --------------------------------------------------------------------------
# sizes: uniform in range, but biased onto chunk boundaries


def parse_size(text):
    """Parse 4096 / 4KiB / 512K / 1M / 1.5MiB into a byte count.

    Binary units, matching everything else in this tree (and the daemon's own
    chunk/stripe sizes). A trailing `b` is optional, `i` in the middle is too.
    """
    s = str(text).strip().lower().replace(" ", "")
    unit = 1
    for suffix, mult in (
        ("kib", 1024),
        ("mib", 1024**2),
        ("gib", 1024**3),
        ("tib", 1024**4),
        ("kb", 1024),
        ("mb", 1024**2),
        ("gb", 1024**3),
        ("tb", 1024**4),
        ("k", 1024),
        ("m", 1024**2),
        ("g", 1024**3),
        ("t", 1024**4),
        ("b", 1),
    ):
        if s.endswith(suffix):
            unit = mult
            s = s[: -len(suffix)] or "0"
            break
    try:
        value = float(s) * unit
    except ValueError:
        raise argparse.ArgumentTypeError(f"cannot parse size {text!r}")
    if value < 0:
        raise argparse.ArgumentTypeError(f"size {text!r} is negative")
    return int(value)


def boundary_sizes(lo, hi, chunk=CHUNK):
    """Candidate sizes hugging chunk boundaries inside [lo, hi].

    A size of exactly k*chunk hits the "one chunk, no data" case, +-1 hits the
    tail that spills into the next chunk, and +-chunk/2 puts a request in the
    middle of the second chunk. Together they cover the short-tail paths that a
    uniform random size rarely lands on.
    """
    cands = {lo, hi}
    k = 1
    while k * chunk - chunk // 2 - 1 <= hi:
        for delta in (0, 1, -1, chunk // 2, -(chunk // 2)):
            v = k * chunk + delta
            if lo <= v <= hi:
                cands.add(v)
        k += 1
    return sorted(cands)


def pick_size(rnd, lo, hi, cands, boundary_bias=0.35):
    """Random size in [lo, hi]; boundary sizes with probability boundary_bias.

    Sizes must vary per version: a replacement that happened to keep the same
    length would make "the blob changed" much harder to see.
    """
    if cands and rnd.random() < boundary_bias:
        return rnd.choice(cands)
    return rnd.randint(lo, hi)


# --------------------------------------------------------------------------
# the workload


def make_creator(args, bd, names, nworkers, lo, hi, cands):
    """Setup phase: create every blob once, in parallel, at version 0.

    Concurrency here is about time, not about racing: the index ranges are
    disjoint, so no two creators touch the same name and no lock is needed.
    """

    def creator(wid):
        rnd = random.Random(C.content_seed("setup", args.seed, wid))
        created = 0
        bytes_ = 0
        for idx in range(wid, args.files, nworkers):
            size = pick_size(rnd, lo, hi, cands)
            data = make_blob(idx, INITIAL_TAG, size, 0)
            C.put(os.path.join(bd, names[idx]), data, excl=True, write_entry=args.write_entry)
            created += 1
            bytes_ += size
        return {"worker": wid, "created": created, "bytes": bytes_}

    return creator


def make_worker(args, bd, names, locks, lo, hi, cands):
    """One read/write worker.

    The returned value is a plain dict of picklable objects (ints, sets of
    tuples, LatencyHist) so --mode procs can ship it back through the queue.
    """

    def worker(wid):
        # `locks` is inherited from the parent through fork (or shared outright
        # in thread mode), so nothing here needs to create or discover it.
        rnd = random.Random(C.content_seed("rw", args.seed, wid))
        paths = [os.path.join(bd, n) for n in names]
        res = {
            "worker": wid,
            "ops": 0,
            "reads": 0,
            "writes": 0,
            "read_bytes": 0,
            "write_bytes": 0,
            "read_hist": C.LatencyHist(),
            "write_hist": C.LatencyHist(),
            "written": set(),  # every (file_index, writer_tag) this worker committed
        }
        # Highest version this worker has seen per file. It is worker-local by
        # design: reads of one file are only ordered against this worker's own
        # past, never against another worker's clock.
        last_seen = {}
        seq = 0

        for _ in range(args.ops):
            idx = rnd.randrange(args.files)
            name = names[idx]
            path = paths[idx]
            if rnd.random() < args.read_ratio:
                with locks.read(idx):
                    t0 = time.perf_counter()
                    content, size = read_blob(path)
                    res["read_hist"].add(time.perf_counter() - t0)
                    head = verify_blob(content, size, idx, name)
                    prev = last_seen.get(idx)
                    if prev is not None and head.version < prev:
                        raise AssertionError(
                            f"worker {wid}: version of {name} went backwards for this reader: "
                            f"{head.version} < {prev} (tag={head.writer_tag:#018x}, st_size={size})"
                        )
                    if prev is None or head.version > prev:
                        last_seen[idx] = head.version
                res["reads"] += 1
                res["read_bytes"] += size
            else:
                seq += 1
                # Unique per (worker, round) and reproducible from the header,
                # which is what lets the parent verify a final state produced by
                # processes that no longer exist.
                tag = C.content_seed(f"w{wid}", f"s{seq}")
                with locks.write(idx):
                    if not os.path.exists(path):
                        raise AssertionError(f"worker {wid}: {name} vanished before a write")
                    # Order the new version after the one it replaces: the wall
                    # clock alone is monotonic but could tie at its resolution,
                    # and the read path above asserts non-regression per reader.
                    version = max(time.monotonic_ns(), current_version(path) + 1)
                    size = pick_size(rnd, lo, hi, cands)
                    data = make_blob(idx, tag, size, version)
                    t0 = time.perf_counter()
                    C.put(path, data, write_entry=args.write_entry)
                    res["write_hist"].add(time.perf_counter() - t0)
                    # Read back while still holding the exclusive lock: nothing
                    # else can replace the generation between commit and check.
                    got, got_size = read_blob(path)
                    head = verify_blob(got, got_size, idx, f"{name} (write-back)")
                    if head.writer_tag != tag or head.version != version:
                        raise AssertionError(
                            f"worker {wid}: {name} committed tag={tag:#018x} version={version} "
                            f"but reads back tag={head.writer_tag:#018x} version={head.version} "
                            f"(st_size={got_size})"
                        )
                    res["written"].add((idx, tag))
                res["writes"] += 1
                res["write_bytes"] += size
            res["ops"] += 1
        return res

    return worker


# --------------------------------------------------------------------------
# final sweep


def final_sweep(args, bd, names, written, chunk_report=1000):
    """Read every file back serially and check what the workload left behind.

    Serial on purpose: after the workers are gone this is a pure verification
    pass, and a failure here must point at one file, not at a race.
    """
    stats = collections.Counter()
    final_tags = set()
    versions = []
    for idx in range(args.files):
        name = names[idx]
        path = os.path.join(bd, name)
        content, size = read_blob(path)
        head = verify_blob(content, size, idx, name)
        final_tags.add(head.writer_tag)
        versions.append(head.version)
        if head.writer_tag == INITIAL_TAG:
            stats["initial"] += 1
        elif (idx, head.writer_tag) in written:
            stats["written"] += 1
        else:
            raise AssertionError(
                f"{name}: final version is neither the setup version nor any committed "
                f"version: tag={head.writer_tag:#018x} version={head.version} st_size={size}"
            )
        if (idx + 1) % chunk_report == 0:
            C.print_phase(f"  verified {idx + 1}/{args.files} files")
    stats["final_tags"] = len(final_tags)
    stats["version_min"] = min(versions) if versions else 0
    stats["version_max"] = max(versions) if versions else 0
    return stats


# --------------------------------------------------------------------------
# reporting


def report(args, bd, results, setup_elapsed, run_elapsed, setup_bytes, stats, written):
    read_hist = C.merge_hists([r["read_hist"] for r in results])
    write_hist = C.merge_hists([r["write_hist"] for r in results])

    ops = sum(r["ops"] for r in results)
    reads = sum(r["reads"] for r in results)
    writes = sum(r["writes"] for r in results)
    read_bytes = sum(r["read_bytes"] for r in results)
    write_bytes = sum(r["write_bytes"] for r in results)
    distinct = len(written)

    if args.mode == "threads":
        model = f"threads ({args.workers} threads in one process, shared fd table)"
    else:
        model = f"procs ({args.workers} forked processes, one fd table + lock_owner each)"

    print()
    print(f"blob directory   {bd}")
    print(f"mode             {args.mode}: {model}")
    print(f"write entry      {args.write_entry}")
    print(f"files            {args.files}")
    print(f"workers x ops    {args.workers} x {args.ops} = {args.workers * args.ops} requested, {ops} done")
    print(f"read ratio       {args.read_ratio:.2f} -> {reads} reads / {writes} writes")
    print(f"blob sizes       {C.fmt_bytes(args.min_size)} .. {C.fmt_bytes(args.max_size)} (boundary-biased)")
    print(f"setup            {setup_elapsed:.2f}s, {args.files} blobs, {C.fmt_bytes(setup_bytes)} written")
    print(f"run              {run_elapsed:.2f}s")
    print(f"read bytes       {C.fmt_bytes(read_bytes)}  ({C.fmt_rate(read_bytes, run_elapsed)})")
    print(f"write bytes      {C.fmt_bytes(write_bytes)}  ({C.fmt_rate(write_bytes, run_elapsed)})")
    print(
        f"total bytes      {C.fmt_bytes(read_bytes + write_bytes)}  "
        f"({C.fmt_rate(read_bytes + write_bytes, run_elapsed)})"
    )
    print(f"read latency     ({reads} ops)")
    C.print_latency(read_hist, "  ")
    print(f"write latency    ({writes} ops, commit only)")
    C.print_latency(write_hist, "  ")
    print(f"commits          {writes} by workers, {distinct} distinct (file, tag) versions")
    print(
        f"final state      {stats['initial']} files still on the setup version, "
        f"{stats['written']} files carry a version some worker committed"
    )
    print(
        f"final versions   {stats['final_tags']} distinct tags, "
        f"logical clock {stats['version_min']}..{stats['version_max']} "
        f"(0 = untouched since setup)"
    )
    print()


def cleanup(bd, names, keep):
    if keep:
        print(f"keeping {len(names)} blobs in {bd} (--keep)")
        return
    removed = 0
    for name in names:
        with contextlib.suppress(OSError):
            os.unlink(os.path.join(bd, name))
            removed += 1
    print(f"cleaned up {removed} blobs in {bd}")


# --------------------------------------------------------------------------


def main():
    parser = argparse.ArgumentParser(
        description="random read/write stress over many blobs in a blob directory",
        formatter_class=argparse.ArgumentDefaultsHelpFormatter,
    )
    C.add_common_args(parser)
    parser.add_argument("--files", type=int, default=10000, help="number of blobs in the directory")
    parser.add_argument("--workers", type=int, default=64, help="concurrent workers")
    parser.add_argument("--ops", type=int, default=200, help="operation rounds per worker")
    parser.add_argument(
        "--read-ratio",
        type=float,
        default=0.5,
        help="fraction of rounds that are reads; 0 = write only, 1 = read only",
    )
    parser.add_argument("--min-size", type=parse_size, default=parse_size("4KiB"), help="smallest blob")
    parser.add_argument("--max-size", type=parse_size, default=parse_size("1MiB"), help="largest blob")
    parser.add_argument(
        "--setup-workers",
        type=int,
        default=None,
        help="concurrency of the setup phase (defaults to --workers)",
    )
    parser.add_argument(
        "--lock-stripes",
        type=int,
        default=1024,
        help="per-file lock stripes: file i locks stripe i %% lock-stripes. "
        "Two files on one stripe are merely serialized, never made unsafe; "
        "clamped to --files (pass --lock-stripes equal to --files for exact "
        "per-file locking).",
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=600.0,
        help="abort a worker phase after this many seconds (0 = no limit); a "
        "hung FUSE op is reported instead of hanging forever. In procs mode "
        "the harness additionally drains each stuck process for up to 30s, so "
        "the worst-case delay is roughly timeout + 30*workers",
    )
    args = parser.parse_args()

    for case in C.write_cases(args):
        C.print_phase(f"testing write-entry={case.write_entry}")
        run(case)
    return 0


def run(args):
    if args.files <= 0:
        sys.exit("error: --files must be positive")
    if args.workers <= 0:
        sys.exit("error: --workers must be positive")
    if args.ops < 0:
        sys.exit("error: --ops must be non-negative")
    if not 0.0 <= args.read_ratio <= 1.0:
        sys.exit("error: --read-ratio must be within [0, 1]")
    if args.min_size > args.max_size:
        sys.exit("error: --min-size must not exceed --max-size")
    setup_workers = args.setup_workers or args.workers
    if setup_workers <= 0:
        sys.exit("error: --setup-workers must be positive")
    if args.lock_stripes <= 0:
        sys.exit("error: --lock-stripes must be positive")
    timeout = args.timeout if args.timeout > 0 else None

    lo = max(args.min_size, HDR_SIZE + 64)
    hi = max(args.max_size, lo)
    cands = boundary_sizes(lo, hi)

    try:
        # The blob directory must exist before any fork: children inherit the
        # mount, not a way to create directories on it.
        workdir, bd = C.resolve_workdir(args)
    except OSError as ex:
        sys.exit(f"error: cannot create the blob directory under {args.workdir}: {ex}")
    C.guard_mount(bd)

    width = max(5, len(str(args.files - 1)))
    names = [f"blob-{i:0{width}d}" for i in range(args.files)]

    # The lock pool is built HERE, in the parent, and only then handed to the
    # workers. The mount offers no lock primitive at all (no flock, no POSIX
    # record locks), so cross-process exclusion rests entirely on the children
    # inheriting these semaphores through fork; a pool built inside a worker
    # would be private to that worker and would serialize nothing. Thread mode
    # shares them outright.
    try:
        locks = C.RWLockPool(args.mode, nstripes=args.lock_stripes, nfiles=args.files)
    except (OSError, ValueError) as ex:
        sys.exit(f"error: cannot allocate the lock pool: {ex}")

    # Setup creates with O_EXCL, so refuse to start on a directory that still
    # holds a previous run's blobs rather than half-replacing them. Without
    # --dir-name this never fires: each run gets a fresh directory name.
    stale = sorted(os.listdir(bd))
    if stale:
        sys.exit(
            f"error: {bd} already holds {len(stale)} entries (e.g. {stale[:5]}); this test "
            "starts from an empty directory. Remove them (a failed run leaves its files "
            "behind on purpose), or drop --dir-name to get a fresh directory per run."
        )

    C.print_phase(
        f"blob dir {bd}\n           mode={args.mode} files={args.files} workers={args.workers} "
        f"ops/worker={args.ops} read-ratio={args.read_ratio} seed={args.seed} "
        f"write-entry={args.write_entry}"
    )
    C.print_phase(f"sizes {C.fmt_bytes(lo)}..{C.fmt_bytes(hi)} with {len(cands)} boundary sizes")
    C.print_phase(f"locks {locks.nstripes} stripes ({args.mode}), timeout {args.timeout or 'none'}s")

    ok = False
    try:
        # ---- setup: create every blob at version 0
        t_setup = time.time()
        C.print_phase(f"setup: creating {args.files} blobs with {setup_workers} workers")
        created, _ = C.run_workers(
            args.mode,
            setup_workers,
            make_creator(args, bd, names, setup_workers, lo, hi, cands),
            desc="setup",
            timeout=timeout,
        )
        setup_elapsed = time.time() - t_setup
        setup_bytes = sum(r["bytes"] for r in created)

        listing = set(os.listdir(bd))
        missing = [n for n in names if n not in listing]
        extra = sorted(listing - set(names))
        if missing or extra:
            raise AssertionError(
                f"directory listing disagrees with the plan: {len(missing)} missing "
                f"(e.g. {missing[:5]}), {len(extra)} unexpected (e.g. {extra[:5]})"
            )
        C.print_phase(f"setup done: {args.files} blobs, {C.fmt_bytes(setup_bytes)}", t_setup)

        # ---- the workload
        C.print_phase(f"run: {args.workers} workers x {args.ops} ops")
        t_run = time.time()
        results, run_elapsed = C.run_workers(
            args.mode,
            args.workers,
            make_worker(args, bd, names, locks, lo, hi, cands),
            desc="read/write workload",
            timeout=timeout,
        )
        C.print_phase(f"run done: {sum(r['ops'] for r in results)} ops", t_run)

        written = set()
        for r in results:
            written |= r["written"]
        writes = sum(r["writes"] for r in results)
        if writes == 0:
            # --read-ratio 1 is a legal pure-read run, but then the "the final
            # state is a version someone committed" check has nothing to chew
            # on, so say so rather than reporting a pass that proved nothing.
            assert args.read_ratio >= 1.0, f"no write ever happened ({writes} writes, read_ratio={args.read_ratio})"
            C.print_phase("note: read-only run, every file is still at the setup version")

        # ---- final serial verification
        C.print_phase("verify: reading every blob back")
        t_verify = time.time()
        stats = final_sweep(args, bd, names, written)
        C.print_phase("verify done", t_verify)

        report(args, bd, results, setup_elapsed, run_elapsed, setup_bytes, stats, written)
        ok = True
    except C.WorkerError as ex:
        print(f"\nworker failure:\n{ex}", file=sys.stderr)
    except AssertionError as ex:
        traceback.print_exc()
        print(f"\nFAILED: {ex}", file=sys.stderr)
    except OSError as ex:
        traceback.print_exc()
        print(f"\nFAILED (io): {ex}", file=sys.stderr)
    except KeyboardInterrupt:
        print("\ninterrupted", file=sys.stderr)

    if ok:
        cleanup(bd, names, args.keep)
        print(f"PASS (write-entry={args.write_entry})")
    else:
        # Never clean up on failure: the blobs are the evidence.
        print(f"\nfiles left in {bd} for inspection (see --keep to do this on success too)")
        sys.exit(1)


if __name__ == "__main__":
    sys.exit(main())
