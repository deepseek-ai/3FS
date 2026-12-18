#!/usr/bin/env python3
"""Read protection of deleted files on a 3FS FUSE mount: ordinary vs fast delete.

Each group writes --files files under its own new directory, fsyncs and closes
them, opens each read-only, verifies the content, then deletes them:
  unlink  ordinary unlink of every file (then rmdir). With read sessions on,
          GC keeps a read-open inode while the mount reports it, so every fd
          must keep reading the original content for the whole --duration.
  rmrf    fast recursive delete of the directory (3fs-virt/rm-rf or
          HF3FS_IOC_RECURSIVE_RM). Direct recursive reclamation bypasses read
          protection, so once GC reaches the directory the fds stop reading the
          data: an error, a short read, or zeros where the chunks were.
Then every --interval it rereads every open fd (O_DIRECT by default, so the
page cache cannot answer) and reports, per group, when each file first failed.

Protection takes these settings (only the FUSE ones are visible here):
  FUSE  read_sessions.enable=true; only files opened after enabling are reported
  Meta  server.meta.read_sessions.enable=true on every Meta;
        normal ordinary-file reclamation waits at least gc.normal_gc_min_delay
        (default 10min), so --duration must exceed it to prove anything.

Exit status is 1 if any unlink file failed, or with --expect-rmrf-failure if
some rmrf file still read correctly at the end; otherwise 0.

Example:
  python3 read_session_check.py /hf3fs-example/<cluster>/private/$USER/rs-check \\
      --files 16 --duration 1500 --interval 15
"""
import argparse
import errno
import fcntl
import mmap
import os
import statistics
import struct
import sys
import time
import uuid

HF3FS_IOC_RECURSIVE_RM = (2 << 30) | (4 << 16) | (ord("h") << 8) | 10
BLOCK = 4096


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


