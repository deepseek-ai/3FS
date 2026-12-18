#!/usr/bin/env python3
"""Incremental readdir correctness test for 3FS FUSE mounts.

Why
---
src/fuse used to serve a real directory's readdir by pulling *every* meta
listing page on the first call (the meta page size is 256, see
AsyncFuse.cc appendMetaDirPage).  The change under test pulls pages on demand while
the kernel walks the directory offsets.  Both designs must return exactly the
same directory contents, so this test asserts listing *correctness* - exact set
equality, no duplicates, no omissions, stable offsets - across meta page
boundaries (255/256/257 entries and beyond), offset continuations, concurrent
readers and concurrent mutations.  It is not a performance test.

Usage (the same calling convention as tests/fuse/run.sh, which passes the
mount subdirectory as the only positional argument):

    python3 test_incremental_readdir.py <workdir> [options]

    # full run against a mounted 3FS, run.sh style:
    SUBDIR=${MOUNT1}/test/incr-readdir-$(date +%s)
    mkdir -p "$SUBDIR"
    python3 tests/fuse/test_incremental_readdir.py "$SUBDIR"
    rmdir "$SUBDIR"

    # faster smoke run (600-entry large directory) and a full default run:
    python3 tests/fuse/test_incremental_readdir.py "$SUBDIR" --quick
    python3 tests/fuse/test_incremental_readdir.py "$SUBDIR" --count 5000 --threads 8

<workdir> must be a writable directory on the mount under test (run.sh creates
one private SUBDIR per mount).  The script creates exactly one private
subdirectory below it, does every write there, and removes it again; --keep
leaves it behind for debugging.  Listing the mount root is read-only.

Environment gaps (unwritable workdir, no getdents64, no 3fs-virt above the
workdir, a filesystem that rejects UTF-8 / NAME_MAX names) print SKIP and exit
0; --strict turns any SKIP into a failure, which is useful when the harness
must be sure the test really ran rather than skipped.

Only the standard library is used.  The script also runs on a local filesystem
as a Linux/POSIX oracle; the 3FS-specific checks then skip.
"""

import argparse
import ctypes
import errno
import os
import platform
import random
import shutil
import struct
import sys
import tempfile
import threading
import time

# server.meta listing page used by AsyncFuse.cc appendMetaDirPage(userInfo, ino, ..., 256, false)
META_PAGE_SIZE = 256
NAME_MAX = 255

# linux_dirent64.d_type values (see getdents64(2))
DT_UNKNOWN, DT_DIR, DT_REG, DT_LNK = 0, 4, 8, 10

# syscall numbers for platforms whose libc does not export getdents64 directly
SYS_GETDENTS64 = {
    "x86_64": 217,
    "i686": 220,
    "aarch64": 61,
    "riscv64": 61,
    "armv7l": 217,
    "ppc64le": 202,
    "s390x": 220,
}

_DIRENT64_MIN = 19  # ino(8) + off(8) + reclen(2) + type(1)
_DIRENT64_FMT = "<QqHB"
_DOT_ENTRIES = (b".", b"..")

RESULTS = []


class Skipped(Exception):
    pass


def skip(reason):
    raise Skipped(reason)


def run_case(name, fn):
    print(f"- {name}", flush=True)
    started = time.monotonic()
    try:
        fn()
        status, detail = "PASS", ""
    except Skipped as ex:
        status, detail = "SKIP", str(ex)
    except AssertionError as ex:
        status, detail = "FAIL", str(ex)
    except Exception as ex:  # report and keep running the rest of the matrix
        status, detail = "ERROR", f"{type(ex).__name__}: {ex}"
    elapsed = time.monotonic() - started
    suffix = f": {detail}" if detail else ""
    print(f"  {status} ({elapsed:.1f}s){suffix}", flush=True)
    RESULTS.append((name, status, detail))


# --------------------------------------------------------------------------- #
# directory helpers
# --------------------------------------------------------------------------- #


def entry_names(count, prefix="e", start=0):
    """Deterministic, unique, fixed-width names."""
    width = max(3, len(str(start + max(count, 1))))
    return [f"{prefix}{i:0{width}d}" for i in range(start, start + count)]


def new_dir(root, name):
    path = os.path.join(root, name)
    os.mkdir(path)
    return path


def create_entries(path, names):
    base = os.fsencode(path)
    for name in names:
        fd = os.open(os.path.join(base, as_bytes(name)), os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o644)
        os.close(fd)


