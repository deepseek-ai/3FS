#!/usr/bin/env python3
"""Small-write + sync latency: fsync vs fdatasync vs lazy EOF on 3FS, or a baseline elsewhere.

Needs no configuration change: the FUSE config is only read (3fs-virt/get-conf),
and whether a DataSync can skip the inode write is chosen by the write pattern.

Every op is pwrite(bs bytes) followed by the mode's sync, on files of its own:
  append  each write lands at EOF and every file is rotated before its length
          leaves the first chunk. In the lazy modes each steady DataSync is the
          deferred case: Meta acknowledges the length without writing the inode.
  cross   op k writes bs bytes at k * chunk, so every op grows the file by a whole
          chunk into the next one. The auto detector resets its streak on such
          growth and Meta must move a lazy anchor, so every DataSync writes the
          inode. Same write size, the meta-update case.
  overwrite
          the file is first filled (untimed) to its full size, then op k rewrites
          bs bytes at k * bs, so the length never changes. A DataSync of an
          unchanged length is a read-only confirmation: no inode write and no
          lazy EOF needed (its times stay pending for a later full sync). fsync
          still commits mtime.

Modes:
  fsync              fsync,     append
  fsync_cross        fsync,     cross
  fdatasync_cross    fdatasync, cross     plain DataSync, never lazy
  lazy_auto          fdatasync, append    lazy after usr.auto_lazy_eof_min_appends appends
  lazy_ioctl         fdatasync, append    HF3FS_IOC_ENABLE_LAZY_EOF, lazy from the 2nd sync
  lazy_ioctl_cross   fdatasync, cross     lazy file whose anchor moves every op
  fsync_overwrite    fsync,     overwrite
  fdatasync_overwrite fdatasync, overwrite unchanged length, Meta writes nothing

Preconditions (reported, not changed):
  * sys.fdatasync_update_length=true on the mount. Otherwise fdatasync only flushes
    data and never reaches Meta, so every fdatasync mode measures that instead.
  * usr.auto_lazy_eof=true for lazy_auto.
  * lazy_eof=true on the meta servers, or no DataSync is ever deferred. The
    overwrite modes do not depend on it.
The config is read from 3fs-virt of the mount found above DIR.
Pass --peer-dir (DIR seen through another FUSE mount of the same cluster,
preferably with usr.attr_timeout=0) to check outside the timed region whether
the peer's mtime changed during each file's steady phase, i.e. whether the
inode was written.

Other file systems (no 3fs-virt above DIR) run the same patterns as a
baseline: no config is read, the ioctl modes are unavailable, and the "chunk" of
the patterns is --chunk-size (default 512 KiB). fdatasync_append is the lazy_auto
write pattern without lazy EOF. POSIX lets fdatasync skip metadata only when the
size is unchanged, so there the interesting pairs are fdatasync_append vs
fdatasync_overwrite and both vs fsync. Buffered writes leave the data in the page
cache for the sync to flush; with --direct the data is already written and the
sync only commits metadata. On a client that persists O_DIRECT writes before
returning, the sync has almost nothing left to do; use --include-write so
pwrite + sync still compares with 3FS.

Example:
  python3 sync_bench.py /hf3fs-example/<cluster>/private/$USER/sync-bench \\
      --bs 4096 --threads 8 --duration 30
  python3 sync_bench.py /mnt/otherfs/sync-bench --direct
"""
import argparse
import fcntl
import mmap
import os
import statistics
import sys
import threading
import time

ENABLE_LAZY_EOF = (ord("h") << 8) | 20  # _IO('h', 20), no payload

# mode -> (sync, ioctl, pattern)
MODES = {
    "fsync": ("fsync", False, "append"),
    "fsync_cross": ("fsync", False, "cross"),
    "fdatasync_cross": ("fdatasync", False, "cross"),
    "lazy_auto": ("fdatasync", False, "append"),
    "lazy_ioctl": ("fdatasync", True, "append"),
    "lazy_ioctl_cross": ("fdatasync", True, "cross"),
    "fsync_overwrite": ("fsync", False, "overwrite"),
    "fdatasync_overwrite": ("fdatasync", False, "overwrite"),
    "fdatasync_append": ("fdatasync", False, "append"),
}
# The default lists. On 3FS fdatasync_append is lazy_auto and need not run twice.
MODES_3FS = [m for m in MODES if m != "fdatasync_append"]
MODES_GENERIC = ["fsync", "fsync_cross", "fdatasync_cross", "fdatasync_append", "fsync_overwrite",
                 "fdatasync_overwrite"]


