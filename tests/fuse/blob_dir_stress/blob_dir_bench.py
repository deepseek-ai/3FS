#!/usr/bin/env python3
"""Random create/read/delete benchmark for blob directories, swept over concurrency.

This is the perf-only leg of the blob directory stress scripts (see
blob_dir_common.py). Each concurrency level runs direct and atomic-put blob
writes for both create and replace by default, each in a separate directory.
--storage both adds one plain-file comparison per workload. The benchmark has
global phases rather than a write/read round per case:

  write  run every selected create/replace case, creating --files blobs with
         O_CREAT|O_EXCL, or replacing with O_CREAT|O_TRUNC;
         write in --io-size slices, fsync, then close (--commit auto uses close commits)
  sleep  wait --cooldown-seconds (30 by default), outside all measurements
  read   run every selected read case: open O_RDONLY | O_DIRECT and pread it back
         in --io-size slices
  sleep  wait --cooldown-seconds again before selected deletion cases

--write-entry direct or atomic-put selects just one blob write entry. Atomic-put
writes through .hf3fs_put and reads the real name.
--commit fsync (default) puts direct blob writers in MANUAL via ioctl; atomic-put
writers are already MANUAL. Both use the same PutMode and explicit commit point.
--workload create or replace selects just one workload. Replace prepopulates and
stats real targets outside the timed phase.
Mode-setting and fsync latencies are reported separately. Use --verify for content
validation in the subsequent read phase, outside the write measurement.

--workload all (default) runs create, replace and deletion; --workload both
runs create and replace only; --workload delete measures deletion only. Blob deletion compares unlink with CREATE + fsync + close through
.hf3fs_delete (--delete-entry both, the default). Plain files use unlink. Each
case gets an independent directory with the same names, sizes and untimed
prepopulation. Reports include files/s, whole-operation p50/p99, and separate
unlink/open/fsync/close latencies. --cleanup removes the empty test directories;
selected deletion workloads always delete their prepared files.

Blob entries are direct_io, so every pwrite/pread is a real FUSE request that
reaches storage -- these are storage-path numbers, not page-cache numbers.

--storage picks what gets measured, and defaults to both so one run yields a
comparison rather than two tables a human has to hold side by side:

  blob  blob directory entries (the ioctl-created directory, as above)
  file  plain regular files in a directory of this benchmark's own making
  both  run each blob write entry plus plain files for each workload, then report ratios

Reads and plain-file writes use O_DIRECT by default, so the comparison
measures the storage path rather than the page cache. Blob entries are direct_io
unconditionally. --no-odirect enables buffered plain-file writes; reads still
use O_DIRECT.

This is a *performance* comparison, not a correctness one: the same self-
describing payload and the same worker code drive both storages, so the only
variable between the two rows of a level is where the bytes land.

Content correctness is *not* this script's job. The payload is a single shared
pseudo-random buffer, byte-identical for every file, so --verify only proves
the data path neither truncated nor garbled anything; the byte-exact coverage
(races, replacement, per-file content) lives in blob_dir_stress_rw.py and
blob_dir_stress_race.py. --verify is off by default because comparing 10 GB per
level costs more than the IO being measured.

Why one directory per level: a blob directory cannot contain subdirectories
(mkdir -> EPERM), so levels cannot be isolated by nesting. Level N gets
<base>_<storage>_<entry>_<commit>_<workload>_cN next to the other cases, created
and (with --cleanup) removed by this script. Every level reuses the same shuffled name list, so the
only thing that changes between the c=64 and the c=256 row of the summary table
is the concurrency.

Each run gets a fresh <base> (timestamp + random tag) unless --dir-name pins
one, so consecutive runs never collide and the script is re-runnable without
clearing anything first. With --dir-name the levels of that name persist, which
is what you want when re-reading a result but not when re-running it.

Memory: the payload is built once, in the parent, before any fork. In --mode
procs the children inherit it copy-on-write and only ever read it, so 256
workers at a 16M io size share one 16M buffer instead of owning 4 GiB; the same
buffer doubles as the --verify reference.

Timing: the clock starts inside each worker, just before its first file, and
stops after its last. The reported wall is that concurrent window -- earliest
worker start to latest worker finish -- so preparation (directory creation,
payload generation, the warmup) stays outside the measurement, while the
pool's fork/spawn skew stays inside it: paying for 256 processes to exist is
part of what --mode procs costs. The slowest worker's own span is printed next
to it, which is the same number whenever the pool starts cleanly.
"""

import argparse
import json
import fcntl
import struct
import os
import random
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import blob_dir_common as C  # noqa: E402

# Blobs written, read and unlinked, untimed, before each level's measured
# phase. Enough to populate the dentry/inode caches and the storage-side
# metadata path without delaying the run; in procs mode the pool it runs on is
# discarded, so the value there is mostly in the server-side caches plus the
# early smoke test of fork + open at this concurrency.
WARMUP_FILES = 16

# Cap on one warmup blob. At the default sizes the warmup writes full-size
# blobs (1M < 8M), so it warms exactly the timed code path; only a large
# --file-size shrinks it, keeping the untimed IO bounded at
# WARMUP_FILES * WARMUP_FILE_SIZE instead of 16 GB on a 1G file run.
WARMUP_FILE_SIZE = 8 << 20

DEFAULT_CONCURRENCY = (256, 128, 64)
CACHE_COOLDOWN_SECONDS = 30.0


# --------------------------------------------------------------------------
# CLI value parsing


_SIZE_UNITS = {
    "": 1,
    "b": 1,
    "k": 1024,
    "kb": 1024,
    "ki": 1024,
    "kib": 1024,
    "m": 1024**2,
    "mb": 1024**2,
    "mi": 1024**2,
    "mib": 1024**2,
    "g": 1024**3,
    "gb": 1024**3,
    "gi": 1024**3,
    "gib": 1024**3,
    "t": 1024**4,
    "tb": 1024**4,
    "ti": 1024**4,
    "tib": 1024**4,
}

_SIZE_RE = re.compile(r"(\d+(?:\.\d+)?)\s*([a-z]*)")