def unlink_entries(path, names):
    base = os.fsencode(path)
    for name in names:
        os.unlink(os.path.join(base, as_bytes(name)))


def as_bytes(name):
    return os.fsencode(name) if isinstance(name, str) else name


def _show(names, limit=5):
    return [os.fsdecode(n) for n in sorted(names)[:limit]]


def listing_problems(actual, expected):
    """Return a list of human readable set/duplicate problems, empty when equal."""
    actual_b = [as_bytes(n) for n in actual]
    actual_set = set(actual_b)
    expected_set = {as_bytes(n) for n in expected}
    problems = []
    if len(actual_b) != len(actual_set):
        counts = {}
        for name in actual_b:
            counts[name] = counts.get(name, 0) + 1
        dupes = [name for name, count in counts.items() if count > 1]
        problems.append(f"{len(actual_b) - len(actual_set)} duplicate entrie(s), e.g. {_show(dupes)}")
    missing = expected_set - actual_set
    if missing:
        problems.append(f"{len(missing)} missing, e.g. {_show(missing)}")
    extra = actual_set - expected_set
    if extra:
        problems.append(f"{len(extra)} unexpected, e.g. {_show(extra)}")
    return problems


def check_listing(label, actual, expected):
    problems = listing_problems(actual, expected)
    assert not problems, f"{label}: expected {len(expected)} entries: " + "; ".join(problems)


def list_and_check(path, expected, label):
    names = os.listdir(path)
    check_listing(f"{label} [os.listdir]", names, expected)
    return names


def scandir_and_check(path, expected, label, check_type=False):
    names = []
    type_problems = []
    with os.scandir(path) as entries:
        for entry in entries:
            names.append(entry.name)
            if check_type:
                # d_type may be DT_UNKNOWN; the Direntry accessors then stat it
                is_dir = entry.is_dir(follow_symlinks=False)
                is_link = entry.is_symlink()
                is_file = entry.is_file(follow_symlinks=False)
                if sum((is_dir, is_link, is_file)) != 1:
                    type_problems.append(f"{entry.name}: dir={is_dir} file={is_file} link={is_link}")
    check_listing(f"{label} [os.scandir]", names, expected)
    assert not type_problems, f"{label}: entry type mismatch: {type_problems[:5]}"
    return names


# --------------------------------------------------------------------------- #
# raw getdents64 access - lets the test drive offsets one entry at a time and
# seek back to arbitrary (page-boundary) offsets, which os.scandir hides.
# --------------------------------------------------------------------------- #


def _make_getdents64():
    """Return call(fd, size) -> bytes, or None when getdents64 is unavailable."""
    if not sys.platform.startswith("linux"):
        return None
    try:
        libc = ctypes.CDLL(None, use_errno=True)
    except OSError:
        return None
    direct = getattr(libc, "getdents64", None)
    syscall_nr = SYS_GETDENTS64.get(platform.machine())
    if direct is None and syscall_nr is None:
        return None
    if direct is not None:
        direct.argtypes = [ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t]
        direct.restype = ctypes.c_long
    else:
        libc.syscall.argtypes = [ctypes.c_long, ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t]
        libc.syscall.restype = ctypes.c_long

    def call(fd, size):
        buf = ctypes.create_string_buffer(size)
        if direct is not None:
            ret = direct(fd, buf, size)
        else:
            ret = libc.syscall(syscall_nr, fd, buf, size)
        if ret < 0:
            code = ctypes.get_errno()
            raise OSError(code, os.strerror(code))
        return buf.raw[:ret]

    return call


def require_getdents64():
    call = _make_getdents64()
    if call is None:
        skip("getdents64 is unavailable on this platform")
    return call


def parse_dirents(raw):
    """Parse a getdents64 buffer into [(name(bytes), d_type, d_off, reclen)]."""
    records = []
    offset = 0
    total = len(raw)
    while offset < total:
        if offset + _DIRENT64_MIN > total:
            raise AssertionError(f"truncated dirent record at {offset}/{total}")
        _ino, d_off, d_reclen, d_type = struct.unpack_from(_DIRENT64_FMT, raw, offset)
        if d_reclen < _DIRENT64_MIN or offset + d_reclen > total:
            raise AssertionError(f"malformed dirent at {offset}: reclen={d_reclen}, remaining={total - offset}")
        name = raw[offset + _DIRENT64_MIN:offset + d_reclen].split(b"\0", 1)[0]
        if name not in _DOT_ENTRIES:  # os.listdir/os.scandir filter them; do the same
            records.append((name, d_type, d_off, d_reclen))
        offset += d_reclen
    assert offset == total, f"dirent records did not fill the buffer: {offset} != {total}"
    return records