def find_mount(path):
    """The nearest ancestor holding 3fs-virt: the 3FS mount (or its parent for submounts)."""
    while True:
        if os.path.isdir(os.path.join(path, "3fs-virt")):
            return path
        parent = os.path.dirname(path)
        if parent == path:
            return None
        path = parent


def get_conf(mount, key):
    try:
        return os.readlink(os.path.join(mount, "3fs-virt", "get-conf", key))
    except OSError:
        return None


def pct(sorted_vals, p):
    if not sorted_vals:
        return float("nan")
    return sorted_vals[min(len(sorted_vals) - 1, int(len(sorted_vals) * p / 100))]


class Worker(threading.Thread):
    def __init__(self, args, mode, wid, stop_at):
        super().__init__(daemon=True)
        self.args, self.mode, self.wid, self.stop_at = args, mode, wid, stop_at
        self.warm, self.steady = [], []  # sync latency only; the write just feeds it
        self.syncs = 0
        self.files = 0
        self.peer_checked = self.peer_changed = 0
        self.error = None

    def run(self):
        try:
            self._run()
        except BaseException as e:  # reported by the main thread
            self.error = e

    def _run(self):
        a = self.args
        sync_name, ioctl, pattern = MODES[self.mode]
        sync = os.fsync if sync_name == "fsync" else os.fdatasync
        flags = os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_CLOEXEC | (os.O_DIRECT if a.direct else 0)
        buf = mmap.mmap(-1, a.bs)  # page aligned, valid for O_DIRECT
        buf.write(b"x" * a.bs)
        done = 0
        while time.monotonic() < self.stop_at and (a.ops == 0 or done < a.ops):
            path = os.path.join(a.dir, f"{self.mode}-{os.getpid()}-{self.wid}-{self.files}")
            fd = os.open(path, flags, 0o644)
            self.files += 1
            try:
                if ioctl:
                    fcntl.ioctl(fd, ENABLE_LAZY_EOF)
                # 3FS FUSE reports the layout's chunkSize; elsewhere st_blksize means something else.
                chunk = a.chunk_size if a.generic else (os.fstat(fd).st_blksize or a.chunk_size)
                if a.bs >= chunk:
                    raise RuntimeError(f"bs {a.bs} must be smaller than the chunk {chunk}")
                # append: stay inside chunk 0; cross: same op count, sparse file
                per_file = a.ops_per_file or (chunk - 1) // a.bs
                if per_file <= a.skip:
                    raise RuntimeError(f"chunk {chunk} / bs {a.bs} leaves no op after --skip {a.skip}; "
                                       "lower --bs/--skip or set --ops-per-file")
                stride = chunk if pattern == "cross" else a.bs
                if pattern == "overwrite":
                    # Fill to the final size and publish it, outside the timed region.
                    for j in range(per_file):
                        if os.pwrite(fd, buf, j * a.bs) != a.bs:
                            raise RuntimeError("short write")
                    os.fsync(fd)
                peer_mtime = None
                for i in range(per_file):
                    if time.monotonic() >= self.stop_at or (a.ops and done >= a.ops):
                        break
                    t0 = time.perf_counter_ns()
                    if os.pwrite(fd, buf, i * stride) != a.bs:
                        raise RuntimeError("short write")
                    if not a.include_write:
                        t0 = time.perf_counter_ns()
                    sync(fd)
                    (self.warm if i < a.skip else self.steady).append(time.perf_counter_ns() - t0)
                    self.syncs += 1
                    done += 1
                    if a.peer_dir and i + 1 == a.skip:
                        peer_mtime = os.stat(self._peer(path)).st_mtime_ns
                        peer_ops = done
                if peer_mtime is not None and done > peer_ops:
                    self.peer_checked += 1
                    self.peer_changed += os.stat(self._peer(path)).st_mtime_ns != peer_mtime
            finally:
                os.close(fd)  # FLUSH/RELEASE publish the EOF, outside the timed region
                if not a.keep:
                    os.unlink(path)

    def _peer(self, path):
        return os.path.join(self.args.peer_dir, os.path.basename(path))


# What each mode's steady sync should cost Meta.
EXPECT = {
    "fsync": "inode write",
    "fsync_cross": "inode write",
    "fdatasync_cross": "inode write",
    "lazy_auto": "deferred",
    "lazy_ioctl": "deferred",
    "lazy_ioctl_cross": "anchor move",
    "fsync_overwrite": "inode write",
    "fdatasync_overwrite": "no change",
    "fdatasync_append": "auto lazy",
}
# What POSIX lets each sync skip on other file systems.
EXPECT_GENERIC = {
    "fsync": "data+inode",
    "fsync_cross": "data+inode",
    "fdatasync_cross": "data+size",
    "fdatasync_append": "data+size",
    "fsync_overwrite": "data+inode",
    "fdatasync_overwrite": "data only",
}