def parse_size(text):
    """'512K' / '16M' / '1G' / '1048576' -> bytes. Binary units, argparse type."""
    matched = _SIZE_RE.fullmatch(str(text).strip().lower())
    if not matched:
        raise argparse.ArgumentTypeError(f"invalid size {text!r} (expected e.g. 512K, 16M, 1G or a byte count)")
    number, unit = matched.group(1), matched.group(2)
    if unit not in _SIZE_UNITS:
        raise argparse.ArgumentTypeError(f"invalid size {text!r}: unknown unit {unit!r}")
    value = int(float(number) * _SIZE_UNITS[unit])
    if value <= 0:
        raise argparse.ArgumentTypeError(f"invalid size {text!r}: must be positive")
    return value


def parse_concurrency(text):
    """'256,128,64' -> [256, 128, 64]. argparse type; the flag may repeat."""
    levels = []
    for part in str(text).split(","):
        part = part.strip()
        if not part:
            continue
        try:
            n = int(part)
        except ValueError:
            raise argparse.ArgumentTypeError(f"invalid concurrency {part!r}") from None
        if n <= 0:
            raise argparse.ArgumentTypeError(f"invalid concurrency {part!r}: must be positive")
        levels.append(n)
    if not levels:
        raise argparse.ArgumentTypeError(f"invalid concurrency {text!r}: no worker counts")
    return levels


def flatten_levels(groups):
    """Flatten repeated --concurrency flags, dropping duplicates (they would
    collide on the per-level directory name and rerun the same thing)."""
    seen = set()
    levels = []
    for group in groups or []:
        for n in group:
            if n not in seen:
                seen.add(n)
                levels.append(n)
    return levels


def build_names(count, seed):
    """Deterministic pseudo-random blob names for one level.

    The 48-bit random tail spreads the meta index uniformly and, together with
    the shuffle, keeps each worker from owning a contiguous slice of the
    namespace -- otherwise c=64 and c=256 would end up with different locality
    and the comparison would measure more than the concurrency knob.
    """
    rng = random.Random(C.content_seed(seed, "names"))
    names = [f"b{i:05d}{rng.getrandbits(48):012x}" for i in range(count)]
    rng.shuffle(names)
    return names


# --------------------------------------------------------------------------
# per-worker accounting


class StageStats:
    """One worker's counters for one stage; picklable, so procs mode can ship
    it back through the result queue (module level class + plain attributes)."""

    def __init__(self):
        self.files = 0
        self.bytes = 0
        self.ios = 0  # pwrite/pread calls == FUSE requests
        self.t_start = None
        self.t_end = None
        # Separate entry setup, optional MANUAL ioctl, data, commit and close.
        self.open_lat = C.LatencyHist()
        self.io_lat = C.LatencyHist()
        self.close_lat = C.LatencyHist()
        self.mode_lat = C.LatencyHist()
        self.sync_lat = C.LatencyHist()
        self.operation_lat = C.LatencyHist()
        self.unlink_lat = C.LatencyHist()

    def merge_from(self, other):
        self.files += other.files
        self.bytes += other.bytes
        self.ios += other.ios
        if other.t_start is not None:
            self.t_start = other.t_start if self.t_start is None else min(self.t_start, other.t_start)
        if other.t_end is not None:
            self.t_end = other.t_end if self.t_end is None else max(self.t_end, other.t_end)
        self.open_lat.merge(other.open_lat)
        self.io_lat.merge(other.io_lat)
        self.close_lat.merge(other.close_lat)
        self.mode_lat.merge(other.mode_lat)
        self.sync_lat.merge(other.sync_lat)
        self.operation_lat.merge(other.operation_lat)
        self.unlink_lat.merge(other.unlink_lat)
        return self


def summarize(results, pool_wall):
    """Merge per-worker stats and derive the timing bases.

    The stage's wall time is the concurrent window: the first busy worker's
    start to the last busy worker's finish. That is what a stopwatch outside
    would see, and it is the throughput basis -- it includes the pool's
    start-up skew (a 256-way fork is not instantaneous), which the slowest
    worker's own span does not; that second number is returned for the detail
    line, and the two only diverge when start-up or finish times are ragged.

    Idle workers (concurrency above --files) are excluded from both: they start
    early and finish instantly, which would only widen the window.
    """
    merged = StageStats()
    for st in results:
        if st is not None:
            merged.merge_from(st)
    busy = [st for st in results if st is not None and st.files]
    if busy:
        wall = max(st.t_end for st in busy) - min(st.t_start for st in busy)
        slowest = max(st.t_end - st.t_start for st in busy)
    else:
        wall = slowest = 0.0
    return merged, wall, slowest, pool_wall


def rate(count, seconds):
    return count / seconds if seconds > 0 else 0.0


def latency_record(hist):
    """Latency histogram as seconds, for the JSON output."""
    return {
        "count": hist.count,
        "mean": hist.mean,
        "min": hist.min,
        "p50": hist.quantile(0.50),
        "p90": hist.quantile(0.90),
        "p99": hist.quantile(0.99),
        "max": hist.max,
    }


def stage_record(st, wall, slowest, pool_wall):
    return {
        "wall": wall,
        "slowest_worker": slowest,
        "pool_wall": pool_wall,
        "files": st.files,
        "bytes": st.bytes,
        "ios": st.ios,
        "throughput_bps": rate(st.bytes, wall),
        "iops": rate(st.ios, wall),
        "files_per_s": rate(st.files, wall),
        "latency": {
            "open": latency_record(st.open_lat),
            "io": latency_record(st.io_lat),
            "close": latency_record(st.close_lat),
            "set_mode": latency_record(st.mode_lat),
            "fsync": latency_record(st.sync_lat),
            "operation": latency_record(st.operation_lat),
            "unlink": latency_record(st.unlink_lat),
        },
    }


# --------------------------------------------------------------------------
# workers (closures: fork mode must not pickle them)


