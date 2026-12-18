#!/usr/bin/env python3
"""Real-I/O test for the Python iovshare binding.

Usage: python3 iovshare.py <work_dir_on_hf3fs> <mountB>

The work directory is created by the harness; this script only creates test
files inside it and never creates or removes directories itself (run.sh wipes
the whole test tree after the run).

The test keeps one owner iovec created on mount A, fills it from a POSIX-written
file through an io ring on A, shares the same buffer to mount B, writes it to a
file on B through an io ring on B, and verifies the bytes with a POSIX read.
It then unshares, checks that only the '.s' registration disappeared and that the
owner registration/shm are still there, and writes a fresh pattern through the
owner iovec to a new file on A to prove the owner buffer still does I/O.

Exit code 0 means PASS.
"""

import os
import sys

import hf3fs_fuse.io as h3io
import hf3fs_py_fuse_io as h3fio

IO_SIZE = 1 << 20
IOR_ENTRIES = 8
IOV_BLOCK_SIZE = 0  # iovcreate() default; part of the registration key
FILE_A = 'fileA.bin'
FILE_B = 'fileB.bin'
FILE_C = 'fileC.bin'


def fail(message):
    print('iovshare python: FAIL: {}'.format(message), file=sys.stderr)
    raise SystemExit(1)


def iovs_dir(mount):
    return os.path.join(mount, '3fs-virt', 'iovs')


def iov_link_name(id_hex, block_size=IOV_BLOCK_SIZE):
    return id_hex + ('.b{}'.format(block_size) if block_size else '')


def write_all(fd, data):
    off = 0
    while off < len(data):
        n = os.write(fd, data[off:])
        if n <= 0:
            fail('short POSIX write: wrote {} of {} bytes'.format(off, len(data)))
        off += n


def read_all(fd, length):
    # usrbio writes bypass the kernel page cache, so drop pages cached by an
    # earlier POSIX access before verifying; never let a stale page produce a
    # false pass.
    try:
        os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
    except (AttributeError, OSError):
        # os.posix_fadvise is Python 3.3+ and a file written only through usrbio
        # has no previously cached page to drop.
        pass
    chunks = []
    off = 0
    while off < length:
        chunk = os.pread(fd, length - off, off)
        if not chunk:
            fail('short POSIX read: got {} of {} bytes'.format(off, length))
        chunks.append(chunk)
        off += len(chunk)
    return b''.join(chunks)


def usrbio_transfer(ior, iov, read, path, flags, force_fsync=False):
    """Run one io-ring read/write of IO_SIZE bytes and check its completion."""
    fd = os.open(path, flags, 0o644)
    registered = False
    try:
        h3io.register_fd(fd, h3fio.HF3FS_REG_FD_NO_DUPFD)
        registered = True
        ior.prepare(iov, read, fd, 0)
        results = ior.submit().wait(min_results=1)
        if force_fsync:
            # a usrbio write does not go through the kernel, so make the daemon
            # publish the new length and invalidate the inode before POSIX reads
            if h3io.force_fsync(fd) != 0:
                fail('force_fsync({}) failed'.format(path))
    finally:
        if registered:
            h3io.deregister_fd(fd)
        os.close(fd)

    if len(results) != 1:
        fail('io ring on {} returned {} results, want 1'.format(path, len(results)))
    if results[0].result != IO_SIZE:
        fail('io ring on {} returned {}, want {}'.format(path, results[0].result, IO_SIZE))
    return results[0]