def latency(ns):
    """Latency summary in microseconds."""
    vals = sorted(ns)
    if not vals:
        return {"n": 0}
    out = {"n": len(vals), "avg": statistics.fmean(vals) / 1000, "min": vals[0] / 1000, "max": vals[-1] / 1000}
    for p in (50, 90, 99, 99.9):
        out[f"p{p:g}"] = pct(vals, p) / 1000
    return out


def run_mode(args, mode):
    stop_at = time.monotonic() + args.duration
    workers = [Worker(args, mode, i, stop_at) for i in range(args.threads)]
    t0 = time.monotonic()
    for w in workers:
        w.start()
    for w in workers:
        w.join()
    elapsed = time.monotonic() - t0
    for w in workers:
        if w.error:
            raise w.error
    row = {
        "mode": mode,
        "steady": latency(x for w in workers for x in w.steady),
        "warm": latency(x for w in workers for x in w.warm),
        "files": sum(w.files for w in workers),
        "syncs_per_s": sum(w.syncs for w in workers) / elapsed,
    }
    checked = sum(w.peer_checked for w in workers)
    if checked:
        row["peer"] = f"{sum(w.peer_changed for w in workers)}/{checked}"
    return row


def fmt(v, width=9):
    return f"{v:{width}.1f}" if isinstance(v, float) else f"{'-' if v is None else v!s:>{width}s}"


def report(rows, skip, expect, include_write=False):
    base = next((r["steady"] for r in rows if r["mode"] == "fsync" and r["steady"]["n"]), None)
    stats = ["avg", "p50", "p90", "p99", "p99.9", "max"]
    what = "pwrite + sync" if include_write else "fsync/fdatasync"
    print(f"\n== {what} latency (us), steady state: "
          f"every sync of a file after its first {skip} ==")
    head = f"{'mode':20s} {'call':>9s} {'expect':>12s} {'n':>8s}" + "".join(f"{c:>11s}" for c in stats)
    if base:
        head += f"{'p50/fsync':>11s}{'p99/fsync':>11s}"
    print(head)
    for r in rows:
        s = r["steady"]
        line = f"{r['mode']:20s} {MODES[r['mode']][0]:>9s} {expect[r['mode']]:>12s} {s['n']:>8d}"
        line += "".join(fmt(s.get(c), 11) for c in stats)
        if base and s["n"]:
            line += f"{s['p50'] / base['p50']:>10.2f}x{s['p99'] / base['p99']:>10.2f}x"
        print(line)

    print(f"\n== warm-up syncs (first {skip} of each file, us) and context ==")
    head = f"{'mode':20s} {'n':>8s}{'avg':>9s}{'p50':>9s}{'p99':>9s} {'files':>7s} {'syncs/s':>9s}"
    peer = any("peer" in r for r in rows)
    if peer:
        head += f" {'peer_mtime_changed':>19s}"
    print(head)
    for r in rows:
        w = r["warm"]
        line = f"{r['mode']:20s} {w['n']:>8d}" + "".join(fmt(w.get(c)) for c in ("avg", "p50", "p99"))
        line += f" {r['files']:>7d} {r['syncs_per_s']:>9.0f}"
        if peer:
            line += f" {r.get('peer', '-'):>19s}"
        print(line)
    if peer:
        print("peer_mtime_changed: files whose mtime moved on the peer during the steady phase; "
              "expect 0/N for 'deferred' and 'no change'")


