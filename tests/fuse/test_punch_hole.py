import argparse
import errno
import fcntl
import os
import shutil
import struct

# Mirrors src/lib/api/fuse.h
HF3FS_IOCTL_PUNCH_HOLE_MAX = 1000
# struct Hf3fsIoctlPunchHoleArg { int n; size_t flags; size_t start[MAX]; size_t end[MAX]; }
ARG_FMT = f"=i4xQ{HF3FS_IOCTL_PUNCH_HOLE_MAX}Q{HF3FS_IOCTL_PUNCH_HOLE_MAX}Q"
ARG_SIZE = struct.calcsize(ARG_FMT)
# _IOW('h', 13, Hf3fsIoctlPunchHoleArg)
HF3FS_IOC_PUNCH_HOLE = (1 << 30) | (ARG_SIZE << 16) | (ord("h") << 8) | 13


def punch_hole(fd, n, ranges):
    start = [s for s, _ in ranges] + [0] * (HF3FS_IOCTL_PUNCH_HOLE_MAX - len(ranges))
    end = [e for _, e in ranges] + [0] * (HF3FS_IOCTL_PUNCH_HOLE_MAX - len(ranges))
    buf = bytearray(struct.pack(ARG_FMT, n, 0, *start, *end))
    fcntl.ioctl(fd, HF3FS_IOC_PUNCH_HOLE, buf, True)


def expect_errno(expected, fd, n, ranges):
    try:
        punch_hole(fd, n, ranges)
    except OSError as ex:
        assert ex.errno == expected, (n, ranges, ex)
        return
    assert False, f"punch_hole(n={n}) succeeded, expected {errno.errorcode[expected]}"


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("mount_point", type=str)
    parser.add_argument("test_path", type=str)
    args = parser.parse_args()

    assert ARG_SIZE == 16016, ARG_SIZE
    shutil.rmtree(args.test_path, ignore_errors=True)
    os.makedirs(args.test_path)

    # A directory fd must be rejected, not crash the fuse daemon.
    dfd = os.open(args.test_path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        expect_errno(errno.EISDIR, dfd, 1, [(0, 0)])
    finally:
        os.close(dfd)

    path = os.path.join(args.test_path, "file")
    chunk = os.stat(args.test_path).st_blksize
    with open(path, "wb") as f:
        f.write(b"a" * chunk + b"b" * chunk)

    fd = os.open(path, os.O_RDWR)
    try:
        # n out of range must be rejected before the daemon reads start[]/end[].
        expect_errno(errno.EINVAL, fd, HF3FS_IOCTL_PUNCH_HOLE_MAX + 1, [])
        expect_errno(errno.EINVAL, fd, -1, [])
        expect_errno(errno.EINVAL, fd, 2**31 - 1, [])
        # Unaligned range.
        expect_errno(errno.EINVAL, fd, 1, [(1, chunk)])

        # Read-only user config must reject punch hole like any other write.
        set_conf = os.path.join(args.mount_point, "3fs-virt", "set-conf", "usr.readonly")
        os.symlink("true", set_conf)
        try:
            expect_errno(errno.EROFS, fd, 1, [(0, chunk)])
        finally:
            os.symlink("false", set_conf)

        # Valid request still works: drop the first chunk, keep the second.
        punch_hole(fd, 1, [(0, chunk)])
    finally:
        os.close(fd)

    # Read the untouched chunk first: a short read of the punched chunk makes the
    # kernel shrink its cached file size, which would hide the second chunk.
    fd = os.open(path, os.O_RDONLY)
    try:
        assert os.pread(fd, chunk, chunk) == b"b" * chunk, "second chunk changed"
        assert b"a" not in os.pread(fd, chunk, 0), "first chunk not punched"
    finally:
        os.close(fd)

    print("test finish")