def block_pattern(tag, index):
    """Distinct content for every 4 KiB block of every file, never all zeros."""
    head = struct.pack("<16sQ", tag, index)
    return (head * (BLOCK // len(head) + 1))[:BLOCK]


def now():
    return time.monotonic()


class File:
    def __init__(self, group, index, path, size):
        self.group, self.index, self.path, self.size = group, index, path, size
        self.tag = uuid.uuid4().bytes
        self.fd = None
        self.failure = None  # (seconds after delete, description)
        self.last_ok = None

    def expected(self, off, length):
        out = bytearray()
        block = off // BLOCK
        while len(out) < length:
            out += block_pattern(self.tag, block)
            block += 1
        return bytes(out[:length])

    def write(self):
        fd = os.open(self.path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_CLOEXEC, 0o644)
        try:
            for off in range(0, self.size, 1 << 20):
                data = self.expected(off, min(1 << 20, self.size - off))
                if os.pwrite(fd, data, off) != len(data):
                    raise RuntimeError(f"short write to {self.path}")
            os.fsync(fd)
        finally:
            os.close(fd)

    def check(self, buf, direct):
        """None if the whole file reads back as written, else what went wrong."""
        try:
            size = os.fstat(self.fd).st_size
            if size != self.size:
                return f"fstat size {size}"
            step = len(buf)
            for off in range(0, self.size, step):
                want = min(step, self.size - off)
                # O_DIRECT needs an aligned length; the tail read comes back short.
                length = (want + BLOCK - 1) // BLOCK * BLOCK if direct else want
                got = os.preadv(self.fd, [memoryview(buf)[:length]], off)
                if got != want:
                    return f"short read {got}/{want} at {off}"
                data = bytes(memoryview(buf)[:want])
                if data != self.expected(off, want):
                    zeros = data.count(0) == len(data)
                    return f"{'zeros' if zeros else 'mismatch'} at {off}"
            return None
        except OSError as e:
            return f"{errno.errorcode.get(e.errno, e.errno)}"


def fast_delete(directory, mount, method):
    if method == "virt":
        os.symlink(directory, os.path.join(mount, "3fs-virt", "rm-rf", uuid.uuid4().hex))
    else:
        fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
        try:
            fcntl.ioctl(fd, HF3FS_IOC_RECURSIVE_RM, struct.pack("I", 0))
        finally:
            os.close(fd)
    deadline = now() + 30
    while os.path.lexists(directory):
        if now() > deadline:
            raise RuntimeError(f"{directory} still exists after fast delete")
        time.sleep(0.2)


def fmt_secs(values):
    if not values:
        return "-"
    return f"min {min(values):.0f}s / median {statistics.median(values):.0f}s / max {max(values):.0f}s"


def main():
    # Progress must reach a pipe such as tee as it happens, not when the run ends.
    sys.stdout.reconfigure(line_buffering=True)
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("dir", help="parent directory on a 3FS FUSE mount; each run creates its own subdirectories")
    p.add_argument("--groups", default="unlink,rmrf", help="comma list of: unlink, rmrf (default both)")
    p.add_argument("--files", type=int, default=8, help="files per group")
    p.add_argument("--size", type=int, default=0, help="bytes per file; default two chunks plus 4 KiB")
    p.add_argument("--rmrf", choices=["virt", "ioctl"], default="virt",
                   help="fast delete through 3fs-virt/rm-rf or HF3FS_IOC_RECURSIVE_RM")
    p.add_argument("--duration", type=float, default=1500, help="seconds to keep checking after the deletes")
    p.add_argument("--interval", type=float, default=15, help="seconds between rounds of rereads")
    p.add_argument("--settle", type=float, default=0,
                   help="seconds to wait between opening and deleting, e.g. one report interval")
    p.add_argument("--no-direct", dest="direct", action="store_false", help="read without O_DIRECT")
    p.add_argument("--expect-rmrf-failure", action="store_true",
                   help="also fail unless every rmrf file stopped reading correctly")
    args = p.parse_args()

    if args.files <= 0 or args.duration <= 0 or args.interval <= 0:
        p.error("--files, --duration and --interval must be positive")
    if args.size < 0 or args.settle < 0:
        p.error("--size and --settle must be nonnegative")
    groups = [g for g in args.groups.split(",") if g]
    if not groups or len(set(groups)) != len(groups):
        p.error("--groups must be a nonempty list without duplicates")
    for g in groups:
        if g not in ("unlink", "rmrf"):
            p.error(f"unknown group {g}")
    root = os.path.realpath(args.dir)
    mount = find_mount(root)
    if mount is None:
        p.error(f"no 3fs-virt above {root}: not a 3FS FUSE mount")
    os.makedirs(root, exist_ok=True)
    chunk = os.stat(root).st_blksize or (512 << 10)
    size = args.size or 2 * chunk + BLOCK

    run = time.strftime("%Y%m%d-%H%M%S") + f"-{os.getpid()}"
    conf = {k: get_conf(mount, k) for k in ("sys.read_sessions.enable", "sys.read_sessions.report_interval")}
    print(f"mount: {mount}")
    print("fuse config:", ", ".join(f"{k}={v if v is not None else '?'}" for k, v in conf.items()))
    print(f"run {run}: groups={groups} files={args.files} size={size} chunk={chunk} "
          f"duration={args.duration:.0f}s interval={args.interval:.0f}s direct={args.direct} rmrf={args.rmrf}")
    if conf["sys.read_sessions.enable"] == "false":
        print("WARNING: FUSE read_sessions.enable=false: unlink files are not protected")
    elif conf["sys.read_sessions.enable"] is None:
        print("note: this mount's get-conf does not expose read_sessions.enable; check the FUSE config yourself")
    print("note: Meta must run with server.meta.read_sessions.enable=true; ordinary reclamation waits at least "
          "gc.normal_gc_min_delay (default 10min)\n")

    files = {}
    dirs = {}
    for g in groups:
        dirs[g] = os.path.join(root, f"{g}-{run}")
        os.mkdir(dirs[g])
        files[g] = [File(g, i, os.path.join(dirs[g], f"f{i:04d}"), size) for i in range(args.files)]
    flags = os.O_RDONLY | os.O_CLOEXEC | (os.O_DIRECT if args.direct else 0)
    buf = mmap.mmap(-1, max(BLOCK, min(1 << 20, (size + BLOCK - 1) // BLOCK * BLOCK)))
    for g in groups:
        for f in files[g]:
            f.write()
            f.fd = os.open(f.path, flags)
            problem = f.check(buf, args.direct)
            if problem:
                raise RuntimeError(f"{f.path} reads wrong before delete: {problem}")
    print(f"wrote, opened and verified {sum(len(v) for v in files.values())} files")
    if args.settle:
        print(f"waiting {args.settle:.0f}s before deleting")
        time.sleep(args.settle)

    deleted_at = {}
    for g in groups:
        if g == "unlink":
            for f in files[g]:
                os.unlink(f.path)
            os.rmdir(dirs[g])
        else:
            fast_delete(dirs[g], mount, args.rmrf)
        deleted_at[g] = now()
        print(f"{time.strftime('%H:%M:%S')} {g}: deleted {dirs[g]}")

    start = min(deleted_at.values())
    last_print = 0
    try:
        while True:
            for g in groups:
                for f in files[g]:
                    if f.failure:
                        continue
                    problem = f.check(buf, args.direct)
                    t = now() - deleted_at[g]
                    if problem:
                        f.failure = (t, problem)
                        print(f"{time.strftime('%H:%M:%S')} {g} {os.path.basename(f.path)}: "
                              f"failed {t:.0f}s after delete: {problem}")
                    else:
                        f.last_ok = t
            elapsed = now() - start
            if elapsed - last_print >= 60 or elapsed >= args.duration:
                last_print = elapsed
                status = ", ".join(f"{g} {sum(f.failure is None for f in files[g])}/{len(files[g])} ok"
                                   for g in groups)
                print(f"{time.strftime('%H:%M:%S')} +{elapsed:.0f}s: {status}")
            if elapsed >= args.duration:
                break
            time.sleep(args.interval)
    except KeyboardInterrupt:
        print("interrupted, reporting what was observed so far")
    finally:
        for g in groups:
            for f in files[g]:
                os.close(f.fd)

    print("\n== summary (seconds after delete) ==")
    bad = False
    for g in groups:
        failed = [f for f in files[g] if f.failure]
        ok = len(files[g]) - len(failed)
        kinds = sorted({f.failure[1].split(" at ")[0] for f in failed})
        print(f"{g:7s} still reading correctly {ok}/{len(files[g])}; "
              f"first failure {fmt_secs([f.failure[0] for f in failed])}"
              + (f"; kinds: {', '.join(kinds)}" if kinds else ""))
        if g == "unlink" and failed:
            bad = True
        if g == "rmrf" and args.expect_rmrf_failure and ok:
            bad = True
    if "unlink" in groups:
        print("expect: unlink files keep reading for the whole run (read sessions protect them)")
    if "rmrf" in groups:
        print("expect: rmrf files fail once GC reclaims the directory (no read protection)")
    sys.exit(1 if bad else 0)


if __name__ == "__main__":
    main()
