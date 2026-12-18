#!/usr/bin/env python3
"""Mounted end-to-end checks for the direct-I/O Meta JSON command file."""
import concurrent.futures
import errno
import fcntl
import json
import os
from pathlib import Path
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tools.fs.meta_json import MAX_IOCTL_CAPACITY, IOCTL_COMMAND, MAX_REQUEST, MAX_RESPONSE, meta_json, meta_json_ioctl, meta_json_ioctl_command


def expect_errno(code, fn):
    try:
        fn()
    except OSError as error:
        assert error.errno == code, error
    else:
        raise AssertionError(f"expected errno {code}")


def check_bound_ioctl(mountpoint, workdir):
    query = '{"op":"capabilities","inode":"forged","bound_inode":"forged"}'
    with tempfile.TemporaryDirectory(prefix="meta-json-", dir=workdir) as directory:
        path = os.path.join(directory, "file")
        fd = os.open(path, os.O_CREAT | os.O_RDWR, 0o600)
        dirfd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
        try:
            for target in (fd, dirfd):
                result = json.loads(meta_json_ioctl(target, query))
                assert int(result["bound_inode"], 16) == os.fstat(target).st_ino
                expect_errno(errno.EINVAL, lambda: fcntl.ioctl(target, IOCTL_COMMAND))
                for capacity in (1024, 16001, MAX_IOCTL_CAPACITY):
                    assert json.loads(meta_json_ioctl(target, query, capacity=capacity)) == result
                expect_errno(errno.EFBIG, lambda: meta_json_ioctl(target, query, capacity=len(query.encode()) + 1))
            original = json.loads(meta_json_ioctl(fd, query))["bound_inode"]
            os.rename(path, path + ".renamed")
            replacement = os.open(path, os.O_CREAT | os.O_RDWR, 0o600)
            try:
                assert json.loads(meta_json_ioctl(fd, query))["bound_inode"] == original
                assert json.loads(meta_json_ioctl(replacement, query))["bound_inode"] != original
            finally:
                os.close(replacement)
            prefix, suffix = '{"op":"capabilities","extension":"', '"}'
            maximum = prefix + 'x' * (MAX_IOCTL_CAPACITY - 1 - len(prefix) - len(suffix)) + suffix
            assert json.loads(meta_json_ioctl(fd, maximum))["bound_inode"] == original
            raw = bytearray(b'z' * MAX_IOCTL_CAPACITY)
            request = query.encode() + b"\0"
            raw[:len(request)] = request
            fcntl.ioctl(fd, meta_json_ioctl_command(len(raw)), raw, True)
            end = raw.index(0)
            assert json.loads(raw[:end])["bound_inode"] == original
            assert raw[end:] == bytes(MAX_IOCTL_CAPACITY - end)
            expect_errno(errno.EINVAL, lambda: fcntl.ioctl(fd, meta_json_ioctl_command(MAX_IOCTL_CAPACITY), bytearray(MAX_IOCTL_CAPACITY), True))
            expect_errno(errno.EINVAL, lambda: fcntl.ioctl(fd, meta_json_ioctl_command(MAX_IOCTL_CAPACITY), bytearray(b'x' * MAX_IOCTL_CAPACITY), True))
            expect_errno(errno.EINVAL, lambda: meta_json_ioctl(fd, '{'))
            expect_errno(errno.EOPNOTSUPP, lambda: meta_json_ioctl(dirfd, '{"op":"unknown"}'))
        finally:
            os.close(fd)
            os.close(dirfd)
    virtfd = os.open(os.path.join(mountpoint, "3fs-virt"), os.O_RDONLY | os.O_DIRECTORY)
    try:
        expect_errno(errno.EOPNOTSUPP, lambda: meta_json_ioctl(virtfd, query))
    finally:
        os.close(virtfd)