def make_write_worker(
    dir_path,
    names,
    nworkers,
    payload_view,
    io_size,
    odirect=True,
    *,
    storage="file",
    write_entry="direct",
    commit="fsync",
    replace=False,
):
    """Create/replace, write, optionally fsync, then close each file.

    Explicit mode publishes only after all writes succeed. AUTO keeps legacy
    close semantics (a write failure may publish a partial blob). Any failure
    aborts the benchmark. O_DIRECT only affects plain files.
    """
    size = len(payload_view)
    flags = os.O_CREAT | os.O_WRONLY | (os.O_TRUNC if replace else os.O_EXCL) | (C.O_DIRECT if odirect else 0)

    def worker(wid):
        st = StageStats()
        st.t_start = time.perf_counter()
        # interleaved assignment: worker w owns w, w+W, w+2W... of the shuffled
        # list, so no worker gets a contiguous namespace slice
        for idx in range(wid, len(names), nworkers):
            path = C.write_path(os.path.join(dir_path, names[idx]), write_entry)
            t0 = time.perf_counter()
            fd = os.open(path, flags)
            st.open_lat.add(time.perf_counter() - t0)
            try:
                if storage == "blob" and write_entry == "direct" and commit == "fsync":
                    t0 = time.perf_counter()
                    fcntl.ioctl(fd, C._IOW("h", 17, 4), struct.pack("=I", 1))
                    st.mode_lat.add(time.perf_counter() - t0)
                off = 0
                while off < size:
                    t0 = time.perf_counter()
                    n = os.pwrite(fd, payload_view[off : off + min(io_size, size - off)], off)
                    st.io_lat.add(time.perf_counter() - t0)
                    if n <= 0:
                        raise AssertionError(f"pwrite returned {n} at offset {off} of {path}")
                    st.ios += 1
                    st.bytes += n
                    off += n
                if commit == "fsync":
                    t0 = time.perf_counter()
                    os.fsync(fd)
                    st.sync_lat.add(time.perf_counter() - t0)
            finally:
                t0 = time.perf_counter()
                os.close(fd)
                st.close_lat.add(time.perf_counter() - t0)
            st.files += 1
        st.t_end = time.perf_counter()
        return st

    return worker


def make_read_worker(dir_path, names, nworkers, payload_view, io_size, verify, odirect=True):
    """open(O_RDONLY | O_DIRECT) by default - pread in io_size slices - close.

    The file's own size drives the loop (not the configured --file-size), so a
    truncated commit shows up as a short file rather than being papered over.
    With verify, the size must still equal the payload's -- otherwise a short
    read would silently pass the content comparison -- and each chunk is then
    compared against the same offset of the shared payload, byte for byte.

    O_DIRECT on a plain-file read is what makes --storage file pull from storage
    instead of from the page cache, the way a blob read always does.
    """
    payload_size = len(payload_view)
    flags = os.O_RDONLY | (C.O_DIRECT if odirect else 0)

    def worker(wid):
        st = StageStats()
        st.t_start = time.perf_counter()
        for idx in range(wid, len(names), nworkers):
            path = os.path.join(dir_path, names[idx])
            t0 = time.perf_counter()
            fd = os.open(path, flags)
            st.open_lat.add(time.perf_counter() - t0)
            try:
                size = os.fstat(fd).st_size
                if verify and size != payload_size:
                    raise AssertionError(f"{path}: committed size {size} != payload {payload_size}")
                off = 0
                while off < size:
                    t0 = time.perf_counter()
                    chunk = os.pread(fd, min(io_size, size - off), off)
                    st.io_lat.add(time.perf_counter() - t0)
                    if not chunk:
                        raise AssertionError(f"short read at offset {off} of {path}")
                    st.ios += 1
                    st.bytes += len(chunk)
                    if verify:
                        end = off + len(chunk)
                        if end > payload_size:
                            raise AssertionError(f"{path} is larger ({end}) than the shared payload")
                        if chunk != payload_view[off:end]:
                            raise AssertionError(f"content mismatch at offset {off} of {path}")
                    off += len(chunk)
            finally:
                t0 = time.perf_counter()
                os.close(fd)
                st.close_lat.add(time.perf_counter() - t0)
            st.files += 1
        st.t_end = time.perf_counter()
        return st

    return worker


def make_delete_worker(dir_path, names, nworkers, entry):
    """One completed deletion per file; total latency includes session setup/close."""
    def worker(wid):
        st = StageStats()
        st.t_start = time.perf_counter()
        for idx in range(wid, len(names), nworkers):
            started = time.perf_counter()
            if entry == "unlink":
                os.unlink(os.path.join(dir_path, names[idx]))
                st.unlink_lat.add(time.perf_counter() - started)
            else:
                path = os.path.join(dir_path, ".hf3fs_delete", names[idx])
                t0 = time.perf_counter()
                fd = os.open(path, os.O_CREAT | os.O_WRONLY)
                st.open_lat.add(time.perf_counter() - t0)
                try:
                    t0 = time.perf_counter()
                    os.fsync(fd)
                    st.sync_lat.add(time.perf_counter() - t0)
                finally:
                    t0 = time.perf_counter()
                    os.close(fd)
                    st.close_lat.add(time.perf_counter() - t0)
            st.operation_lat.add(time.perf_counter() - started)
            st.files += 1
        st.t_end = time.perf_counter()
        return st

    return worker


# --------------------------------------------------------------------------
# directory lifecycle


def clear_dir(path, names):
    """Unlink the files we know about, then sweep whatever else is left.

    The sweep is expected to find nothing; it exists so a crashed earlier run
    cannot leave a stray entry that would make this run's O_EXCL create fail.
    """
    removed = 0
    for name in names:
        try:
            os.unlink(os.path.join(path, name))
            removed += 1
        except FileNotFoundError:
            pass
    leftover = os.listdir(path)  # the expected-empty sweep; a listdir snapshot is safe to iterate
    for name in leftover:
        os.unlink(os.path.join(path, name))
        removed += 1
    return removed