def open_dir(path):
    return os.open(path, os.O_RDONLY | os.O_DIRECTORY)


def read_dir_names(call, path, max_calls):
    """Full listing of a directory as bytes names, in readdir order."""
    fd = open_dir(path)
    try:
        return [record[0] for record in read_getdents64(call, fd, 1 << 16, max_calls)]
    finally:
        os.close(fd)


def read_getdents64(call, fd, size, max_calls):
    """Drain a directory fd, returning parsed records."""
    records = []
    for _ in range(max_calls):
        raw = call(fd, size)
        if not raw:
            return records
        records.extend(parse_dirents(raw))
    raise AssertionError(f"getdents64 did not terminate after {max_calls} calls")


def dirent_size_bounds(call, path, probe=1 << 16):
    """(max, min) single-record sizes, used to force one entry per call."""
    fd = open_dir(path)
    try:
        raw = call(fd, probe)
    finally:
        os.close(fd)
    records = parse_dirents(raw)
    assert records, f"getdents64 returned no directory records for {path}"
    reclens = [record[3] for record in records]
    return max(reclens), min(reclens)


# --------------------------------------------------------------------------- #
# cases
# --------------------------------------------------------------------------- #


def case_empty(root):
    path = new_dir(root, "empty")
    list_and_check(path, [], "empty directory")
    scandir_and_check(path, [], "empty directory")


def case_single(root):
    path = new_dir(root, "single")
    create_entries(path, ["only-entry"])
    list_and_check(path, ["only-entry"], "single-entry directory")
    scandir_and_check(path, ["only-entry"], "single-entry directory", check_type=True)


def case_page_boundaries(root):
    """Grow across 255/256/257/512/600 entries, then shrink across the same boundaries."""
    path = new_dir(root, "boundaries")
    everything = entry_names(600, prefix="b")
    created = 0

    def grow_to(size):
        nonlocal created
        create_entries(path, everything[created:size])
        created = size
        label = f"{size} entries ({size // META_PAGE_SIZE} full page(s), {size % META_PAGE_SIZE} in the last)"
        list_and_check(path, everything[:size], label)
        scandir_and_check(path, everything[:size], label)

    grow_to(255)  # last entry that fits in the first meta page
    grow_to(256)  # exactly one full meta page
    grow_to(257)  # first entry of the second meta page
    grow_to(512)  # exactly two full meta pages
    grow_to(600)  # three pages, the last one partial

    # delete the first 344 entries: 256 entries remain, a fresh handle must not
    # leak cached entries from the previous, larger listing
    unlink_entries(path, everything[:344])
    remaining = everything[344:]
    list_and_check(path, remaining, f"{len(remaining)} entries after deleting the first 344")
    scandir_and_check(path, remaining, f"{len(remaining)} entries after deleting the first 344")

    unlink_entries(path, remaining[:1])
    remaining = remaining[1:]
    list_and_check(path, remaining, f"{len(remaining)} entries after deleting one more")

    unlink_entries(path, remaining)
    list_and_check(path, [], "empty again after deleting every entry")
    scandir_and_check(path, [], "empty again after deleting every entry")


def case_mixed_types(root):
    """A directory and a symlink straddling the meta page boundary, with d_type checks."""
    path = new_dir(root, "mixed")
    files = entry_names(255, prefix="f")
    create_entries(path, files)
    os.mkdir(os.path.join(path, "sub-dir"))  # entry 256
    os.symlink(files[0], os.path.join(path, "sym-link"))  # entry 257
    expected = files + ["sub-dir", "sym-link"]
    assert len(expected) == 257
    list_and_check(path, expected, "257 entries with a dir and a symlink")
    scandir_and_check(path, expected, "257 entries with a dir and a symlink", check_type=True)


def case_large_setup(root, count, shared):
    path = new_dir(root, "large")
    expected = entry_names(count, prefix="L")
    create_entries(path, expected)
    shared["large"] = (path, expected)


def require_large(shared):
    if "large" not in shared:
        skip("the large directory could not be created")
    return shared["large"]


def case_large_listing(shared):
    path, expected = require_large(shared)
    list_and_check(path, expected, f"os.listdir over {len(expected)} entries")
    scandir_and_check(path, expected, f"os.scandir over {len(expected)} entries")


