#!/usr/bin/env python3
"""HF3FS_IOC_PUNCH_HOLE over more chunks than one removal round.

The fuse daemon removes punched chunks in sequential rounds of at most
punch_hole_batch_chunks chunks; --batch-chunks must match the mount's setting, so
run.sh starts that mount with a small value. The ranges below cover more than
two rounds, with rounds that end inside a range and rounds that span several
ranges, plus an empty range. The test needs a directory with a small chunk size
on a mount started with read_hole_zerofill=true and FOPEN_DIRECT_IO opens, so
punched chunks below the file length read back as zeros instead of a short read
or stale page cache.
"""
import argparse
import errno
import fcntl
import os
import struct

PUNCH_HOLE_MAX = 1000
# struct Hf3fsIoctlPunchHoleArg { int n; size_t flags; size_t start[1000]; size_t end[1000]; }
PUNCH_HOLE_ARG = struct.Struct(f"=i4xQ{PUNCH_HOLE_MAX}Q{PUNCH_HOLE_MAX}Q")
HF3FS_IOC_PUNCH_HOLE = (1 << 30) | (PUNCH_HOLE_ARG.size << 16) | (ord("h") << 8) | 13


def punch_hole(fd, ranges):
    assert len(ranges) <= PUNCH_HOLE_MAX
    starts = [r[0] for r in ranges] + [0] * (PUNCH_HOLE_MAX - len(ranges))
    ends = [r[1] for r in ranges] + [0] * (PUNCH_HOLE_MAX - len(ranges))
    # A mutable buffer avoids Python's 1024-byte limit for immutable ioctl arguments.
    arg = bytearray(PUNCH_HOLE_ARG.pack(len(ranges), 0, *starts, *ends))
    fcntl.ioctl(fd, HF3FS_IOC_PUNCH_HOLE, arg)


def chunk_pattern(index, chunk_size):
    return struct.pack("<Q", index + 1) * (chunk_size // 8)


def write_file(path, num_chunks, chunk_size):
    fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_TRUNC, 0o644)
    try:
        for i in range(num_chunks):
            os.pwrite(fd, chunk_pattern(i, chunk_size), i * chunk_size)
        os.fsync(fd)
    finally:
        os.close(fd)


def check_file(path, num_chunks, chunk_size, punched):
    fd = os.open(path, os.O_RDONLY)
    try:
        assert os.fstat(fd).st_size == num_chunks * chunk_size
        zeros = bytes(chunk_size)
        for i in range(num_chunks):
            expected = zeros if i in punched else chunk_pattern(i, chunk_size)
            assert os.pread(fd, chunk_size, i * chunk_size) == expected, f"chunk {i} punched={i in punched}"
    finally:
        os.close(fd)


def test_multi_round(test_dir, chunk_size, batch_chunks):
    path = os.path.join(test_dir, "multi_round")
    b = batch_chunks
    num_chunks = 4 * b
    write_file(path, num_chunks, chunk_size)
    # Round 1 ends inside the first range; round 2 spans the rest of it, two small
    # ranges, an empty range and the start of a long one; later rounds finish it and
    # the last range reaches EOF.
    chunk_ranges = [
        (1, b + 3),
        (b + 4, b + 5),
        (b + 6, b + 6),
        (b + 7, b + 8),
        (2 * b, 3 * b + 2),
        (3 * b + 4, num_chunks),
    ]
    fd = os.open(path, os.O_RDWR)
    try:
        punch_hole(fd, [(s * chunk_size, e * chunk_size) for s, e in chunk_ranges])
    finally:
        os.close(fd)
    punched = {i for s, e in chunk_ranges for i in range(s, e)}
    assert len(punched) > 2 * batch_chunks
    check_file(path, num_chunks, chunk_size, punched)


def test_unaligned_removes_nothing(test_dir, chunk_size, batch_chunks):
    path = os.path.join(test_dir, "unaligned")
    b = batch_chunks
    num_chunks = b + 8
    write_file(path, num_chunks, chunk_size)
    fd = os.open(path, os.O_RDWR)
    try:
        # The valid first range spans more than one round; the unaligned last one must
        # reject the whole call before any chunk is removed.
        try:
            punch_hole(fd, [(0, (b + 2) * chunk_size), ((b + 4) * chunk_size, (b + 4) * chunk_size + 1)])
            raise AssertionError("expected EINVAL")
        except OSError as e:
            assert e.errno == errno.EINVAL, e
    finally:
        os.close(fd)
    check_file(path, num_chunks, chunk_size, set())


def expect_ebadf(path, flags, ranges):
    fd = os.open(path, flags)
    try:
        punch_hole(fd, ranges)
        raise AssertionError(f"expected EBADF for {path}")
    except OSError as e:
        assert e.errno == errno.EBADF, e
    finally:
        os.close(fd)


def test_needs_writable_fd(test_dir, chunk_size):
    path = os.path.join(test_dir, "writable_fd")
    write_file(path, 2, chunk_size)
    expect_ebadf(path, os.O_RDONLY, [(0, chunk_size)])
    check_file(path, 2, chunk_size, set())
    fd = os.open(path, os.O_WRONLY)
    try:
        punch_hole(fd, [(0, chunk_size)])
    finally:
        os.close(fd)
    check_file(path, 2, chunk_size, {0})
    # The daemon must reject a directory fd and still serve the mount.
    for ranges in ([], [(0, 0)]):
        expect_ebadf(test_dir, os.O_RDONLY | os.O_DIRECTORY, ranges)
    os.listdir(test_dir)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("test_dir")
    parser.add_argument("--batch-chunks", type=int, required=True, help="punch_hole_batch_chunks of the mount")
    args = parser.parse_args()
    assert args.batch_chunks >= 8, "the ranges need at least 8 chunks per round"
    os.makedirs(args.test_dir, exist_ok=True)
    probe = os.path.join(args.test_dir, "probe")
    with open(probe, "wb"):
        pass
    chunk_size = os.stat(probe).st_blksize
    os.unlink(probe)
    assert chunk_size <= 1 << 20, f"use a small chunk size, got {chunk_size}"
    test_multi_round(args.test_dir, chunk_size, args.batch_chunks)
    test_unaligned_removes_nothing(args.test_dir, chunk_size, args.batch_chunks)
    test_needs_writable_fd(args.test_dir, chunk_size)
    print("punch hole tests passed")
