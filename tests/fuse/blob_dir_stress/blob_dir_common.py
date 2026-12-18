#!/usr/bin/env python3
"""Shared plumbing for the blob directory stress tests.

Three scripts build on this module:

  blob_dir_stress_rw.py    many files, random read/write under a per-file
                           read-write lock (no concurrent read+write, no
                           concurrent writes on one file)
  blob_dir_stress_race.py  few files, many workers racing on whole-blob
                           replacement; the survivor must be one intact version
  blob_dir_bench.py        random create/read of many files, tunable concurrency

Blob directory semantics these tests must respect (tests/fuse/test_blob_dir.py):

  * --write-entry both (default) runs direct and atomic-put in separate dirs.
    Direct writes to the real name; atomic-put writes through .hf3fs_put
    and explicitly fsyncs before closing. Reads, stat and unlink always use the
    real name. The direct helpers use AUTO close
    commits; the benchmark defaults to MANUAL + explicit fsync for both entries.
    Each session writes a private generation, with no in-place update.
  * Rewriting an existing entry (put(..., excl=False) below) starts a private
    generation via direct O_TRUNC OPEN or atomic-put CREATE and replaces the
    committed one at commit time.
  * Concurrent replacements may succeed as Published or Superseded. The final
    content is one complete Published generation; return order does not select
    the winner. Superseded success need not publish its own generation.
  * Entries are direct_io, no page cache, and every read hits storage.
  * A read fd pins the generation selected by its first nonempty read. If that generation is
    replaced and reclaimed the read fails with ESTALE, or ENOENT when compatibility is enabled;
    it never returns mixed content.
  * The blob directory is a real meta inode. Blob files and each directory's
    .hf3fs_put portal are virtual.

Worker pools come in two flavours, selected by --mode: threads (default) and
forked processes. A blob put session is per open() file handle, so both models
exercise genuinely independent sessions; processes additionally get their own
fd table and lock_owner, which is what a real multi-client workload looks like.
"""

import argparse
import contextlib
import errno
import fcntl
import json
import math
import os
import random
import secrets
import sys
import threading
import time

# --------------------------------------------------------------------------
# blob directory ioctls (mirrors tests/fuse/test_blob_dir.py)


def _IOW(ioc_type, nr, size):
    return (1 << 30) | (size << 16) | (ord(ioc_type) << 8) | nr


BLOB_DIR_XATTR = "hf3fs.blob_dir"
ATOMIC_PUT_DIR = ".hf3fs_put"

# O_DIRECT, for putting a plain-file benchmark on the same direct_io footing as
# blob entries (which bypass the page cache unconditionally). 0 where the
# platform has no O_DIRECT, so callers can OR it in unconditionally: on such a
# platform the "direct" run is simply a cached one.
O_DIRECT = getattr(os, "O_DIRECT", 0)