def case_getdents64_one_entry(shared):
    """One entry per getdents64 call: thousands of offset continuations in a row."""
    path, expected = require_large(shared)
    call = require_getdents64()
    max_reclen, _ = dirent_size_bounds(call, path)
    fd = open_dir(path)
    try:
        records = read_getdents64(call, fd, max_reclen, len(expected) * 3 + 64)
    finally:
        os.close(fd)
    assert len(records) == len(expected), (
        f"one-entry getdents64 walk returned {len(records)} records, expected {len(expected)} "
        "(duplicates or omissions across offset continuations)")
    check_listing("one-entry getdents64 walk", [record[0] for record in records], expected)
    bad_types = [(record[0], record[1]) for record in records if record[1] not in (DT_UNKNOWN, DT_REG)]
    assert not bad_types, f"getdents64 reported wrong entry types, e.g. {bad_types[:5]}"
    offsets = [record[2] for record in records]
    # 3FS hands out index-based offsets that strictly increase. A generic
    # filesystem treats d_off as an opaque cookie (tmpfs can go backwards) while
    # continuation still works, so only check the ordering on 3FS; resuming an
    # offset is covered by offset_resume_checks on either filesystem.
    if is_3fs_workdir(shared.get("workdir", "")):
        for previous, current in zip(offsets, offsets[1:]):
            assert current > previous, f"readdir offsets did not advance: {previous} -> {current}"


def offset_resume_checks(call, path, expected, indices):
    """Seek back to the offset of a chosen entry and drain on the same stream."""
    expected_count = len(expected)
    for index in indices:
        fd = open_dir(path)
        calls = 0
        try:
            consumed = []
            while len(consumed) < index + 1:
                calls += 1
                assert calls <= 4 * (index + 2) + 64, (
                    f"getdents64 kept returning data without reaching entry {index}")
                raw = call(fd, 1 << 16)
                if not raw:
                    break
                consumed.extend(parse_dirents(raw))
            assert len(consumed) >= index + 1, (
                f"directory ended after {len(consumed)} entries, cannot resume at entry {index}")
            os.lseek(fd, consumed[index][2], os.SEEK_SET)
            rest = read_getdents64(call, fd, 1 << 16, expected_count * 3 + 64)
        finally:
            os.close(fd)
        seen = [record[0] for record in consumed[:index + 1]] + [record[0] for record in rest]
        check_listing(f"offset continuation after entry {index}", seen, expected)


def case_offset_resume(root, count=513):
    """Resume exactly on the meta page boundaries of a 3-page directory."""
    call = require_getdents64()
    path = new_dir(root, "resume")
    expected = entry_names(count, prefix="r")
    create_entries(path, expected)
    list_and_check(path, expected, f"full listing of the {count}-entry resume directory")
    indices = sorted({127, META_PAGE_SIZE - 2, META_PAGE_SIZE - 1, META_PAGE_SIZE,
                      META_PAGE_SIZE + 1, 2 * META_PAGE_SIZE - 1, 2 * META_PAGE_SIZE})
    offset_resume_checks(call, path, expected, indices)