def main():
    # Progress must reach a pipe such as tee as it happens, not when the run ends.
    sys.stdout.reconfigure(line_buffering=True)
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("dir", help="test directory (created if missing), on a 3FS FUSE mount or any other fs")
    p.add_argument("--modes", help="comma list of " + ",".join(MODES) + "; default all that apply")
    p.add_argument("--bs", type=int, default=4096, help="bytes written per op")
    p.add_argument("--threads", type=int, default=1, help="concurrent writers, one file each")
    p.add_argument("--duration", type=float, default=20, help="seconds per mode")
    p.add_argument("--ops", type=int, default=0, help="ops per thread per mode, 0 = until --duration")
    p.add_argument("--ops-per-file", type=int, default=0,
                   help="rotate files after this many ops; default keeps an append file in its first chunk")
    p.add_argument("--chunk-size", type=int, default=512 << 10,
                   help="pattern chunk off 3FS; on 3FS only a fallback if st_blksize is 0")
    p.add_argument("--skip", type=int, default=None,
                   help="first syncs per file reported as warm-up; default auto_lazy_eof_min_appends + 2")
    p.add_argument("--direct", action="store_true", help="open with O_DIRECT (bs must be aligned)")
    p.add_argument("--include-write", action="store_true",
                   help="time pwrite + sync together; a client that persists on write (with --direct) "
                        "has nothing left for the sync")
    p.add_argument("--peer-dir", help="DIR through a second mount of the same cluster, to check whether mtime moved")
    p.add_argument("--keep", action="store_true", help="keep the test files")
    args = p.parse_args()
    if args.bs <= 0 or args.threads <= 0 or args.duration <= 0 or args.chunk_size <= 0:
        p.error("--bs, --threads, --duration and --chunk-size must be positive")
    if args.ops < 0 or args.ops_per_file < 0 or (args.skip is not None and args.skip < 0):
        p.error("--ops, --ops-per-file and --skip must be nonnegative")
    args.dir = os.path.realpath(args.dir)
    mount = find_mount(args.dir)
    args.generic = mount is None
    modes = [m for m in args.modes.split(",") if m] if args.modes else (MODES_GENERIC if args.generic else MODES_3FS)
    if not modes:
        p.error("--modes must select at least one mode")
    for m in modes:
        if m not in MODES:
            p.error(f"unknown mode {m}")
        if args.generic and m not in MODES_GENERIC:
            p.error(f"{m} requires a 3FS FUSE mount; use fdatasync_append for an append baseline")
    os.makedirs(args.dir, exist_ok=True)
    if args.generic:
        run_generic(args, modes)
        return
    if args.peer_dir and not os.path.isdir(args.peer_dir):
        p.error(f"--peer-dir {args.peer_dir} does not exist")

    keys = ["sys.fdatasync_update_length", "usr.auto_lazy_eof", "usr.auto_lazy_eof_min_appends",
            "sys.fsync_length_hint", "sys.periodic_sync.enable"]
    conf = {k: get_conf(mount, k) for k in keys}
    if args.skip is None:
        try:
            args.skip = int(conf["usr.auto_lazy_eof_min_appends"]) + 2
        except (TypeError, ValueError):
            args.skip = 8
    print(f"mount: {mount}")
    print("fuse config:", ", ".join(f"{k}={v if v is not None else '?'}" for k, v in conf.items()))
    print(f"bs={args.bs} threads={args.threads} duration={args.duration}s skip={args.skip} "
          f"chunk(st_blksize of dir)={os.stat(args.dir).st_blksize}")
    if conf["sys.fdatasync_update_length"] is None:
        print("WARNING: this FUSE has no sys.fdatasync_update_length (it predates DataSync/lazy EOF):\n"
              "         fdatasync only flushes data, so the fdatasync/lazy modes measure that path")
    elif conf["sys.fdatasync_update_length"] == "false":
        print("WARNING: sys.fdatasync_update_length=false: fdatasync only flushes data and never reaches Meta,\n"
              "         so the fdatasync/lazy modes measure that flush-only path, not DataSync/lazy EOF")
    if conf["usr.auto_lazy_eof"] == "false" and "lazy_auto" in modes:
        print("WARNING: usr.auto_lazy_eof=false: lazy_auto measures plain DataSyncs of small appends")
    print("note: DataSyncs are deferred only if the meta servers run with lazy_eof=true\n")

    report(run_all(args, modes), args.skip, EXPECT, args.include_write)


def run_all(args, modes):
    rows = []
    for mode in modes:
        row = run_mode(args, mode)
        rows.append(row)
        st = row["steady"]
        print(f"{mode:20s} done: {st['n']} steady syncs, p50 {fmt(st.get('p50')).strip()} us, "
              f"p99 {fmt(st.get('p99')).strip()} us", file=sys.stderr)
    return rows


def run_generic(args, modes):
    if args.skip is None:
        args.skip = 5
    st = os.statvfs(args.dir)
    print(f"not a 3FS FUSE mount (no 3fs-virt above {args.dir}): baseline run, no config checks")
    print(f"bs={args.bs} threads={args.threads} duration={args.duration}s skip={args.skip} "
          f"chunk(--chunk-size)={args.chunk_size} direct={args.direct} include_write={args.include_write} "
          f"f_bsize={st.f_bsize}\n")
    report(run_all(args, modes), args.skip, EXPECT_GENERIC, args.include_write)

if __name__ == "__main__":
    main()
