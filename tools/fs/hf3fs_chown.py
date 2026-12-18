#!/usr/bin/env python3
"""3FS chown / chown-transfer helper (CLI + importable module).

Uses the Meta JSON `chown` ioctl (fd-bound, or parent directory fd + `args.name`
with AT_SYMLINK_NOFOLLOW):
- Supports regular files (including 0000 mode), directories, symlinks, FIFOs,
  and Unix domain sockets.
- Recursive mode uses single-pass DFS with `openat(dir_fd)` and transfers
  children in post-order (safe for 0700 directories); single-threaded by
  default (`-j N` enables up to `N` concurrent ioctl workers per directory).
- Standalone standard-library script: can be copied or downloaded directly.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import errno
import fcntl
import grp
import json
import os
import pwd
import stat
import sys
import threading
from typing import Callable, Iterable, Optional, Union

MAX_IOCTL_CAPACITY = (1 << 14) - 1  # 16383
DEFAULT_IOCTL_CAPACITY = 4096
DEFAULT_WORKERS = 1
IOCTL_COMMAND = (3 << 30) | (ord("h") << 8) | 18  # _IOWR('h', 18, size)

PathLike = Union[str, os.PathLike]
IdLike = Optional[Union[int, str]]


def _ioctl_chown(fd: int, args: dict, capacity: int = DEFAULT_IOCTL_CAPACITY) -> dict:
    raw = json.dumps({"op": "chown", "version": 1, "args": args}, separators=(",", ":")).encode("utf-8")
    if not 2 <= capacity <= MAX_IOCTL_CAPACITY or len(raw) >= capacity or b"\0" in raw:
        raise ValueError(f"ioctl capacity must be 2..{MAX_IOCTL_CAPACITY} and fit JSON + NUL")
    buf = bytearray(capacity)
    buf[: len(raw)] = raw
    fcntl.ioctl(fd, IOCTL_COMMAND | (capacity << 16), buf, True)
    end = buf.find(b"\0")
    if end < 0:
        raise RuntimeError("ioctl JSON response is not NUL-terminated")
    return json.loads(buf[:end].decode("utf-8"))


def _resolve_uid(uid: IdLike) -> Optional[int]:
    if uid is None:
        return None
    if isinstance(uid, str):
        uid = int(uid) if (uid.isascii() and uid.isdigit()) else pwd.getpwnam(uid).pw_uid
    if not isinstance(uid, int) or isinstance(uid, bool) or not 0 <= uid < (1 << 32):
        raise ValueError(f"invalid uid: {uid!r}")
    return uid


def _resolve_gid(gid: IdLike) -> Optional[int]:
    if gid is None:
        return None
    if isinstance(gid, str):
        gid = int(gid) if (gid.isascii() and gid.isdigit()) else grp.getgrnam(gid).gr_gid
    if not isinstance(gid, int) or isinstance(gid, bool) or not 0 <= gid < (1 << 32):
        raise ValueError(f"invalid gid: {gid!r}")
    return gid


def _build_id_args(uid: IdLike, gid: IdLike) -> dict:
    target_uid, target_gid = _resolve_uid(uid), _resolve_gid(gid)
    if target_uid is None and target_gid is None:
        raise ValueError("at least one of uid or gid must be specified")
    args: dict = {}
    if target_uid is not None:
        args["uid"] = target_uid
    if target_gid is not None:
        args["gid"] = target_gid
    return args


def parse_owner_spec(spec: str) -> tuple[Optional[int], Optional[int]]:
    """Parse GNU chown-style owner spec: USER, USER:GROUP, USER:, or :GROUP."""
    user_part, group_part = spec.split(":", 1) if ":" in spec else (spec, None)
    if not user_part and not group_part:
        raise ValueError("owner spec must specify user and/or group")
    uid = _resolve_uid(user_part) if user_part else None
    if group_part is None:
        gid = None
    elif group_part == "":
        pw = pwd.getpwuid(uid) if (user_part.isascii() and user_part.isdigit()) else pwd.getpwnam(user_part)
        gid = pw.pw_gid
    else:
        gid = _resolve_gid(group_part)
    return uid, gid


def _chown_via_parent(path: str, id_args: dict) -> dict:
    """Chown a path via its parent directory fd + args.name (AT_SYMLINK_NOFOLLOW)."""
    # Split on the last '/' without lexical normalization so the kernel resolves
    # any symlinks and '..' components in the parent path.
    trimmed = path.rstrip("/")
    if not trimmed:
        raise ValueError(f"cannot resolve parent/name for path: {path!r}")
    if "/" in trimmed:
        parent, name = trimmed.rsplit("/", 1)
        parent = parent or "/"
    else:
        parent, name = ".", trimmed
    if not name or name in (".", ".."):
        raise ValueError(f"cannot resolve parent/name for path: {path!r}")
    dirfd = os.open(parent, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        return _ioctl_chown(dirfd, dict(id_args, name=name))
    finally:
        os.close(dirfd)


def _chown_one(
    path: PathLike,
    id_args: dict,
    *,
    follow_symlinks: bool,
) -> dict:
    p = os.fspath(path)

    if follow_symlinks:
        # Validate p via the kernel first so "", broken links, loops, and missing/.. fail immediately.
        os.stat(p)
        target = os.path.realpath(p)
    else:
        st = os.lstat(p)
        # POSIX resolves trailing '/' and '.'/'..' to directories; canonicalize directories so
        # _chown_via_parent splits the real directory's (parent, name).
        target = os.path.realpath(p) if stat.S_ISDIR(st.st_mode) else p

    return _chown_via_parent(target, id_args)


def chown_one(
    path: PathLike,
    uid: IdLike = None,
    gid: IdLike = None,
    *,
    follow_symlinks: bool,
    verbose: bool = False,
) -> None:
    """Chown a single 3FS object (file, dir, symlink, FIFO, socket). Raises on error."""
    id_args = _build_id_args(uid, gid)
    rsp = _chown_one(path, id_args, follow_symlinks=follow_symlinks)
    if verbose:
        print(f"changed {os.fspath(path)}: uid={rsp['uid']} gid={rsp['gid']} perm={oct(rsp['perm'])}", flush=True)


def chown_tree(
    path: PathLike,
    uid: IdLike = None,
    gid: IdLike = None,
    *,
    workers: int = DEFAULT_WORKERS,
    ignore_errors: bool = False,
    on_error: Optional[Callable[[str, OSError], None]] = None,
    verbose: bool = False,
) -> None:
    """Recursively chown a 3FS directory tree via post-order DFS + openat(dir_fd).

    Direct children within each directory are chowned in parallel using at most
    `workers` concurrent ioctl calls on that directory's dirfd. Raises OSError
    unless `ignore_errors=True` (in which case `on_error` receives each error).
    """
    if not isinstance(workers, int) or isinstance(workers, bool) or workers < 1:
        raise ValueError(f"workers must be a positive integer, got {workers!r}")
    id_args = _build_id_args(uid, gid)
    root = os.fspath(path)
    lock = threading.Lock()
    stop = threading.Event()
    first_err: list[OSError] = []

    def record_error(target: str, err: OSError) -> None:
        err.filename = target
        with lock:
            if not ignore_errors and not first_err:
                first_err.append(err)
                stop.set()
            if on_error is not None:
                on_error(target, err)

    def record_ok(target: str, rsp: dict) -> None:
        if verbose:
            with lock:
                print(f"changed {target}: uid={rsp['uid']} gid={rsp['gid']} perm={oct(rsp['perm'])}", flush=True)

    def maybe_raise() -> None:
        if first_err and not ignore_errors:
            raise first_err[0]

    def chown_child(dirfd: int, child_path: str, child_name: str) -> None:
        if stop.is_set():
            return
        try:
            rsp = _ioctl_chown(dirfd, dict(id_args, name=child_name))
            record_ok(child_path, rsp)
        except OSError as err:
            record_error(child_path, err)

    def run_items(
        pool: Optional[concurrent.futures.ThreadPoolExecutor],
        dirfd: int,
        items: Iterable[tuple[str, str]],
    ) -> None:
        if pool is None:
            for child_path, child_name in items:
                if stop.is_set():
                    break
                chown_child(dirfd, child_path, child_name)
            return
        pending: set[concurrent.futures.Future] = set()
        try:
            for child_path, child_name in items:
                if stop.is_set():
                    break
                pending.add(pool.submit(chown_child, dirfd, child_path, child_name))
                if len(pending) >= workers:
                    done, pending = concurrent.futures.wait(pending, return_when=concurrent.futures.FIRST_COMPLETED)
                    for fut in done:
                        fut.result()
            if pending:
                done, pending = concurrent.futures.wait(pending)
                for fut in done:
                    fut.result()
        finally:
            if pending:
                concurrent.futures.wait(pending)

    def walk(
        pool: Optional[concurrent.futures.ThreadPoolExecutor],
        dirfd: int,
        cur_path: str,
    ) -> None:
        # Blob directories contain virtual storage entries with no Meta dentry:
        # skip scanning inside and only chown the blob directory inode itself.
        try:
            os.getxattr(dirfd, "hf3fs.blob_dir")
            return
        except OSError:
            pass

        subdirs: list[tuple[str, str]] = []

        def iter_leaves() -> Iterable[tuple[str, str]]:
            try:
                # os.scandir(fd) dups dirfd internally and leaves dirfd open on exit.
                with os.scandir(dirfd) as it:
                    for entry in it:
                        if stop.is_set():
                            break
                        child_path = os.path.join(cur_path, entry.name)
                        try:
                            is_dir = entry.is_dir(follow_symlinks=False)
                        except OSError as err:
                            record_error(child_path, err)
                            continue
                        if is_dir:
                            subdirs.append((child_path, entry.name))
                        else:
                            yield (child_path, entry.name)
            except OSError as err:
                record_error(cur_path, err)

        run_items(pool, dirfd, iter_leaves())
        maybe_raise()

        # Recurse into each subdirectory via openat(dir_fd) before chowning them (post-order).
        completed: list[tuple[str, str]] = []
        for sub_path, sub_name in subdirs:
            if stop.is_set():
                break
            try:
                sub_fd = os.open(
                    sub_name,
                    os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC | os.O_NOFOLLOW,
                    dir_fd=dirfd,
                )
            except OSError as err:
                record_error(sub_path, err)
                maybe_raise()
                continue
            try:
                walk(pool, sub_fd, sub_path)
            finally:
                os.close(sub_fd)
            completed.append((sub_path, sub_name))

        # Chown completed subdirectories via this parent dirfd.
        if completed and not stop.is_set():
            run_items(pool, dirfd, completed)
            maybe_raise()

    try:
        lst = os.lstat(root)
    except OSError as err:
        record_error(root, err)
        maybe_raise()
        return

    if stat.S_ISDIR(lst.st_mode):
        try:
            root_fd = os.open(root, os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC | os.O_NOFOLLOW)
        except OSError as err:
            record_error(root, err)
            maybe_raise()
            return
        try:
            if workers == 1:
                walk(None, root_fd, root)
            else:
                with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as pool:
                    walk(pool, root_fd, root)
            # Chown root itself via root_fd directly (works even if root's parent dir is 0711).
            if not stop.is_set():
                try:
                    rsp = _ioctl_chown(root_fd, id_args)
                    record_ok(root, rsp)
                except OSError as err:
                    record_error(root, err)
        finally:
            os.close(root_fd)
    elif not stop.is_set():
        try:
            rsp = _chown_one(root, id_args, follow_symlinks=False)
            record_ok(root, rsp)
        except OSError as err:
            record_error(root, err)
    maybe_raise()


def chown(
    path: PathLike,
    uid: IdLike = None,
    gid: IdLike = None,
    *,
    follow_symlinks: bool,
    recursive: bool = False,
    workers: int = DEFAULT_WORKERS,
    ignore_errors: bool = False,
    on_error: Optional[Callable[[str, OSError], None]] = None,
    verbose: bool = False,
) -> None:
    """Chown a 3FS path (single object or recursive directory tree). Raises on error."""
    if recursive:
        if follow_symlinks:
            raise ValueError("follow_symlinks=True is not supported with recursive=True")
        chown_tree(
            path,
            uid,
            gid,
            workers=workers,
            ignore_errors=ignore_errors,
            on_error=on_error,
            verbose=verbose,
        )
        return
    chown_one(path, uid, gid, follow_symlinks=follow_symlinks, verbose=verbose)


def _print_oserror(target: str, err: OSError) -> None:
    hint = (
        " (check chown-transfer capability, ownership, and target user/group rules)"
        if err.errno == errno.EPERM
        else ""
    )
    print(f"error: {target}: {err.strerror or err}{hint}", file=sys.stderr)


def main(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="3FS chown / chown-transfer via Meta JSON ioctl")
    parser.add_argument("owner", help="USER[:GROUP], USER:, or :GROUP (name or numeric ID)")
    parser.add_argument("paths", nargs="+", help="target path(s) on 3FS")
    parser.add_argument("-R", "--recursive", action="store_true", help="recursively chown (DFS post-order)")
    parser.add_argument(
        "-j",
        "--jobs",
        type=int,
        default=DEFAULT_WORKERS,
        help=f"concurrent worker threads per directory for -R (default: {DEFAULT_WORKERS})",
    )
    parser.add_argument(
        "--no-dereference",
        dest="no_dereference",
        action="store_true",
        help="affect symlinks themselves instead of referenced targets (implied by -R)",
    )
    parser.add_argument("--ignore-errors", action="store_true", help="continue on errors in recursive mode")
    parser.add_argument("-v", "--verbose", action="store_true", help="print each changed path")
    args = parser.parse_args(argv)
    if args.jobs < 1:
        parser.error("--jobs must be a positive integer")

    try:
        uid, gid = parse_owner_spec(args.owner)
    except (ValueError, KeyError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2

    exit_code = 0
    for p in args.paths:
        if args.recursive:
            had_error = False

            def _log(target: str, err: OSError) -> None:
                nonlocal had_error
                had_error = True
                print(f"error: {target}: {err.strerror or err}", file=sys.stderr)

            try:
                chown_tree(
                    p,
                    uid,
                    gid,
                    workers=args.jobs,
                    ignore_errors=args.ignore_errors,
                    on_error=_log if args.ignore_errors else None,
                    verbose=args.verbose,
                )
                if had_error:
                    exit_code = 1
            except OSError as err:
                _print_oserror(err.filename or p, err)
                exit_code = 1
        else:
            try:
                chown_one(p, uid, gid, follow_symlinks=not args.no_dereference, verbose=args.verbose)
            except OSError as err:
                _print_oserror(p, err)
                exit_code = 1
    return exit_code


if __name__ == "__main__":
    raise SystemExit(main())