def reject_stale(path, stale, cleanup, kind):
    """Refuse to reuse a non-empty directory unless --cleanup was given.

    Names are deterministic in --seed, so a leftover from an earlier run would
    collide with this run's O_EXCL create. Saying so beats failing halfway in.
    """
    if not stale:
        return
    if not cleanup:
        sys.exit(
            f"error: {path} already holds {len(stale)} entries (a previous run, or --dir-name reuse).\n"
            "Re-run with --cleanup to delete them, or pick another --dir-name."
        )
    # a listdir snapshot, so unlinking while iterating it is safe
    for name in stale:
        os.unlink(os.path.join(path, name))
    C.print_phase(f"  cleared {len(stale)} stale {kind} entries left by an earlier run")


def open_level_dir(workdir, dir_name, cleanup, storage):
    """Create this level's private directory for `storage` and make sure it is empty.

    Blob and plain-file levels never share a directory, and neither do two
    concurrency levels: the names are drawn from one seeded list, so a blob level
    and a file level would otherwise collide on exactly the same names. Blob
    directories additionally cannot hold subdirectories (mkdir -> EPERM), which
    is why levels are siblings rather than nested for both storages.

    A "file" directory is an ordinary mkdir, so it must NOT be mistaken for a
    blob directory by a later run: the name carries the storage kind.
    """
    if storage == "blob":
        path = C.blob_dir_of(workdir, dir_name)
        C.guard_mount(path)  # fail before any load, on every level
    else:
        path = os.path.join(workdir, dir_name)
        os.makedirs(path, exist_ok=True)
    reject_stale(path, os.listdir(path), cleanup, storage)
    return path


# --------------------------------------------------------------------------
# phases


def run_warmup(args, dir_path, payload, io_size, nworkers, storage):
    """Untimed warmup: create, read and unlink a few files through the same code
    paths the measured phases use.

    Driven through the same worker pool as the measured phases, so procs mode
    also fails here rather than 30 seconds into the timed write if this
    concurrency cannot fork/open. Separate names, so the timed namespace is
    untouched; nothing here is timed.

    The write/read helpers come from make_write_worker/make_read_worker instead
    of C.put/C.get, so the warmup exercises the same open flags as the phase it
    precedes -- including O_DIRECT, and including a plain file's plain write
    path rather than the blob module's.
    """
    count = min(WARMUP_FILES, args.files)
    if count == 0:
        return
    warm_size = min(len(payload), WARMUP_FILE_SIZE)
    warm_view = memoryview(payload)[:warm_size]  # a no-copy slice of the shared payload
    warm_io = min(io_size, warm_size)
    odirect = args.odirect and storage == "file"
    rng = random.Random(C.content_seed(args.seed, "warmup"))
    warm_names = [f"warmup-{i:04d}-{rng.getrandbits(32):08x}" for i in range(count)]
    pool = min(nworkers, count)
    write_one = make_write_worker(
        dir_path, warm_names, pool, warm_view, warm_io, odirect, **write_options(args, storage)
    )
    read_one = make_read_worker(dir_path, warm_names, pool, warm_view, warm_io, args.verify)

    def worker(wid):
        write_one(wid)
        read_one(wid)
        for idx in range(wid, count, pool):
            os.unlink(os.path.join(dir_path, warm_names[idx]))

    C.run_workers(args.mode, pool, worker, desc=f"warmup c={nworkers}", timeout=args.timeout or None)
    C.print_phase(f"  warmup: {count} {storage} files x {C.fmt_bytes(warm_size)} written, read and unlinked (untimed)")


def run_stage(args, label, nworkers, fn):
    """Run one worker function pool-wide and return (merged, wall, slowest, pool).

    Each phase is bounded by --timeout when it is set: a FUSE op that never
    returns is reported as a hung phase instead of stalling the sweep forever.
    A generous default keeps that from firing on a legitimately large run.
    """
    results, pool_wall = C.run_workers(
        args.mode, nworkers, fn, desc=f"{label} c={nworkers}", timeout=args.timeout or None
    )
    st, wall, slowest = summarize(results, pool_wall)[:3]
    return st, wall, slowest, pool_wall


def print_stage(label, st, wall, slowest, pool_wall):
    C.print_phase(
        f"  {label:<5} {st.files} files, {C.fmt_bytes(st.bytes)} in {wall:.2f}s "
        f"(slowest worker {slowest:.2f}s, pool {pool_wall:.2f}s) -> {C.fmt_rate(st.bytes, wall)}, "
        f"{rate(st.ios, wall):.1f} io/s, {rate(st.files, wall):.1f} file/s"
    )
    for name, hist in (
        ("open", st.open_lat),
        ("mode", st.mode_lat),
        ("io", st.io_lat),
        ("fsync", st.sync_lat),
        ("close", st.close_lat),
    ):
        if hist.count:
            C.print_latency(hist, indent=f"         {name:<6} ")


def write_options(args, storage):
    return dict(storage=storage, write_entry=args.write_entry if storage == "blob" else "direct", commit=args.commit)


def prepare_delete_level(args, workdir, base_name, nworkers, names, payload, storage):
    """Create and warm deletion targets outside the later measured delete phase."""
    entry = args.delete_entry
    dir_path = open_level_dir(
        workdir, f"{base_name}_{storage}_delete_{entry}_c{nworkers}", args.cleanup, storage
    )
    C.print_phase(f"c={nworkers} {storage} delete={entry}: {dir_path}")
    io_size = min(args.io_size, len(payload))
    # All deletion methods use the same direct, explicit-commit preparation.
    # Neither --write-entry nor --commit changes the deletion experiment.
    def prepare(case_names, content):
        run_stage(args, "prepare (untimed)", nworkers, make_write_worker(
            dir_path, case_names, nworkers, memoryview(content), min(io_size, len(content)),
            args.odirect and storage == "file", storage=storage, write_entry="direct", commit="fsync"
        ))

    warm_names = [f"delete-warmup-{i}" for i in range(min(WARMUP_FILES, args.files))]
    prepare(warm_names, memoryview(payload)[:WARMUP_FILE_SIZE])
    run_stage(args, "delete warmup (untimed)", nworkers,
              make_delete_worker(dir_path, warm_names, nworkers, entry))
    prepare(names, payload)
    # Verify equivalent, fully committed targets outside timing. The global
    # cooldown before deletion lets the corresponding client/FUSE cache state age out.
    for name in names:
        assert os.stat(os.path.join(dir_path, name)).st_size == len(payload)
    return {
        "concurrency": nworkers, "storage": storage, "workload": "delete",
        "delete_entry": entry, "dir": dir_path, "files": args.files,
        "file_size": len(payload), "effective_io_size": io_size,
        "odirect": args.odirect and storage == "file",
    }