def case_offset_resume_large(shared, count, rng):
    """The same resume check on the big directory, including a random offset."""
    path, expected = require_large(shared)
    call = require_getdents64()
    indices = {META_PAGE_SIZE - 1, META_PAGE_SIZE, count // 2, count - 2}
    if count > 8:
        indices.update(rng.sample(range(1, count - 1), min(3, count - 2)))
    offset_resume_checks(call, path, expected, sorted(i for i in indices if 0 <= i < count - 1))


def case_interleaved_handles(root, count=600):
    """Two independent directory handles advancing entry by entry against each other."""
    path = new_dir(root, "interleaved")
    expected = entry_names(count, prefix="i")
    create_entries(path, expected)
    with os.scandir(path) as first, os.scandir(path) as second:
        iterators = ((iter(first), []), (iter(second), []))
        while True:
            progressed = False
            for iterator, collected in iterators:
                try:
                    collected.append(next(iterator).name)
                    progressed = True
                except StopIteration:
                    pass
            if not progressed:
                break
        got_first, got_second = iterators[0][1], iterators[1][1]
    check_listing(f"interleaved handle A over {count} entries", got_first, expected)
    check_listing(f"interleaved handle B over {count} entries", got_second, expected)


def case_concurrent_threads(shared, threads):
    """Several threads list the same directory through their own handles at once."""
    path, expected = require_large(shared)
    barrier = threading.Barrier(threads)
    failures = []
    lock = threading.Lock()

    def worker(index):
        problems = []
        try:
            barrier.wait(timeout=300)
            if index % 2:
                with os.scandir(path) as entries:
                    names = [entry.name for entry in entries]
            else:
                names = os.listdir(path)
            problems = listing_problems(names, expected)
        except Exception as ex:  # surfaced as a reader failure below
            problems = [f"{type(ex).__name__}: {ex}"]
        if problems:
            with lock:
                failures.append(f"reader {index}: " + "; ".join(problems))

    workers = [threading.Thread(target=worker, args=(i,), name=f"listdir-{i}") for i in range(threads)]
    for thread in workers:
        thread.start()
    for thread in workers:
        thread.join(timeout=600)
    alive = [thread.name for thread in workers if thread.is_alive()]
    assert not alive, f"listdir threads did not finish: {alive}"
    assert not failures, f"{len(failures)}/{threads} concurrent readers disagreed: {failures[:3]}"


def case_concurrent_processes(shared, workers):
    """Forked processes listing the same directory concurrently."""
    path, expected = require_large(shared)
    if not hasattr(os, "fork"):
        skip("os.fork is unavailable")
    workers = max(2, min(workers, 4))
    expected_bytes = {as_bytes(name) for name in expected}
    pids = []
    try:
        for _ in range(workers):
            pid = os.fork()
            if pid == 0:  # child: list and exit without touching the parent state
                code = 1
                try:
                    names = [as_bytes(name) for name in os.listdir(path)]
                    if len(names) == len(expected_bytes) and set(names) == expected_bytes:
                        code = 0
                    else:
                        code = 3
                except BaseException:
                    code = 4
                os._exit(code)
            pids.append(pid)
    except OSError as ex:
        skip(f"fork failed: {ex}")
    bad = []
    for pid in pids:
        _, status = os.waitpid(pid, 0)
        if not os.WIFEXITED(status) or os.WEXITSTATUS(status) != 0:
            bad.append({"pid": pid, "status": status,
                        "exit": os.WEXITSTATUS(status) if os.WIFEXITED(status) else None})
    assert not bad, f"forked listdir readers disagreed with the expected listing: {bad}"


def case_mutate_then_list(root):
    """Create, grow past a page boundary, delete part, empty - re-listing each time."""
    path = new_dir(root, "mutate")
    everything = entry_names(328, prefix="m")
    create_entries(path, everything[:META_PAGE_SIZE])
    label = f"{META_PAGE_SIZE} entries (exactly one meta page)"
    list_and_check(path, everything[:META_PAGE_SIZE], label)
    scandir_and_check(path, everything[:META_PAGE_SIZE], label)

    create_entries(path, everything[META_PAGE_SIZE:])
    label = f"{len(everything)} entries after growing past the page boundary"
    list_and_check(path, everything, label)
    scandir_and_check(path, everything, label)

    unlink_entries(path, everything[:128])
    remaining = everything[128:]
    label = f"{len(remaining)} entries after deleting the first 128"
    list_and_check(path, remaining, label)
    scandir_and_check(path, remaining, label)

    unlink_entries(path, remaining)
    list_and_check(path, [], "empty after deleting every entry")
    scandir_and_check(path, [], "empty after deleting every entry")


def changed_listing_problems(seen, existed, survivors):
    """Invariants that hold even while the directory is being deleted from."""
    seen_bytes = [as_bytes(name) for name in seen]
    seen_set = set(seen_bytes)
    existed = {as_bytes(name) for name in existed}
    survivors = {as_bytes(name) for name in survivors}
    problems = []
    if len(seen_bytes) != len(seen_set):
        problems.append(f"{len(seen_bytes) - len(seen_set)} duplicate entries while the directory changed")
    if seen_set - existed:
        problems.append(f"iteration returned names that never existed, e.g. {_show(seen_set - existed)}")
    missing = survivors - seen_set
    if missing:
        problems.append(f"{len(missing)} entries that survived the concurrent deletes were skipped, "
                        f"e.g. {_show(missing)}")
    return problems


def case_mutate_during_scandir(root, count=600):
    """Delete entries while a scandir stream is still open; the stream must stay consistent."""
    path = new_dir(root, "mutate-scandir")
    everything = entry_names(count, prefix="s")
    create_entries(path, everything)
    order = os.listdir(path)
    victims = order[300:350]
    existed = {as_bytes(name) for name in order}
    survivors = existed - {as_bytes(name) for name in victims}
    seen = []
    with os.scandir(path) as entries:
        for index, entry in enumerate(entries):
            seen.append(entry.name)
            if index == 99:
                unlink_entries(path, victims)
    problems = changed_listing_problems(seen, existed, survivors)
    assert not problems, "scandir during concurrent deletes: " + "; ".join(problems)


def case_mutate_during_getdents64(root, count=600):
    """Same, but with getdents64 offsets: the delete lands inside a not-yet-fetched meta page."""
    call = require_getdents64()
    path = new_dir(root, "mutate-getdents")
    everything = entry_names(count, prefix="s")
    create_entries(path, everything)
    order = read_dir_names(call, path, count * 3 + 64)
    existed = set(order)

    fd = open_dir(path)
    seen = []
    victims = []
    calls = 0
    try:
        while True:
            calls += 1
            assert calls <= 4 * count + 64, "getdents64 did not terminate while the directory changed"
            raw = call(fd, 1 << 16)
            if not raw:
                break
            for record in parse_dirents(raw):
                seen.append(record[0])
            if not victims and len(seen) >= META_PAGE_SIZE:
                # delete entries that the pre-scan order still puts ahead of this
                # stream: they live in a meta page the daemon cannot have fetched
                # for these offsets yet
                start = len(seen) + 32
                victims = order[start:start + 50] if start + 50 <= len(order) else order[-50:]
                unlink_entries(path, victims)
    finally:
        os.close(fd)
    assert victims, "the iteration ended before the concurrent delete could be issued"
    survivors = existed - set(victims)
    problems = changed_listing_problems(seen, existed, survivors)
    assert not problems, "getdents64 during concurrent deletes: " + "; ".join(problems)


def case_utf8_names(root):
    """Multi-byte UTF-8 names mixed with ASCII entries across a page boundary."""
    path = new_dir(root, "utf8")
    expected = [
        "café-文字-😀",
        "snowman-\u2603",
        "кириллица-και-ελληνικά",
        "日本語のファイル名",
        "emoji-👨‍👩‍👧‍👦-zwj",
        "combining-e\u0301",
    ] + entry_names(META_PAGE_SIZE + 1 - 6, prefix="u")  # 257 entries in total
    try:
        create_entries(path, expected)
    except OSError as ex:
        if ex.errno in (errno.EINVAL, errno.EILSEQ, errno.ENOTSUP, errno.EOPNOTSUPP):
            skip(f"filesystem rejected UTF-8 file names: {ex}")
        raise
    check_listing("UTF-8 names [os.listdir]", os.listdir(path), expected)
    check_listing("UTF-8 names [os.listdir on bytes path]",
                  os.listdir(os.fsencode(path)), [as_bytes(name) for name in expected])
    scandir_and_check(path, expected, "UTF-8 names")


def case_long_names(root):
    """255-byte ASCII and multi-byte names next to a page-boundary crossing."""
    path = new_dir(root, "long")
    long_names = ["a" * NAME_MAX, "\u00e9" * (NAME_MAX // 2) + "x"]  # both exactly NAME_MAX bytes
    long_names += entry_names(META_PAGE_SIZE + 1 - len(long_names), prefix="n")
    try:
        create_entries(path, long_names)
    except OSError as ex:
        if ex.errno in (errno.ENAMETOOLONG, errno.EINVAL):
            skip(f"filesystem rejected {NAME_MAX}-byte names: {ex}")
        raise
    label = f"{NAME_MAX}-byte names crossing a page boundary"
    list_and_check(path, long_names, label)
    scandir_and_check(path, long_names, label)


def find_mount_root(start):
    """The mount root at or above `start`, found from the filesystem boundary.

    The mount root is the highest directory on the path that still lives on the
    mount's own device: walking up, the first directory whose parent is on a
    different device is the mount point. This deliberately does not consult the
    listing itself -- the assertions below exist to check the root listing, so
    making the listing a precondition would turn a regression into a skip.
    """
    current = os.path.realpath(start)
    try:
        dev = os.stat(current).st_dev
    except OSError:
        return None
    while True:
        parent = os.path.dirname(current)
        if parent == current:
            return None
        try:
            if os.stat(parent).st_dev != dev:
                return current
        except OSError:
            return None
        current = parent


def is_3fs_mount(path):
    """Whether `path` is the root of a 3FS mount, decided by lookup.

    The 3FS root resolves 3fs-virt/set-conf. This is a LOOKUP, not a listing: the
    root's listing is exactly what the virt case asserts, so consulting it here
    would turn a regression into a skip. A plain filesystem used as the POSIX
    oracle (e.g. /dev/shm) fails this, and the 3FS-specific cases skip there.
    """
    try:
        return os.path.isdir(os.path.join(path, "3fs-virt", "set-conf"))
    except OSError:
        return False


def is_3fs_workdir(workdir):
    if not workdir:
        return False
    root = find_mount_root(workdir)
    return root is not None and is_3fs_mount(root)


def case_readdirplus_expired_binding(root):
    directory = new_dir(root, "expired_binding")
    path = os.path.join(directory, "a_target")
    mount = find_mount_root(root)
    timeout = 0.0
    if mount and is_3fs_mount(mount):
        config = os.path.join(mount, "3fs-virt", "get-conf", "usr.entry_timeout")
        timeout = float(os.readlink(config))
    assert 0 <= timeout <= 60, "entry timeout too large for this regression test"
    with open(path, "wb") as stream:
        stream.write(b"OLD")
    create_entries(directory, ["filler"])
    call = require_getdents64()
    oldfd = os.open(path, os.O_RDONLY)
    dfd = open_dir(directory)
    try:
        oldino = os.fstat(oldfd).st_ino
        assert any(record[0] == b"a_target" for record in parse_dirents(call(dfd, 256)))
        os.rename(path, os.path.join(directory, "z_moved"))
        with open(path, "wb") as stream:
            stream.write(b"NEW_NEW")
        newino = os.stat(path).st_ino
        assert oldino != newino, "replacement did not create a new inode"
        time.sleep(timeout + 0.5)
        # Offset zero selects READDIRPLUS even when the kernel uses its auto mode.
        os.lseek(dfd, 0, os.SEEK_SET)
        assert any(record[0] == b"a_target" for record in parse_dirents(call(dfd, 256)))
        assert os.stat(path).st_ino == newino, "expired listing rebound the path to the old inode"
        with open(path, "rb") as stream:
            assert stream.read() == b"NEW_NEW", "expired listing made open read the old file"
    finally:
        os.close(dfd)
        os.close(oldfd)


def case_root_listing_virt(workdir):
    """The mount root reports the injected /3fs-virt entry as a directory."""
    mount_root = find_mount_root(workdir)
    if mount_root is None:
        skip("no mount boundary above the workdir")
    if not is_3fs_mount(mount_root):
        skip(f"{mount_root} is not a 3FS mount (POSIX oracle run)")
    call = require_getdents64()
    fd = open_dir(mount_root)
    try:
        # The position of the virtual entry in the listing is not part of the
        # contract, so read the whole root to EOF and look for it there. The root
        # is not created by this test and can hold many entries, so the guard
        # bounds the total records, not the number of pages; it only trips on a
        # listing that never reaches EOF.
        max_records = 1 << 21
        records = []
        while True:
            raw = call(fd, 1 << 16)
            if not raw:
                break
            records.extend(parse_dirents(raw))
            if len(records) > max_records:
                raise AssertionError(
                    f"listing of the mount root {mount_root} did not reach EOF "
                    f"within {max_records} records")
    finally:
        os.close(fd)
    virt = [record for record in records if record[0] == b"3fs-virt"]
    assert virt, (
        f"raw listing of the mount root {mount_root} ({len(records)} records) has no "
        "3fs-virt entry injected by the readdir path")
    # d_type comes straight out of the readdir/readdirplus entry. A zeroed entry
    # (nodeid 0 => DT_UNKNOWN) is visible here, whereas DirEntry.is_dir() would
    # fall back to stat() and hide it behind a successful LOOKUP.
    assert virt[0][1] == DT_DIR, (
        f"3fs-virt was reported with d_type {virt[0][1]}, expected DT_DIR ({DT_DIR})")


# --------------------------------------------------------------------------- #
# setup/teardown and runner
# --------------------------------------------------------------------------- #


def cleanup_test_root(test_root, identity, keep):
    if keep:
        print(f"keeping test directory {test_root} (--keep)", flush=True)
        return []
    if not os.path.lexists(test_root):
        return []
    current = os.stat(test_root)
    if (current.st_dev, current.st_ino) != identity:
        return [f"refusing to remove {test_root}: it was replaced by another directory"]
    for attempt in range(3):
        try:
            shutil.rmtree(test_root)
            break
        except OSError as ex:
            if attempt == 2:
                return [f"could not remove {test_root}: {ex}"]
            time.sleep(1.0)
    if os.path.lexists(test_root):
        return [f"test directory {test_root} still exists after rmtree"]
    return []


def build_cases(test_root, workdir, count, threads, rng):
    shared = {"workdir": workdir}
    return [
        ("readdirplus_expired_binding", lambda: case_readdirplus_expired_binding(test_root)),
        ("empty_directory", lambda: case_empty(test_root)),
        ("single_entry", lambda: case_single(test_root)),
        ("page_boundaries_255_256_257_512_600", lambda: case_page_boundaries(test_root)),
        ("mixed_entry_types_257", lambda: case_mixed_types(test_root)),
        ("large_directory_setup", lambda: case_large_setup(test_root, count, shared)),
        ("large_directory_listdir_and_scandir", lambda: case_large_listing(shared)),
        ("large_directory_getdents64_one_entry_per_call",
         lambda: case_getdents64_one_entry(shared)),
        ("offset_continuation_meta_page_boundaries", lambda: case_offset_resume(test_root)),
        ("offset_continuation_large_directory",
         lambda: case_offset_resume_large(shared, count, rng)),
        ("interleaved_handles", lambda: case_interleaved_handles(test_root)),
        ("concurrent_threads_listdir", lambda: case_concurrent_threads(shared, threads)),
        ("concurrent_processes_listdir", lambda: case_concurrent_processes(shared, threads)),
        ("mutate_then_list", lambda: case_mutate_then_list(test_root)),
        ("mutate_during_scandir", lambda: case_mutate_during_scandir(test_root)),
        ("mutate_during_getdents64", lambda: case_mutate_during_getdents64(test_root, count)),
        ("utf8_names_257", lambda: case_utf8_names(test_root)),
        ("long_names_near_name_max", lambda: case_long_names(test_root)),
        ("root_listing_keeps_virt_dir", lambda: case_root_listing_virt(workdir)),
    ]


def main():
    parser = argparse.ArgumentParser(description="Incremental readdir correctness test (3FS FUSE)")
    parser.add_argument("workdir", help="writable directory on the mount under test")
    parser.add_argument("--count", type=int, default=5000,
                        help="entries in the large directory (default: 5000, must exceed the 256 meta page)")
    parser.add_argument("--threads", type=int, default=8, help="concurrent listdir readers (default: 8)")
    parser.add_argument("--quick", action="store_true", help="reduce counts for a smoke run")
    parser.add_argument("--strict", action="store_true", help="treat SKIP as a failure")
    parser.add_argument("--keep", action="store_true", help="keep the test directory for debugging")
    parser.add_argument("--seed", type=int, default=20250607, help="seed for the sampled offsets")
    args = parser.parse_args()

    rng = random.Random(args.seed)
    count = args.count
    threads = max(1, args.threads)
    if args.quick:
        count = min(count, 600)
        threads = min(threads, 4)
    count = max(count, 2 * META_PAGE_SIZE + 1)  # keep the large directory genuinely multi-page

    workdir = os.path.realpath(args.workdir)
    print(f"incremental readdir test: workdir={workdir} count={count} threads={threads} "
          f"meta_page_size={META_PAGE_SIZE}", flush=True)
    if not os.path.isdir(workdir):
        print(f"SKIP: {workdir!r} is not a directory", flush=True)
        return 1 if args.strict else 0
    try:
        test_root = tempfile.mkdtemp(prefix=".incr-readdir-", dir=workdir)
    except OSError as ex:
        print(f"SKIP: cannot create a test directory under {workdir!r}: {ex}", flush=True)
        return 1 if args.strict else 0

    root_stat = os.stat(test_root)
    identity = (root_stat.st_dev, root_stat.st_ino)
    print(f"test directory: {test_root}", flush=True)
    cases = build_cases(test_root, workdir, count, threads, rng)
    try:
        for name, fn in cases:
            run_case(name, fn)
    finally:
        problems = cleanup_test_root(test_root, identity, args.keep)
        for problem in problems:
            print(f"WARNING: {problem}", flush=True)
        RESULTS.append(("cleanup", "FAIL" if problems else "PASS", "; ".join(problems)))

    failed = [result for result in RESULTS if result[1] in ("FAIL", "ERROR")]
    skipped = [result for result in RESULTS if result[1] == "SKIP"]
    passed = [result for result in RESULTS if result[1] == "PASS"]
    print(f"\n=== {len(RESULTS)} cases: {len(passed)} passed, {len(failed)} failed, "
          f"{len(skipped)} skipped ===", flush=True)
    for name, status, detail in failed + skipped:
        print(f"  {status}: {name}" + (f": {detail}" if detail else ""), flush=True)
    if failed:
        return 1
    if skipped and args.strict:
        print("--strict: treating SKIP as a failure", flush=True)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
