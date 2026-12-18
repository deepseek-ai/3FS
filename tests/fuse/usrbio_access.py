#!/usr/bin/env python3
"""usrbio access check (usrbio_enforce_access).

Usage: python3 usrbio_access.py <work_dir_on_enforcing_mount> <default_mount>

An io ring names the file of an IO by inode id. The daemon of
<work_dir_on_enforcing_mount> runs with usrbio_enforce_access=true and fails the
IOs on a file the ring's user does not hold open in a mode that allows them;
the daemon of <default_mount> runs with usrbio_enforce_access=false and only
reports them.
The work directory must exist on both mounts (same path below each mount
point); the script only creates files in it.

The library keeps preparing IOs with the inode of a registered fd after the fd
is closed, which is how this script submits IOs on a file it no longer holds
open.

Exit code 0 means PASS.
"""

import errno
import multiprocessing.shared_memory
import os
import sys
import time
import uuid

import hf3fs_fuse.io as h3io

IO_SIZE = 1 << 20
NO_DUPFD = 1  # HF3FS_REG_FD_NO_DUPFD: closing the fd then releases the file


def fail(message):
    print('usrbio access: FAIL: {}'.format(message), file=sys.stderr)
    raise SystemExit(1)


def check(work_dir, enforced):
    mount = h3io.extract_mount_point(work_dir)
    shm = multiprocessing.shared_memory.SharedMemory(size=IO_SIZE, create=True)
    iov = h3io.make_iovec(shm, mount, 0, -1)
    shm.unlink()
    rings = {True: h3io.make_ioring(mount, 8, True, 0), False: h3io.make_ioring(mount, 8, False, 0)}

    def io(read, fd):
        rings[read].prepare(iov[:], read, fd, 0)
        return rings[read].submit().wait(min_results=1)[0].result

    def expect(what, read, fd, want):
        # the daemon learns of a close by an asynchronous RELEASE
        deadline = time.time() + 10
        while True:
            got = io(read, fd)
            if got == want:
                return
            if time.time() > deadline:
                fail('{} on {}: result {}, want {}'.format(what, mount, got, want))
            time.sleep(0.1)

    path = os.path.join(work_dir, 'file-{}'.format(uuid.uuid4().hex))
    with open(path, 'wb') as f:
        f.write(bytes(IO_SIZE))
    wfd = os.open(path, os.O_WRONLY)
    h3io.register_fd(wfd, NO_DUPFD)
    rfd = os.open(path, os.O_RDONLY)
    h3io.register_fd(rfd, NO_DUPFD)
    expect('write of a file open for writing', False, wfd, IO_SIZE)
    expect('read of a file open for reading', True, rfd, IO_SIZE)

    denied = -errno.EPERM if enforced else IO_SIZE
    os.close(wfd)
    if not enforced:
        time.sleep(1)
    expect('write of a file only open for reading', False, wfd, denied)
    expect('read of a file open for reading', True, rfd, IO_SIZE)

    os.close(rfd)
    if not enforced:
        time.sleep(1)
    expect('read of a file not open', True, rfd, denied)
    expect('write of a file not open', False, wfd, denied)

    # opening the file again allows its IOs again
    fd = os.open(path, os.O_RDWR)
    expect('read of a file open again', True, rfd, IO_SIZE)
    expect('write of a file open again', False, wfd, IO_SIZE)

    h3io.deregister_fd(wfd)
    h3io.deregister_fd(rfd)
    os.close(fd)
    os.unlink(path)


def main():
    if len(sys.argv) != 3:
        fail('usage: python3 usrbio_access.py <work_dir_on_enforcing_mount> <default_mount>')
    work_dir = os.path.abspath(sys.argv[1])
    enforcing_mount = h3io.extract_mount_point(work_dir)
    default_dir = os.path.join(sys.argv[2], os.path.relpath(work_dir, enforcing_mount))

    check(work_dir, True)
    check(default_dir, False)
    print('usrbio access: PASS')


if __name__ == '__main__':
    main()