def run_delete_level(args, record, nworkers, names, storage):
    """Measure deletion only after its prepared targets have cooled down."""
    entry = record["delete_entry"]
    dir_path = record["dir"]
    C.print_phase(f"c={nworkers} {storage} delete={entry}: {dir_path}")
    st, wall, slowest, pool_wall = run_stage(
        args, f"delete {entry}", nworkers, make_delete_worker(dir_path, names, nworkers, entry)
    )
    C.print_phase(f"  delete {st.files} files in {wall:.3f}s -> {rate(st.files, wall):.1f} files/s "
                  f"(slowest worker {slowest:.3f}s, pool {pool_wall:.3f}s)")
    for label, hist in (("total", st.operation_lat), ("unlink", st.unlink_lat),
                        ("open", st.open_lat), ("fsync", st.sync_lat), ("close", st.close_lat)):
        if hist.count:
            C.print_latency(hist, indent=f"         {label:<6} ")
    # An unsupported/no-op portal must not produce an apparently fast result.
    for name in names:
        if os.path.exists(os.path.join(dir_path, name)):
            raise AssertionError(f"delete did not remove {name} through {entry}")
    if args.cleanup:
        os.rmdir(dir_path)
    record["delete"] = stage_record(st, wall, slowest, pool_wall)
    return record


def run_write_level(args, workdir, base_name, nworkers, names, payload, storage):
    """Prepare one case and measure its write phase.

    Reads deliberately run later, after every selected write case has completed
    and the global cooldown has elapsed. Keeping the record here preserves one
    logical result without coupling the write and read timing.
    """
    file_size = len(payload)
    io_size = min(args.io_size, file_size)  # effective io size, see main()
    view = memoryview(payload)
    odirect = args.odirect and storage == "file"

    dir_path = open_level_dir(
        workdir,
        f"{base_name}_{storage}_{args.write_entry}_{args.commit}_{args.workload}_c{nworkers}",
        args.cleanup,
        storage,
    )
    capped = " (capped by the file size)" if io_size < args.io_size else ""
    direct = "O_DIRECT" if odirect else ("direct_io" if storage == "blob" else "buffered")
    C.print_phase(
        f"c={nworkers} {storage}: {dir_path}  {args.files} x {C.fmt_bytes(file_size)} "
        f"= {C.fmt_bytes(args.files * file_size)} per stage, io {C.fmt_bytes(io_size)}{capped}, {direct}"
    )

    run_warmup(args, dir_path, payload, io_size, nworkers, storage)

    if args.workload == "replace":
        # Different old bytes/length make a stale target observable with --verify.
        old = memoryview(bytes([payload[0] ^ 255]) * min(4096, file_size))
        prepare = make_write_worker(
            dir_path, names, nworkers, old, min(io_size, len(old)), odirect, **write_options(args, storage)
        )
        run_stage(args, "prepare (untimed)", nworkers, prepare)
        for name in names:
            os.stat(os.path.join(dir_path, name))  # warm real dentries + attrs

    # ---- write ------------------------------------------------------------
    wst, wwall, wslow, wpool = run_stage(
        args,
        "write",
        nworkers,
        make_write_worker(
            dir_path,
            names,
            nworkers,
            view,
            io_size,
            odirect,
            replace=args.workload == "replace",
            **write_options(args, storage),
        ),
    )
    print_stage("write", wst, wwall, wslow, wpool)

    return {
        "concurrency": nworkers,
        "storage": storage,
        "write_entry": args.write_entry if storage == "blob" else "direct",
        "commit": args.commit,
        "workload": args.workload,
        "dir": dir_path,
        "files": args.files,
        "file_size": file_size,
        "effective_io_size": io_size,
        "odirect": odirect,
        "write": stage_record(wst, wwall, wslow, wpool),
    }


def run_read_level(args, record, nworkers, names, payload, storage):
    """Measure the deferred read phase for a completed write record, then clean up."""
    dir_path = record["dir"]
    io_size = record["effective_io_size"]
    view = memoryview(payload)
    record["read_odirect"] = True
    C.print_phase(f"c={nworkers} {storage}: deferred read O_DIRECT from {dir_path}")

    # ---- read -------------------------------------------------------------
    rst, rwall, rslow, rpool = run_stage(
        args,
        "read",
        nworkers,
        make_read_worker(dir_path, names, nworkers, view, io_size, args.verify),
    )
    print_stage("read", rst, rwall, rslow, rpool)

    if args.cleanup:
        removed = clear_dir(dir_path, names)
        os.rmdir(dir_path)  # a blob dir is a real meta inode, and a file dir a real dir: rmdir works once empty
        C.print_phase(f"  cleaned up {removed} {storage} files and removed {dir_path}")
    else:
        C.print_phase(f"  kept {args.files} {storage} files in {dir_path} (rerun with --cleanup to delete)")

    record["read"] = stage_record(rst, rwall, rslow, rpool)
    return record


# --------------------------------------------------------------------------
# report


def print_table(title, headers, rows):
    """Aligned table; widths are computed from the content, so a wide rate or
    a long latency never pushes a column out of line."""
    widths = [max([len(str(headers[i]))] + [len(str(row[i])) for row in rows]) for i in range(len(headers))]

    def line(cells):
        return "  ".join(str(cell).rjust(widths[i]) for i, cell in enumerate(cells))

    print()
    print(title)
    print(line(headers))
    print("-" * (sum(widths) + 2 * (len(widths) - 1)))
    for row in rows:
        print(line(row))