def main():
    if len(sys.argv) != 3:
        fail('usage: python3 iovshare.py <work_dir_on_hf3fs> <mountB>')
    work_dir = sys.argv[1]
    mount_b = sys.argv[2].rstrip('/') or '/'
    mount_a = h3io.extract_mount_point(work_dir)
    if not mount_a:
        fail('cannot extract the hf3fs mount point from {}'.format(work_dir))
    if mount_a == mount_b:
        fail('the work directory and mountB must be on different mounts')

    # fileA/fileC go through mount A, fileB must go through mount B: the io
    # ring on B resolves the file by inode through the B daemon, and a file
    # opened through mount A is not necessarily loaded in the B daemon's inode
    # table (the result would be -EBADF).
    rel_work_dir = os.path.relpath(work_dir, mount_a)
    work_dir_b = os.path.join(mount_b, rel_work_dir)
    if not os.path.isdir(work_dir_b):
        fail('work directory {} on mountB does not exist'.format(work_dir_b))
    file_a = os.path.join(work_dir, FILE_A)
    file_b = os.path.join(work_dir_b, FILE_B)
    file_c = os.path.join(work_dir, FILE_C)

    iov = None
    shared = None
    shared_link = None
    ior_a = None
    ior_b = None
    ior_w_a = None

    try:
        pattern = os.urandom(IO_SIZE)

        # 1. write the pattern to mount A through POSIX. fsync flushes the
        #    daemon-side write buffer, so the following usrbio read (which
        #    bypasses the page cache) is guaranteed to see it.
        fd = os.open(file_a, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
        try:
            write_all(fd, pattern)
            os.fsync(fd)
        finally:
            os.close(fd)

        # 2. owner iovec on mount A, read fileA into it through an A io ring
        iov = h3io.make_owner_iovec(mount_a, IO_SIZE, IOV_BLOCK_SIZE)
        ior_a = h3io.make_ioring(mount_a, IOR_ENTRIES, True)
        usrbio_transfer(ior_a, iov[:], True, file_a, os.O_RDONLY)
        if bytes(iov[:]) != pattern:
            fail('usrbio read on mount A returned wrong data')

        # the registration keys are built from the iovec uuid (and block size)
        # instead of diffing the directory: '<uuid>[.b<size>]' is the owner
        # registration on A, '<uuid>[.b<size>].s' the share registration on B.
        owner_link = os.path.join(iovs_dir(mount_a), iov_link_name(iov.id))
        shared_link = os.path.join(iovs_dir(mount_b), iov_link_name(iov.id) + '.s')
        owner_target = os.readlink(owner_link)

        # 3. share the same shm to mount B. The new registration must be the
        #    '<uuid>[.b<size>].s' link, and it must point at the owner's /dev/shm
        #    file. The precise key above is authoritative: the FUSE daemon's
        #    readdir cache can be stale, readlink cannot.
        shared = h3fio.iovshare(iov.iov, mount_b)
        target = os.readlink(shared_link)
        if not target.startswith('/dev/shm/'):
            fail('share registration {} points at {}, want a /dev/shm path'.format(
                shared_link, target))
        if not os.path.exists(target):
            fail('share registration {} points at missing shm {}'.format(shared_link, target))
        if target != owner_target:
            fail('share registration {} points at {}, owner registration {} points at {}'.format(
                shared_link, target, owner_link, owner_target))

        # 4. write the shared buffer to fileB through a B io ring
        ior_b = h3io.make_ioring(mount_b, IOR_ENTRIES, False)
        usrbio_transfer(ior_b, shared[:], False, file_b,
                        os.O_WRONLY | os.O_CREAT | os.O_TRUNC, force_fsync=True)

        # 5. verify fileB through POSIX
        fd = os.open(file_b, os.O_RDONLY)
        try:
            data = read_all(fd, IO_SIZE)
        finally:
            os.close(fd)
        if data != pattern:
            fail('POSIX read of fileB does not match the shared-buffer write')

        # 6. unshare: the share registration is gone, the owner registration and
        #    its shm survive
        h3fio.iovunshare(shared, mount_b)
        shared = None
        if os.path.lexists(shared_link):
            fail('share registration {} still exists after iovunshare'.format(shared_link))
        try:
            os.lstat(owner_link)
        except FileNotFoundError:
            fail('owner registration {} disappeared after iovunshare'.format(owner_link))
        if not os.path.islink(owner_link):
            fail('owner registration {} is not a symlink'.format(owner_link))
        owner_shm = os.readlink(owner_link)
        if not os.path.exists(owner_shm):
            fail('owner shm {} is missing after iovunshare'.format(owner_shm))

        # 7. the owner iovec still works on mount A after unshare. Fill it with a
        #    new pattern (different from fileA's content) so a stale buffer cannot
        #    make the check pass, then write it to fileC through a write ring on A
        #    and read fileC back with POSIX.
        new_pattern = bytes((byte + 1) & 0xFF for byte in pattern)
        owner_view = memoryview(iov[:])
        owner_view[:] = new_pattern
        del owner_view
        ior_w_a = h3io.make_ioring(mount_a, IOR_ENTRIES, False)
        usrbio_transfer(ior_w_a, iov[:], False, file_c,
                        os.O_WRONLY | os.O_CREAT | os.O_TRUNC, force_fsync=True)
        ior_w_a = None
        fd = os.open(file_c, os.O_RDONLY)
        try:
            data = read_all(fd, IO_SIZE)
        finally:
            os.close(fd)
        if data != new_pattern:
            fail('POSIX read of fileC does not match the owner-buffer write after iovunshare')

        # 8. release the owner iovec: iovdestroy() must remove the owner
        #    registration/shm without a double free
        ior_a = None
        ior_b = None
        ior_w_a = None
        iov.destroy()
        iov = None

        print('iovshare python: PASS')
    except OSError as error:
        fail('{} (errno {})'.format(error, error.errno))
    finally:
        if shared is not None:
            try:
                h3fio.iovunshare(shared, mount_b)
            except OSError as error:
                print('iovshare python: cleanup: iovunshare failed: {}'.format(error),
                      file=sys.stderr)
        # rings must die before the owner iovec: a ring slot may still hold a
        # slice of it
        ior_a = None
        ior_b = None
        ior_w_a = None
        if iov is not None:
            try:
                iov.destroy()
            except Exception as error:  # keep the original failure visible
                print('iovshare python: cleanup: iovdestroy failed: {}'.format(error),
                      file=sys.stderr)


if __name__ == '__main__':
    main()