def main(mountpoint, workdir):
    check_bound_ioctl(mountpoint, workdir)
    submit = lambda fd: fcntl.ioctl(fd, IOCTL_COMMAND)
    query = '{"op":"capabilities"}'
    result = json.loads(meta_json(mountpoint, query))
    assert "bound_inode" not in result
    assert result["max_request_bytes"] == MAX_REQUEST
    assert result["max_response_bytes"] == MAX_RESPONSE
    assert {"op": "capabilities", "version": 1, "access": "read"} in result["operations"]
    prefix, suffix = '{"op":"capabilities","extension":"', '"}'
    maximum = prefix + 'x' * (MAX_REQUEST - len(prefix) - len(suffix)) + suffix
    assert json.loads(meta_json(mountpoint, maximum)) == result
    expect_errno(errno.EOPNOTSUPP, lambda: meta_json(mountpoint, '{"op":"unsupported"}'))
    expect_errno(errno.EINVAL, lambda: meta_json(mountpoint, '{'))
    path = os.path.join(mountpoint, "3fs-virt", "meta-json")
    for flags in (os.O_WRONLY, os.O_RDWR | os.O_APPEND, os.O_RDONLY | os.O_APPEND):
        expect_errno(errno.EINVAL, lambda: os.open(path, flags))

    # O_RDONLY opens as a stateless inline control channel usable concurrently on one fd.
    ro = os.open(path, os.O_RDONLY)
    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            responses = list(pool.map(lambda _: json.loads(meta_json_ioctl(ro, query)), range(8)))
        assert all(r == result for r in responses)
        expect_errno(errno.EINVAL, lambda: submit(ro))
        expect_errno(errno.EINVAL, lambda: os.pread(ro, 100, 0))
    finally:
        os.close(ro)

    # O_RDWR handle entering inline mode cannot switch to write/read session mode.
    rw_inline = os.open(path, os.O_RDWR)
    try:
        assert json.loads(meta_json_ioctl(rw_inline, query)) == result
        expect_errno(errno.EINVAL, lambda: os.write(rw_inline, b'x'))
        expect_errno(errno.EINVAL, lambda: submit(rw_inline))
        expect_errno(errno.EINVAL, lambda: os.pread(rw_inline, 100, 0))
    finally:
        os.close(rw_inline)

    fd = os.open(path, os.O_RDWR)
    other = os.open(path, os.O_RDWR)
    duplicate = os.dup(fd)
    try:
        # Ordinary (unaligned, non-O_DIRECT) I/O is forwarded without page cache.
        expect_errno(errno.EINVAL, lambda: os.pread(fd, 100, 0))
        assert os.write(fd, query[:5].encode()) == 5
        # Once switched to write/read session mode, inline ioctl is rejected.
        expect_errno(errno.EINVAL, lambda: meta_json_ioctl(fd, query))
        assert os.write(fd, query[5:].encode()) == len(query) - 5
        bad = b'{"op":"unsupported"}'
        assert os.write(other, bad) == len(bad)
        expect_errno(errno.EOPNOTSUPP, lambda: os.fsync(fd))
        expect_errno(errno.EOPNOTSUPP, lambda: os.fdatasync(fd))
        expect_errno(errno.EINVAL, lambda: os.pread(fd, 100, 0))
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            list(pool.map(submit, (fd, duplicate)))
        assert json.loads(os.pread(fd, MAX_RESPONSE, 0)) == result
        assert os.pread(duplicate, 7, 0) == os.pread(fd, 7, 0)
        submit(duplicate)
        expect_errno(errno.EOPNOTSUPP, lambda: os.fsync(duplicate))
        expect_errno(errno.EPERM, lambda: os.pwrite(fd, b'x', len(query)))
        expect_errno(errno.EOPNOTSUPP, lambda: submit(other))
        expect_errno(errno.EOPNOTSUPP, lambda: submit(other))
    finally:
        os.close(duplicate)
        os.close(fd)
        os.close(other)

    fd = os.open(path, os.O_RDWR)
    try:
        chunk = b'x' * (64 * 1024)
        for offset in range(0, MAX_REQUEST, len(chunk)):
            assert os.pwrite(fd, chunk, offset) == len(chunk)
        expect_errno(errno.EFBIG, lambda: os.pwrite(fd, b'x', MAX_REQUEST))
        # A partial command cannot accidentally execute after a failed write.
        expect_errno(errno.EFBIG, lambda: submit(fd))
    finally:
        os.close(fd)

    fd = os.open(path, os.O_RDWR)
    try:
        assert os.write(fd, b'abandoned command') == len(b'abandoned command')
        # Close must succeed without trying to parse/execute these bytes.
    finally:
        os.close(fd)
    assert json.loads(meta_json(mountpoint, query)) == result


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