def _throughput(rec, stage):
    """bytes/wall for one stage of one record, 0.0 when nothing was measured."""
    st = rec[stage]
    return st["bytes"] / st["wall"] if st["wall"] else 0.0


def _ratio(blob, file, stage):
    """blob/file throughput ratio for one stage, 'n/a' when either side is empty."""
    b, f = _throughput(blob, stage), _throughput(file, stage)
    return f"{b / f:.2f}x" if f else "n/a"


def print_delete_report(records):
    if not records:
        return
    rows = []
    for rec in records:
        st = rec["delete"]
        latency = st["latency"]
        rows.append([
            rec["concurrency"], rec["storage"], rec["delete_entry"], st["files"],
            f"{st['files_per_s']:.1f}",
            C.fmt_ms(latency["operation"]["p50"]), C.fmt_ms(latency["operation"]["p99"]),
            *[C.fmt_ms(latency[k]["p50"]) if latency[k]["count"] else "n/a"
              for k in ("unlink", "open", "fsync", "close")],
        ])
    print_table("========== deletion comparison ==========",
                ["conc", "storage", "delete", "files", "files/s", "total-p50", "total-p99",
                 "unlink-p50", "open-p50", "fsync-p50", "close-p50"], rows)
    ratios = []
    for conc in dict.fromkeys(rec["concurrency"] for rec in records):
        group = {(r["storage"], r["delete_entry"]): r["delete"]["files_per_s"]
                 for r in records if r["concurrency"] == conc}
        for key, value in group.items():
            if key == ("blob", "fsync") and group.get(("blob", "unlink")):
                ratios.append([conc, "blob fsync / blob unlink", f"{value / group['blob', 'unlink']:.2f}x"])
            if key[0] == "blob" and group.get(("file", "unlink")):
                ratios.append([conc, f"blob {key[1]} / file unlink", f"{value / group['file', 'unlink']:.2f}x"])
    if ratios:
        print_table("========== deletion throughput ratios ==========", ["conc", "comparison", "files/s ratio"], ratios)
    print("  total latency includes open + fsync + close for sessions, or one unlink call.")
    print("  prepopulation, warmup, target stat and deletion verification are outside timing.")
    print("  file unlink measures namespace removal; blob deletion also performs storage cleanup.")


def print_report(records, io_size, effective_io, file_size, odirect):
    print_delete_report([rec for rec in records if rec["workload"] == "delete"])
    records = [rec for rec in records if rec["workload"] != "delete"]
    if not records:
        return
    headers = [
        "conc",
        "storage",
        "entry",
        "workload",
        "files",
        "data",
        "write",
        "w-open-p50",
        "w-open-p99",
        "w-io/s",
        "w-p50",
        "w-p99",
        "read",
        "r-open-p50",
        "r-open-p99",
        "r-io/s",
        "r-p50",
        "r-p99",
    ]
    rows = []
    for rec in records:
        write, read = rec["write"], rec["read"]
        label = rec["storage"] + ("+O_DIRECT" if rec["odirect"] else "")
        rows.append(
            [
                rec["concurrency"],
                label,
                rec["write_entry"],
                rec["workload"],
                rec["files"],
                C.fmt_bytes(write["bytes"]),
                C.fmt_rate(write["bytes"], write["wall"]),
                C.fmt_ms(write["latency"]["open"]["p50"]),
                C.fmt_ms(write["latency"]["open"]["p99"]),
                f"{write['iops']:.1f}",
                C.fmt_ms(write["latency"]["io"]["p50"]),
                C.fmt_ms(write["latency"]["io"]["p99"]),
                C.fmt_rate(read["bytes"], read["wall"]),
                C.fmt_ms(read["latency"]["open"]["p50"]),
                C.fmt_ms(read["latency"]["open"]["p99"]),
                f"{read['iops']:.1f}",
                C.fmt_ms(read["latency"]["io"]["p50"]),
                C.fmt_ms(read["latency"]["io"]["p99"]),
            ]
        )
    print_table("========== concurrency sweep ==========", headers, rows)

    # The comparison only means something where both storages ran at a level.
    by_level = {}
    for rec in records:
        by_level.setdefault((rec["concurrency"], rec["workload"]), {})[(rec["storage"], rec["write_entry"])] = rec
    pairs = [
        (key[0], v[("blob", entry)], v[("file", "direct")])
        for key, v in sorted(by_level.items(), reverse=True)
        for entry in ("direct", "atomic-put")
        if ("blob", entry) in v and ("file", "direct") in v
    ]
    if pairs:
        print_table(
            "========== blob vs file (throughput, and blob/file ratio) ==========",
            ["conc", "entry", "workload", "blob write", "file write", "w x", "blob read", "file read", "r x"],
            [
                [
                    conc,
                    blob["write_entry"],
                    blob["workload"],
                    C.fmt_rate(blob["write"]["bytes"], blob["write"]["wall"]),
                    C.fmt_rate(file["write"]["bytes"], file["write"]["wall"]),
                    _ratio(blob, file, "write"),
                    C.fmt_rate(blob["read"]["bytes"], blob["read"]["wall"]),
                    C.fmt_rate(file["read"]["bytes"], file["read"]["wall"]),
                    _ratio(blob, file, "read"),
                ]
                for conc, blob, file in pairs
            ],
        )

    by_entry = {}
    for rec in records:
        key = (rec["concurrency"], rec["storage"], rec["write_entry"])
        by_entry.setdefault(key, {})[rec["workload"]] = rec
    replacements = [v for v in by_entry.values() if "create" in v and "replace" in v]
    if replacements:
        rows = []
        for pair in replacements:
            create, replace = pair["create"], pair["replace"]
            cw, rw = create["write"], replace["write"]
            create_rate = _throughput(create, "write")
            ratio = f"{_throughput(replace, 'write') / create_rate:.2f}x" if create_rate else "n/a"
            rows.append(
                [
                    create["concurrency"],
                    create["storage"],
                    create["write_entry"],
                    C.fmt_rate(cw["bytes"], cw["wall"]),
                    C.fmt_rate(rw["bytes"], rw["wall"]),
                    ratio,
                    C.fmt_ms(cw["latency"]["open"]["p50"]),
                    C.fmt_ms(rw["latency"]["open"]["p50"]),
                    C.fmt_ms(cw["latency"]["fsync"]["p50"]) if cw["latency"]["fsync"]["count"] else "n/a",
                    C.fmt_ms(rw["latency"]["fsync"]["p50"]) if rw["latency"]["fsync"]["count"] else "n/a",
                ]
            )
        print_table(
            "========== replace vs create (write throughput, replace/create ratio; latency p50) ==========",
            [
                "conc",
                "storage",
                "entry",
                "create write",
                "replace write",
                "w x",
                "create open",
                "replace open",
                "create fsync",
                "replace fsync",
            ],
            rows,
        )

    print()
    print("notes:")
    print("  create and replace use independent directories; replacement prepopulation and")
    print("    target stat warmup are outside the timed write phase")
    print("  throughput = bytes / wall, where wall is the concurrent window: the first")
    print("    busy worker's start to the last one's finish (pool start-up included; the")
    print("    slowest worker's own span is in the per-level detail above)")
    print("  io/s counts one pwrite or pread per request -- one FUSE request, of the")
    print(f"    effective io size {C.fmt_bytes(effective_io)}; open/close latency is in the detail above")
    if effective_io < io_size:
        print(
            f"  --io-size {C.fmt_bytes(io_size)} exceeds --file-size {C.fmt_bytes(file_size)}, so every "
            f"IO is capped at {C.fmt_bytes(effective_io)} (one IO per file)"
        )
    has_file = any(rec["storage"] == "file" for rec in records)
    if has_file:
        print("  reads use O_DIRECT for both storages and measure the storage path.")
        if odirect:
            print("  plain-file writes also use O_DIRECT; blob entries are always direct_io.")
        else:
            print("  plain-file writes use the page cache; use --odirect for direct writes too.")