def create_blob_dir(parent, name, perm=0o755, chunk_size=0, stripe_size=0, chain_table_id=0):
    """Create a blob directory with the HF3FS_IOC_CREATE_BLOB_DIR ioctl.

    The ioctl carries a variable-length JSON document, so the command's size
    field is the payload length, rebuilt on every call. Layout keys travel
    together: a partial explicit layout is rejected by the daemon.
    """
    doc = {"name": name, "perm": perm}
    if chunk_size or stripe_size or chain_table_id:
        doc.update(chunkSize=chunk_size, stripeSize=stripe_size, chainTableId=chain_table_id)
    payload = json.dumps(doc).encode()
    fd = os.open(parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.ioctl(fd, _IOW("h", 16, len(payload)), payload)
    finally:
        os.close(fd)


def blob_dir_of(parent, name, **kwargs):
    """Create (once) and return the path of a blob directory under `parent`."""
    path = os.path.join(parent, name)
    try:
        create_blob_dir(parent, name, **kwargs)
    except OSError as ex:
        if ex.errno != errno.EEXIST:
            raise
    return path


def is_blob_dir(path):
    try:
        return os.getxattr(path, BLOB_DIR_XATTR) == b"1"
    except OSError:
        return False


@contextlib.contextmanager
def expect_errno(*codes):
    try:
        yield
    except OSError as ex:
        assert ex.errno in codes, f"expected errno {codes}, got {ex.errno} ({ex})"
    else:
        raise AssertionError(f"expected OSError with errno {codes}, nothing raised")


# --------------------------------------------------------------------------
# the blob ops: put / replace / get


def write_at(fd, data, off=0, io_size=None):
    """pwrite `data` starting at absolute offset `off`, in io_size slices.

    One slice is one FUSE WRITE, so io_size is the knob the benchmark turns.
    memoryview keeps this copy-free, which matters for multi-MB payloads.
    """
    view = memoryview(data)
    done = 0
    step = io_size or len(data)
    while done < len(view):
        n = os.pwrite(fd, view[done : done + step], off + done)
        assert n > 0, "pwrite returned 0"
        done += n
    return off + done


def read_all(fd, size, io_size=None, off=0):
    """pread `size` bytes from `off` in io_size slices; short reads are fatal."""
    step = io_size or size
    parts = []
    done = 0
    while done < size:
        b = os.pread(fd, min(step, size - done), off + done)
        if not b:
            raise AssertionError(f"short read: got {done} of {size} bytes at offset {off}")
        parts.append(b)
        done += len(b)
    return b"".join(parts)


def write_path(path, write_entry):
    """Map a real target path to the selected write entry."""
    if write_entry == "atomic-put":
        return os.path.join(os.path.dirname(path), ATOMIC_PUT_DIR, os.path.basename(path))
    if write_entry == "direct":
        return path
    raise ValueError(f"expected a single write entry, got {write_entry!r}")


def put(path, data, excl=False, io_size=None, *, write_entry="direct"):
    """Create or replace a real target through the selected write entry.

    excl=True is the O_EXCL create of a fresh blob; excl=False is the
    O_CREAT|O_TRUNC replacement of an existing entry, or a plain create if the
    name is free. Direct sessions commit on close. Atomic-put sessions require
    fsync after all writes succeed; closing without it aborts the private put.
    """
    flags = os.O_CREAT | os.O_WRONLY | (os.O_EXCL if excl else os.O_TRUNC)
    fd = os.open(write_path(path, write_entry), flags)
    try:
        write_at(fd, data, 0, io_size)
        if write_entry == "atomic-put":
            os.fsync(fd)
    finally:
        os.close(fd)


def put_into(path, data, excl=False, io_size=None, *, write_entry="direct"):
    """Like put(), but returns the blob's stat taken after the commit."""
    put(path, data, excl=excl, io_size=io_size, write_entry=write_entry)
    return os.stat(path)


def get(path, io_size=None):
    """Read a whole blob by path."""
    fd = os.open(path, os.O_RDONLY)
    try:
        return read_all(fd, os.fstat(fd).st_size, io_size)
    finally:
        os.close(fd)


def try_get(path, io_size=None):
    """Read a whole blob; returns None if its name is absent or generation was replaced (ENOENT/ESTALE).

    A concurrent mutation can race the first read or reclaim a pinned generation.
    Attribute-cache staleness is outside this helper's error handling.
    """
    try:
        return get(path, io_size)
    except OSError as ex:
        if ex.errno in (errno.ENOENT, errno.ESTALE):
            return None
        raise


# --------------------------------------------------------------------------
# deterministic content


def fill_content(size, seed):
    """Deterministic pseudo-random bytes; regenerating from (size, seed)
    reproduces the buffer exactly, so tests can verify without storing it."""
    return random.Random(seed).randbytes(size)


def content_seed(*parts):
    """A stable 64-bit seed from a tuple of ints/strings (order sensitive)."""
    h = 0xCBF29CE484222325
    for p in parts:
        for b in str(p).encode():
            h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h


# --------------------------------------------------------------------------
# per-file reader-writer locks


class _PlainCounter:
    """A counter with the same .value surface as multiprocessing.Value."""

    __slots__ = ("value",)

    def __init__(self):
        self.value = 0


class _RWLock:
    """Reader-preferring reader-writer lock over two mutual-exclusion locks.

    Readers overlap -- the first one takes the writer lock, the last one
    releases it -- so concurrent reads of one file proceed in parallel while a
    writer excludes everything. Writers are admitted in FIFO order of arrival at
    the writer lock; sustained read traffic can starve a writer, which is
    acceptable here because every workload is finite.
    """

    __slots__ = ("_mutex", "_wlock", "_readers")

    def __init__(self, lock_factory, counter_factory):
        self._mutex = lock_factory()
        self._wlock = lock_factory()
        self._readers = counter_factory()

    @contextlib.contextmanager
    def read(self):
        with self._mutex:
            self._readers.value += 1
            if self._readers.value == 1:
                self._wlock.acquire()
        try:
            yield
        finally:
            with self._mutex:
                self._readers.value -= 1
                if self._readers.value == 0:
                    self._wlock.release()

    @contextlib.contextmanager
    def write(self):
        self._wlock.acquire()
        try:
            yield
        finally:
            self._wlock.release()


class RWLockPool:
    """Striped per-file reader-writer locks, usable across processes.

    Test 1 must never run a read and a write of one blob at the same time, and
    never two writes, while still allowing concurrent reads. Locking is the
    natural way to express that, but a *file-based* lock is not available: the
    mount under test is FUSE-backed and implements neither flock nor POSIX
    record locks, so a lock file would fail with ENOSYS/EOPNOTSUPP.

    So the locks are not files at all. The parent allocates them before forking
    and the children inherit them through fork, which shares the semaphores --
    cross-process mutual exclusion with no filesystem support and no lock
    server. Allocate the pool *before* calling run_workers(); a pool built
    inside a child would be private to that child and would serialize nothing.

    Striping bounds the number of kernel semaphores: file i uses stripe
    i % nstripes, so the cost is independent of the file count. Two files
    sharing a stripe are needlessly serialized, never unsafely concurrent, so
    the correctness argument is unchanged. Pass nstripes=nfiles for exact
    per-file locking when the file count is small enough to afford it (two
    semaphores per file).
    """

    def __init__(self, mode, nstripes, nfiles=None):
        nstripes = max(1, min(nstripes, nfiles) if nfiles else nstripes)
        if mode == "threads":
            self._locks = [_RWLock(threading.Lock, _PlainCounter) for _ in range(nstripes)]
        elif mode == "procs":
            import multiprocessing as mp

            ctx = mp.get_context("fork")
            # ctx.Lock() must be built in the parent: fork shares it, any later
            # construction would not.
            self._locks = [_RWLock(ctx.Lock, lambda: ctx.Value("l", 0)) for _ in range(nstripes)]
        else:
            raise ValueError(f"unknown mode {mode!r}")
        self.nstripes = nstripes

    def _stripe(self, index):
        return self._locks[index % self.nstripes]

    def read(self, index):
        """Shared access to file `index`: overlaps other readers, blocks writers."""
        return self._stripe(index).read()

    def write(self, index):
        """Exclusive access to file `index`: blocks readers and other writers."""
        return self._stripe(index).write()


# --------------------------------------------------------------------------
# worker pool: threads or forked processes


class WorkerError(RuntimeError):
    """A worker raised; carries the worker id and the remote traceback."""


def _worker_entry(fn, wid, out):
    try:
        out.put((wid, "ok", fn(wid)))
    except BaseException:  # noqa: BLE001 - the traceback is the payload
        import traceback

        out.put((wid, "err", traceback.format_exc()))


def _detach_process(proc):
    """Drop `proc` from multiprocessing's active-children registry.

    Interpreter shutdown joins every non-daemon child, so a worker wedged in an
    uninterruptible wait would hang the parent *at exit* -- after the harness has
    already decided to give up on it and report the hang. Unregistering it is the
    only way to stop that join. This reaches into a private structure, hence the
    guard: failing to detach degrades to the old behaviour (a possible hang at
    exit), never to a wrong result.
    """
    try:
        from multiprocessing import process as mp_process

        mp_process._children.discard(proc)
    except Exception:  # noqa: BLE001 - best effort, see the docstring
        pass


def run_workers(mode, nworkers, fn, desc=None, timeout=None):
    """Run fn(worker_id) on `nworkers` threads or forked processes.

    Returns (results, elapsed) with per-worker return values in worker-id order
    (None for workers that returned nothing). Raises WorkerError if any worker
    raised -- reporting the first failing workers' tracebacks -- or if the run
    did not finish within `timeout` seconds.

    Fork mode is the interesting one for blob dirs: each process has its own fd
    table and lock_owner, so 256 of them look like 256 clients rather than 256
    handles inside one client.

    The timeout matters more than it looks: the failure a blob stress test is
    most likely to hit is a *hang* (a FUSE op that never returns, or threads
    deadlocked on a lock one of them died holding), and a harness that hangs
    silently is worse than one that reports. Timed-out workers in fork mode are
    terminated; in thread mode they are daemons, so the process can still exit
    once the error is reported.
    """
    if nworkers <= 0:
        raise ValueError("nworkers must be positive")
    started = time.time()
    if mode == "threads":
        results = [None] * nworkers
        errors = []
        lock = threading.Lock()

        def run_one(wid):
            try:
                results[wid] = fn(wid)
            except BaseException:  # noqa: BLE001
                import traceback

                with lock:
                    errors.append((wid, traceback.format_exc()))

        # daemon=True so a worker stuck in a FUSE call cannot keep the
        # interpreter alive after the timeout below has been reported.
        pool = [threading.Thread(target=run_one, args=(i,), daemon=True) for i in range(nworkers)]
        for t in pool:
            t.start()
        deadline = None if timeout is None else started + timeout
        for i, t in enumerate(pool):
            t.join(None if deadline is None else max(0.0, deadline - time.time()))
            if t.is_alive():
                errors.append((i, f"worker still running after {timeout}s (hung, not reported)"))
        if errors:
            raise WorkerError(_format_errors(desc, errors))
    elif mode == "procs":
        import multiprocessing as mp
        import queue

        ctx = mp.get_context("fork")
        out = ctx.Queue()
        procs = [ctx.Process(target=_worker_entry, args=(fn, i, out), daemon=False) for i in range(nworkers)]
        for p in procs:
            p.start()
        results = [None] * nworkers
        errors = []
        got = set()
        deadline = None if timeout is None else started + timeout
        # A worker that dies without putting a result (segfault, OOM kill, or a
        # FUSE hang that kills the client) would otherwise block this get()
        # forever, which is exactly the failure a stress test is meant to
        # *report* rather than hang on. Poll instead, and give up once no
        # worker is left alive to produce anything -- or once the overall
        # deadline passes, which covers workers that are alive but stuck.
        timed_out = False
        while len(got) < nworkers:
            try:
                wid, status, payload = out.get(timeout=1.0)
            except queue.Empty:
                if deadline is not None and time.time() > deadline:
                    timed_out = True
                    errors.append((-1, f"run did not finish within {timeout}s; terminating stuck workers"))
                    break
                if any(p.is_alive() for p in procs):
                    continue
                break
            got.add(wid)
            if status == "ok":
                results[wid] = payload
            else:
                errors.append((wid, payload))
        # Reap what is left. A worker still alive here is stuck -- and the wedge
        # this harness exists to report is a FUSE op in an uninterruptible
        # kernel wait (D state), where SIGKILL stays pending until the syscall
        # finally returns. Such a process cannot be collected at all, so the
        # reap must itself be bounded: signal everyone at once, wait against a
        # single shared deadline, and give up on the remainder rather than
        # blocking on it. Per-process joins against a fresh 30s timeout each
        # would turn a 64-worker hang into half an hour of silence -- the
        # opposite of the point.
        for p in procs:
            if p.is_alive():
                p.kill()  # SIGKILL; a no-op on one that has already exited
        wedged = []
        reap_deadline = time.time() + 15.0
        for i, p in enumerate(procs):
            if p.is_alive():
                p.join(timeout=max(0.0, reap_deadline - time.time()))
            if p.is_alive():
                wedged.append(i)
                _detach_process(p)
            elif i not in got and not timed_out:
                errors.append((i, f"worker process exited with code {p.exitcode} without a result"))
        if wedged:
            # Only worth listing when the run itself did not already time out;
            # otherwise the run-level message above is the actionable one.
            if not timed_out:
                errors.append(
                    (
                        -1,
                        f"{len(wedged)} worker(s) wedged in an uninterruptible wait and could "
                        f"not be reaped (pids {[procs[i].pid for i in wedged][:8]}); they may "
                        f"outlive this process",
                    )
                )
        if errors:
            raise WorkerError(_format_errors(desc, errors))
    else:
        raise ValueError(f"unknown mode {mode!r}")
    return results, time.time() - started


def _format_errors(desc, errors):
    head = f"{len(errors)} worker(s) failed"
    if desc:
        head += f" ({desc})"
    parts = [head]
    for wid, tb in errors[:5]:
        # a negative worker id is a run-level error (e.g. the overall timeout),
        # whose payload is a message rather than a traceback
        parts.append(tb if wid < 0 else f"--- worker {wid} ---\n{tb}")
    if len(errors) > 5:
        parts.append(f"... and {len(errors) - 5} more")
    return "\n".join(parts)


# --------------------------------------------------------------------------
# latency accounting


class LatencyHist:
    """Log-bucketed latency histogram, mergeable across forked processes.

    64 sub-buckets per octave gives ~1.5% relative precision, which is plenty
    for throughput work and keeps a 10k-file run's per-worker payload small
    enough to ship back through a multiprocessing queue.
    """

    SUBS = 64
    OFFSET = 16  # octaves below 1us, so the index stays non-negative

    def __init__(self):
        self.buckets = {}

    def add(self, seconds):
        us = max(seconds * 1e6, 2.0**-self.OFFSET)
        e = math.frexp(us)[1] - 1  # us in [2^e, 2^(e+1))
        frac = us / (2.0**e) - 1.0
        idx = max(0, e + self.OFFSET) * self.SUBS + min(self.SUBS - 1, int(frac * self.SUBS))
        self.buckets[idx] = self.buckets.get(idx, 0) + 1

    def merge(self, other):
        for idx, n in other.buckets.items():
            self.buckets[idx] = self.buckets.get(idx, 0) + n
        return self

    @property
    def count(self):
        return sum(self.buckets.values())

    def _upper_us(self, idx):
        e = idx // self.SUBS - self.OFFSET
        frac = (idx % self.SUBS + 1) / self.SUBS
        return (1.0 + frac) * (2.0**e)

    def _mid_us(self, idx):
        e = idx // self.SUBS - self.OFFSET
        frac = (idx % self.SUBS + 0.5) / self.SUBS
        return (1.0 + frac) * (2.0**e)

    @property
    def mean(self):
        """Bucket-midpoint mean, in seconds (accurate to the bucket width)."""
        n = self.count
        if not n:
            return 0.0
        return sum(cnt * self._mid_us(idx) for idx, cnt in self.buckets.items()) / n / 1e6

    def quantile(self, q):
        """Upper bound of the bucket holding the q-quantile, in seconds."""
        n = self.count
        if not n:
            return 0.0
        target = max(1, math.ceil(q * n))
        seen = 0
        for idx in sorted(self.buckets):
            seen += self.buckets[idx]
            if seen >= target:
                return self._upper_us(idx) / 1e6
        return self._upper_us(max(self.buckets)) / 1e6

    @property
    def max(self):
        return self._upper_us(max(self.buckets)) / 1e6 if self.buckets else 0.0

    @property
    def min(self):
        return self._upper_us(min(self.buckets)) / 1e6 if self.buckets else 0.0


def merge_hists(hists):
    out = LatencyHist()
    for h in hists:
        if h is not None:
            out.merge(h)
    return out


# --------------------------------------------------------------------------
# reporting


def fmt_bytes(n):
    for unit in ("B", "KiB", "MiB", "GiB", "TiB"):
        if abs(n) < 1024 or unit == "TiB":
            return f"{n:.2f} {unit}" if unit != "B" else f"{int(n)} B"
        n /= 1024


def fmt_rate(bytes_, seconds):
    return f"{fmt_bytes(bytes_ / seconds)}/s" if seconds > 0 else "n/a"


def fmt_ms(seconds):
    return f"{seconds * 1e3:.3f}ms"


def print_phase(msg, t0=None):
    stamp = time.strftime("%H:%M:%S")
    suffix = f"  [{time.time() - t0:.1f}s]" if t0 is not None else ""
    print(f"[{stamp}] {msg}{suffix}", flush=True)


def print_latency(h, indent="  "):
    print(
        f"{indent}latency  avg={fmt_ms(h.mean)}  p50={fmt_ms(h.quantile(0.50))}"
        f"  p99={fmt_ms(h.quantile(0.99))}  max={fmt_ms(h.max)}",
        flush=True,
    )


# --------------------------------------------------------------------------
# argparse shared bits


def add_common_args(parser):
    parser.add_argument("workdir", help="a normal directory on a blob-dir enabled mount")
    parser.add_argument(
        "--write-entry",
        choices=("both", "direct", "atomic-put"),
        default="both",
        help="blob write path: both runs direct and .hf3fs_put separately (default); "
        "atomic-put commits with fsync, reads always use the real target",
    )
    parser.add_argument(
        "--mode",
        choices=("threads", "procs"),
        default="threads",
        help="worker model: threads (one process) or forked processes "
        "(one fd table + lock_owner each, closer to real multi-client load)",
    )
    parser.add_argument(
        "--dir-name",
        default=None,
        help="use exactly this directory name instead of a fresh one. Pinning a name means "
        "a re-run lands in the previous run's directory, which must then be empty or "
        "cleared with that script's cleanup option; both write entries use distinct suffixes",
    )
    parser.add_argument("--keep", action="store_true", help="leave listed files behind on success")
    parser.add_argument("--seed", type=int, default=0, help="master seed for the random workload")
    return parser


def write_cases(args, *, storage="blob"):
    """Expand write modes into independent runs; plain files run directly once."""
    entries = ("direct", "atomic-put") if args.write_entry == "both" else (args.write_entry,)
    if storage == "file":
        entries = ("direct",)
    for entry in entries:
        case = argparse.Namespace(**vars(args))
        case.write_entry = entry
        if args.write_entry == "both" and case.dir_name:
            case.dir_name = f"{case.dir_name}_{entry}"
        yield case


def run_dir_name(args):
    """Name for this run's directory: a fresh one each time unless --dir-name pins it.

    Generated names carry the timestamp and a random tag, so two runs can neither
    collide with each other nor with a leftover from an earlier run. That is what
    makes the scripts re-runnable without clearing anything first -- a pinned name
    still collides, which is the point of pinning it.

    The random tag matters rather than being decoration: two runs starting in the
    same second would otherwise share a name, and a --cleanup run would then wipe
    the other run's directory out from under it.
    """
    if args.dir_name:
        return args.dir_name
    base = os.path.basename(sys.argv[0]).removesuffix(".py")
    return f"{base}-{time.strftime('%m%d-%H%M%S')}-{secrets.token_hex(2)}"


def resolve_workdir(args):
    workdir = os.path.realpath(args.workdir)
    os.makedirs(workdir, exist_ok=True)
    return workdir, blob_dir_of(workdir, run_dir_name(args))


def guard_mount(path):
    """Fail early and clearly if `path` is not actually a blob directory."""
    if not is_blob_dir(path):
        sys.exit(
            f"error: {path} is not a blob directory (missing the {BLOB_DIR_XATTR} xattr).\n"
            "Run this against a mount with blob_dir enabled, and make sure the "
            "directory was created by create_blob_dir(), not mkdir."
        )