def write_json(path, doc):
    text = json.dumps(doc, indent=2)
    if path == "-":
        print(text)
        return
    with open(path, "w") as f:
        f.write(text + "\n")
    C.print_phase(f"json written to {path}")


def main():
    parser = argparse.ArgumentParser(
        description="Random create/read/delete benchmark for blob directories, swept over concurrency.",
        epilog="Delete workloads always remove their files. Other blobs are kept unless --cleanup is given (--keep, from the shared option set, "
        "means the same thing here and is the default).",
    )
    C.add_common_args(parser)
    parser.add_argument("--files", type=int, default=10000, help="blobs per level (default: 10000)")
    parser.add_argument(
        "--file-size",
        type=parse_size,
        default=parse_size("1M"),
        metavar="SIZE",
        help="blob size, e.g. 512K/16M/1G or bytes (default: 1M)",
    )
    parser.add_argument(
        "--io-size",
        type=parse_size,
        default=parse_size("16M"),
        metavar="SIZE",
        help="bytes per pwrite/pread, i.e. per FUSE IO; capped at the file size (default: 16M)",
    )
    parser.add_argument(
        "--concurrency",
        type=parse_concurrency,
        action="append",
        default=None,
        metavar="LIST",
        help="comma separated worker counts, repeatable; each level runs its own "
        "write and later read in its own blob directory (default: 256,128,64)",
    )
    parser.add_argument(
        "--verify",
        action="store_true",
        help="compare every read against the shared payload; slower, and correctness is "
        "covered by blob_dir_stress_rw.py / blob_dir_stress_race.py (default: off)",
    )
    parser.add_argument(
        "--cleanup",
        action="store_true",
        help="delete each level's files and its blob directory when that level finishes, and "
        "clear stale entries from a pinned --dir-name (default: keep write/read files and "
        "empty deletion directories)",
    )
    parser.add_argument(
        "--storage",
        choices=("both", "blob", "file"),
        default="both",
        help="what to benchmark: selected blob write entries, plain regular files, or both "
        "(plain files run once per workload/level; the report adds a ratio for each blob entry)",
    )
    parser.add_argument(
        "--commit",
        choices=("fsync", "auto"),
        default="fsync",
        help="fsync: explicit commit for both paths; auto: legacy close commit",
    )
    parser.add_argument(
        "--workload",
        choices=("both", "create", "replace", "delete", "all"),
        default="all",
        help="all runs create, replace and delete (default); both compares new files and "
        "replacements only; delete compares deletion APIs",
    )
    parser.add_argument(
        "--delete-entry", choices=("both", "unlink", "fsync"), default="both",
        help="blob deletion API for --workload delete/all: unlink or .hf3fs_delete CREATE+fsync; "
             "both compares them (default). Plain files always use unlink",
    )
    parser.add_argument(
        "--odirect",
        action=argparse.BooleanOptionalAction,
        default=True,
        help="open plain-file writes with O_DIRECT (default: enabled; reads always use O_DIRECT). "
        "Blob entries are direct_io unconditionally",
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=3600.0,
        help="abort a phase after this many seconds (0 = no limit); a hung FUSE op is "
        "reported instead of stalling the sweep forever. Generous by default, since a "
        "real level legitimately runs for minutes",
    )
    parser.add_argument(
        "--cooldown-seconds",
        type=float,
        default=CACHE_COOLDOWN_SECONDS,
        help="untimed delay between the global write/read phases and, when deletion is selected, "
        "between read/delete (default: 30)",
    )
    parser.add_argument(
        "--json",
        default=None,
        metavar="PATH",
        help="write the raw per-level results as JSON to PATH ('-' for stdout), for plotting",
    )
    args = parser.parse_args()

    if args.workload != "delete" and args.write_entry == "atomic-put" and args.storage == "file":
        parser.error("--write-entry atomic-put requires blob storage")
    if args.workload != "delete" and args.storage != "file" and args.write_entry != "direct" and args.commit != "fsync":
        parser.error("atomic-put requires --commit fsync; use --write-entry direct for --commit auto")
    if args.files <= 0:
        parser.error("--files must be positive")
    if args.cooldown_seconds < 0:
        parser.error("--cooldown-seconds must not be negative")
    levels = flatten_levels(args.concurrency) or list(DEFAULT_CONCURRENCY)

    workdir = os.path.realpath(args.workdir)
    os.makedirs(workdir, exist_ok=True)
    # resolve_workdir() would create a base blob directory that no level ever
    # uses (each level needs its own, see open_level_dir), so only its path and
    # name halves are mirrored here. Each level's directory is created and
    # guard_mount()-checked in open_level_dir before it is used.
    # run_dir_name() gives this run a fresh base unless --dir-name pinned one, so
    # re-running does not land on the previous run's levels.
    base_name = C.run_dir_name(args)

    file_size = args.file_size
    effective_io = min(args.io_size, file_size)
    per_level = args.files * file_size

    C.print_phase(
        f"blob_dir_bench: {args.files} x {C.fmt_bytes(file_size)} = {C.fmt_bytes(per_level)} "
        f"per stage, io {C.fmt_bytes(effective_io)}"
    )
    if effective_io < args.io_size:
        C.print_phase(
            f"  note: --io-size {C.fmt_bytes(args.io_size)} > --file-size {C.fmt_bytes(file_size)}; "
            f"each IO is capped at {C.fmt_bytes(effective_io)} (one IO per file at most)"
        )
    storages = ("blob", "file") if args.storage == "both" else (args.storage,)
    workloads = (("create", "replace", "delete") if args.workload == "all" else
                 ("create", "replace") if args.workload == "both" else (args.workload,))
    cases = []
    for workload in workloads:
        for storage in storages:
            if workload == "delete":
                entries = (("unlink",) if storage == "file" else
                           ("unlink", "fsync") if args.delete_entry == "both" else (args.delete_entry,))
                for entry in entries:
                    case = argparse.Namespace(**vars(args))
                    case.workload = workload
                    case.delete_entry = entry
                    cases.append((storage, case))
                continue
            for case in C.write_cases(args, storage=storage):
                case.workload = workload
                cases.append((storage, case))
    C.print_phase(
        f"mode={args.mode} levels={levels} storage={args.storage} odirect={args.odirect} "
        f"verify={args.verify} cleanup={args.cleanup} seed={args.seed} workdir={workdir} "
        f"write_entry={args.write_entry} commit={args.commit} workload={args.workload} "
        f"delete_entry={args.delete_entry} cooldown={args.cooldown_seconds:.1f}s"
    )
    if args.odirect and args.storage != "file":
        C.print_phase("  note: --odirect only affects plain files; blob entries are direct_io regardless")
    C.print_phase(
        f"about to run write/read or delete across "
        f"{len(levels)} level(s) x {len(cases)} case(s); "
        f"all writes run before reads; Ctrl-C leaves the data behind unless --cleanup is used"
    )

    # Built once, before any fork: children inherit it copy-on-write and never
    # write to it, so a 256-worker procs run at a 16M io size shares one 16M
    # buffer instead of allocating 4 GiB. It is also the --verify reference.
    payload = C.fill_content(file_size, C.content_seed("blob_dir_bench", args.seed))
    names = build_names(args.files, args.seed)

    write_cases = [(storage, case) for storage, case in cases if case.workload != "delete"]
    delete_cases = [(storage, case) for storage, case in cases if case.workload == "delete"]
    records = []
    pending_reads = []
    pending_deletes = []
    try:
        # Keep all measured writes ahead of every measured read. Besides making
        # the phases easier to compare, this prevents a case from immediately
        # reading data it has just placed in the client/FUSE cache.
        for nworkers in levels:
            # blob first, so a --storage both run has the blob row available for
            # comparison even if the plain-file half is cut short.
            for storage, case in write_cases:
                record = run_write_level(case, workdir, base_name, nworkers, names, payload, storage)
                records.append(record)
                pending_reads.append((case, record, nworkers, storage))

        # Delete targets need writes of their own, but that setup is never part
        # of the deletion metric. Prepare every target before the first
        # cooldown so the later delete phase is also separated from preparation.
        for nworkers in levels:
            for storage, case in delete_cases:
                record = prepare_delete_level(case, workdir, base_name, nworkers, names, payload, storage)
                records.append(record)
                pending_deletes.append((case, record, nworkers, storage))

        if pending_reads:
            C.print_phase(
                f"write phase complete; cooling down for {args.cooldown_seconds:.1f}s before the read phase"
            )
            time.sleep(args.cooldown_seconds)
            for case, record, nworkers, storage in pending_reads:
                run_read_level(case, record, nworkers, names, payload, storage)

        if pending_deletes:
            phase = "read phase" if pending_reads else "delete preparation"
            C.print_phase(
                f"{phase} complete; cooling down for {args.cooldown_seconds:.1f}s before the delete phase"
            )
            time.sleep(args.cooldown_seconds)
            for case, record, nworkers, storage in pending_deletes:
                run_delete_level(case, record, nworkers, names, storage)
    except C.WorkerError as ex:
        print(f"error: {ex}", file=sys.stderr)
        return 1
    except KeyboardInterrupt:
        print("interrupted", file=sys.stderr)
        return 130

    print_report(records, args.io_size, effective_io, file_size, args.odirect)

    if args.json:
        write_json(
            args.json,
            {
                "meta": {
                    "timestamp": time.strftime("%Y-%m-%dT%H:%M:%S"),
                    "hostname": os.uname().nodename,
                    "mode": args.mode,
                    "storage": args.storage,
                    "write_entry": args.write_entry,
                    "commit": args.commit,
                    "workload": args.workload,
                    "delete_entry": args.delete_entry,
                    "storages": list(storages),
                    "odirect": args.odirect,
                    "workdir": workdir,
                    "dir_name": base_name,
                    "files": args.files,
                    "file_size": file_size,
                    "io_size": args.io_size,
                    "effective_io_size": effective_io,
                    "verify": args.verify,
                    "cleanup": args.cleanup,
                    "cooldown_seconds": args.cooldown_seconds,
                    "seed": args.seed,
                    "levels": levels,
                },
                "levels": records,
            },
        )
    return 0


if __name__ == "__main__":
    sys.exit(main())
