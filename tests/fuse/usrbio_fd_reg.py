#!/usr/bin/env python3
"""usrbio registration by file descriptor (iov_fd_register).

Usage: python3 usrbio_fd_reg.py <work_dir_on_fd_mount> <fd_mount_b> <legacy_mount>

<work_dir_on_fd_mount> lies on a mount whose daemon runs with
iov_fd_register=true, <fd_mount_b> is a second such mount, <legacy_mount> keeps
the default (false). The work directory must exist on all three mounts (same
path below each mount point); the script only creates files in it.

Checks, in order:
  1. 3fs-virt/iovs/features reports the switch of each daemon
  2. on the fd mount, iovs and io rings register as 'fd:<n>' / 'fd:<n>,<m>',
     do real IO, and this process maps nothing from /dev/shm
  3. an fd iov shares to another fd mount (real IO through it), and is refused
     with EOPNOTSUPP by a legacy mount
  4. the daemon's contract for hand-made registrations: malformed targets are
     EINVAL, unusable descriptors are EOPNOTSUPP (the library then falls back)
  5. HF3FS_USRBIO_FD_REG=0 and the legacy mount keep /dev/shm paths
  6. a non-dumpable process: either the daemon may still open its descriptors
     (it is privileged) or the library falls back to /dev/shm; IO works both ways

Exit code 0 means PASS.
"""

import ctypes
import errno
import os
import re
import subprocess
import sys
import uuid

import hf3fs_fuse.io as h3io
import hf3fs_py_fuse_io as h3fio

IO_SIZE = 1 << 20
IOR_ENTRIES = 8
FD_TARGET = re.compile(r'^fd:\d+$')
FD_RING_TARGET = re.compile(r'^fd:\d+,\d+$')


def fail(message):
    print('usrbio fd registration: FAIL: {}'.format(message), file=sys.stderr)
    raise SystemExit(1)


def iovs_dir(mount):
    return os.path.join(mount, '3fs-virt', 'iovs')


def mapped(pattern):
    """mappings of this process whose file matches `pattern`"""
    with open('/proc/self/maps') as maps:
        return [line.split(None, 5)[5].strip() for line in maps if len(line.split(None, 5)) == 6 and pattern in line]


def ring_targets(mount):
    """targets of the io ring registrations visible to this uid on `mount`"""
    targets = []
    for name in os.listdir(iovs_dir(mount)):
        if re.search(r'\.[rw]-?\d+\.t', name):
            try:
                targets.append(os.readlink(os.path.join(iovs_dir(mount), name)))
            except FileNotFoundError:
                pass  # a ring of an exiting process
    return targets


def memfd_create(name):
    # os.memfd_create() is missing when Python was built against an old glibc
    if hasattr(os, 'memfd_create'):
        return os.memfd_create(name, os.MFD_CLOEXEC)
    MFD_CLOEXEC = 1
    libc = ctypes.CDLL(None, use_errno=True)
    fd = libc.memfd_create(name.encode(), MFD_CLOEXEC)
    if fd < 0:
        raise OSError(ctypes.get_errno(), 'memfd_create failed')
    return fd


def drop_cache_read(path, length):
    fd = os.open(path, os.O_RDONLY)
    try:
        os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
        data = b''
        while len(data) < length:
            chunk = os.pread(fd, length - len(data), len(data))
            if not chunk:
                fail('short POSIX read of {}: {} of {} bytes'.format(path, len(data), length))
            data += chunk
        return data
    finally:
        os.close(fd)


def usrbio_write(mount, iov, path):
    """write IO_SIZE bytes of `iov` to `path` through a write ring on `mount`"""
    ior = h3io.make_ioring(mount, IOR_ENTRIES, False)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
    try:
        h3io.register_fd(fd, h3fio.HF3FS_REG_FD_NO_DUPFD)
        try:
            ior.prepare(iov, False, fd, 0)
            results = ior.submit().wait(min_results=1)
            if h3io.force_fsync(fd) != 0:
                fail('force_fsync({}) failed'.format(path))
        finally:
            h3io.deregister_fd(fd)
    finally:
        os.close(fd)
    if len(results) != 1 or results[0].result != IO_SIZE:
        fail('usrbio write of {} returned {}'.format(path, [r.result for r in results]))


def usrbio_read(mount, iov, path):
    ior = h3io.make_ioring(mount, IOR_ENTRIES, True)
    fd = os.open(path, os.O_RDONLY)
    try:
        h3io.register_fd(fd, h3fio.HF3FS_REG_FD_NO_DUPFD)
        try:
            ior.prepare(iov, True, fd, 0)
            results = ior.submit().wait(min_results=1)
        finally:
            h3io.deregister_fd(fd)
    finally:
        os.close(fd)
    if len(results) != 1 or results[0].result != IO_SIZE:
        fail('usrbio read of {} returned {}'.format(path, [r.result for r in results]))


def round_trip(mount, work_dir, name):
    """owner iovec on `mount`: usrbio write, POSIX check, usrbio read back.
    returns the iovec's registration target"""
    pattern = os.urandom(IO_SIZE)
    path = os.path.join(work_dir, name)
    iov = h3io.make_owner_iovec(mount, IO_SIZE)
    try:
        target = os.readlink(os.path.join(iovs_dir(mount), iov.id))
        view = memoryview(iov[:])
        view[:] = pattern
        usrbio_write(mount, iov[:], path)
        if drop_cache_read(path, IO_SIZE) != pattern:
            fail('{}: POSIX read does not match the usrbio write'.format(path))
        view[:] = bytes(IO_SIZE)
        usrbio_read(mount, iov[:], path)
        if bytes(iov[:]) != pattern:
            fail('{}: usrbio read back wrong data'.format(path))
        del view
    finally:
        iov.destroy()
    return target


def expect_symlink_error(target, link, want, what):
    try:
        os.symlink(target, link)
    except OSError as e:
        if e.errno != want:
            fail('{}: registering {} failed with {}, want {}'.format(what, target, errno.errorcode.get(
                e.errno, e.errno), errno.errorcode[want]))
        return
    os.unlink(link)
    fail('{}: registering {} succeeded, want {}'.format(what, target, errno.errorcode[want]))


def check_daemon_contract(fd_mount, legacy_mount):
    key = str(uuid.uuid4())
    ring_key = '{}.r0.t0'.format(uuid.uuid4())
    mem = memfd_create('usrbio-fd-reg-test')
    rd, wr = os.pipe()
    try:
        os.ftruncate(mem, h3fio.ioring.size_for_entries(IOR_ENTRIES))
        link = os.path.join(iovs_dir(fd_mount), key)
        ring_link = os.path.join(iovs_dir(fd_mount), ring_key)
        for bad in ('fd:', 'fd:x', 'fd:-1', 'fd:{},'.format(mem)):
            expect_symlink_error(bad, link, errno.EINVAL, 'malformed target')
        # an io ring needs a doorbell, a data iov takes none
        expect_symlink_error('fd:{}'.format(mem), ring_link, errno.EINVAL, 'ring without doorbell')
        expect_symlink_error('fd:{},{}'.format(mem, rd), link, errno.EINVAL, 'iov with doorbell')
        # descriptors the daemon must not use: the library falls back on these
        expect_symlink_error('fd:{}'.format(rd), link, errno.EOPNOTSUPP, 'pipe as memory')
        expect_symlink_error('fd:{},{}'.format(mem, mem), ring_link, errno.EOPNOTSUPP, 'memfd as doorbell')
        expect_symlink_error('fd:999999', link, errno.EOPNOTSUPP, 'closed descriptor')
        expect_symlink_error('fd:{}'.format(mem), os.path.join(iovs_dir(legacy_mount), key), errno.EOPNOTSUPP,
                             'switch off')
        # and a well-formed one registers
        os.symlink('fd:{}'.format(mem), link)
        if os.readlink(link) != 'fd:{}'.format(mem):
            fail('registration {} reads back as {}'.format(link, os.readlink(link)))
        os.unlink(link)
    finally:
        for fd in (mem, rd, wr):
            os.close(fd)


def child(mode, mount, work_dir):
    """the parts that need a fresh process: the protocol is chosen once per
    process and mount"""
    if mode == 'nondumpable':
        PR_SET_DUMPABLE = 4
        if ctypes.CDLL(None, use_errno=True).prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) != 0:
            fail('prctl(PR_SET_DUMPABLE) failed')
    target = round_trip(mount, work_dir, 'child-{}.bin'.format(mode))
    if target.startswith('/dev/shm/') == (not mapped('/dev/shm/')):
        fail('{}: registered as {!r} but /dev/shm mappings are {}'.format(mode, target, mapped('/dev/shm/')))
    print(target)


def run_child(mode, mount, work_dir, env=None):
    out = subprocess.run([sys.executable, __file__, '--child', mode, mount, work_dir],
                         env=env,
                         stdout=subprocess.PIPE,
                         universal_newlines=True)
    if out.returncode != 0:
        fail('child {} failed'.format(mode))
    return out.stdout.strip().splitlines()[-1]


def main():
    if len(sys.argv) == 5 and sys.argv[1] == '--child':
        child(sys.argv[2], sys.argv[3], sys.argv[4])
        return
    if len(sys.argv) != 4:
        fail('usage: python3 usrbio_fd_reg.py <work_dir_on_fd_mount> <fd_mount_b> <legacy_mount>')
    work_dir = os.path.abspath(sys.argv[1])
    fd_mount = h3io.extract_mount_point(work_dir)
    fd_mount_b = sys.argv[2].rstrip('/')
    legacy_mount = sys.argv[3].rstrip('/')
    rel = os.path.relpath(work_dir, fd_mount)
    work_dir_b = os.path.join(fd_mount_b, rel)
    work_dir_legacy = os.path.join(legacy_mount, rel)

    # 1. capability
    for mount, want in ((fd_mount, 'fd-reg'), (fd_mount_b, 'fd-reg'), (legacy_mount, 'none')):
        got = os.readlink(os.path.join(iovs_dir(mount), 'features'))
        if got != want:
            fail('{} reports features {!r}, want {!r}'.format(mount, got, want))

    # 2. registration by fd and real IO. this process has used no other mount
    #    yet, so it must map nothing from /dev/shm: neither buffers nor the
    #    submit semaphore of the old protocol. a ring held across the round
    #    trip makes the round trip's rings share its doorbell
    held = h3io.make_ioring(fd_mount, IOR_ENTRIES, True)
    target = round_trip(fd_mount, work_dir, 'fd.bin')
    if not FD_TARGET.match(target):
        fail('iovec on the fd mount registered as {!r}, want fd:<n>'.format(target))
    iov = h3io.make_owner_iovec(fd_mount, IO_SIZE)
    ior = h3io.make_ioring(fd_mount, IOR_ENTRIES, False)
    rings = [t for t in ring_targets(fd_mount) if FD_RING_TARGET.match(t)]
    if len(rings) < 2:
        fail('io rings on the fd mount are not registered as fd:<n>,<m>: {}'.format(ring_targets(fd_mount)))
    if len({t.split(',')[1] for t in rings}) != 1:
        fail('io rings of one process and mount name different doorbells: {}'.format(rings))
    if mapped('/dev/shm/'):
        fail('the process maps /dev/shm files: {}'.format(mapped('/dev/shm/')))
    if len(mapped('/memfd:hf3fs-iov-')) < 3:
        fail('the iovec and the io rings are not memfd mappings: {}'.format(mapped('memfd:')))
    del ior, held
    iov.destroy()

    # 3. sharing an fd iovec
    pattern = os.urandom(IO_SIZE)
    iov = h3io.make_owner_iovec(fd_mount, IO_SIZE)
    try:
        memoryview(iov[:])[:] = pattern
        shared = h3fio.iovshare(iov.iov, fd_mount_b)
        try:
            share_target = os.readlink(os.path.join(iovs_dir(fd_mount_b), iov.id + '.s'))
            if not FD_TARGET.match(share_target):
                fail('share registration points at {!r}, want fd:<n>'.format(share_target))
            path_b = os.path.join(work_dir_b, 'shared.bin')
            usrbio_write(fd_mount_b, shared[:], path_b)
            if drop_cache_read(path_b, IO_SIZE) != pattern:
                fail('write through the shared fd iovec does not match')
        finally:
            h3fio.iovunshare(shared, fd_mount_b)
        try:
            h3fio.iovshare(iov.iov, legacy_mount)
            fail('sharing an fd iovec to a legacy mount succeeded')
        except OSError as e:
            if e.errno != errno.EOPNOTSUPP:
                fail('sharing an fd iovec to a legacy mount failed with {}, want EOPNOTSUPP'.format(e))
    finally:
        iov.destroy()

    # 4. the daemon's side of the protocol
    check_daemon_contract(fd_mount, legacy_mount)

    # 5. the legacy protocol
    target = run_child('legacy-env', fd_mount, work_dir, env=dict(os.environ, HF3FS_USRBIO_FD_REG='0'))
    if not target.startswith('/dev/shm/'):
        fail('HF3FS_USRBIO_FD_REG=0 registered as {!r}, want a /dev/shm path'.format(target))
    target = run_child('legacy-mount', legacy_mount, work_dir_legacy)
    if not target.startswith('/dev/shm/'):
        fail('the legacy mount registered as {!r}, want a /dev/shm path'.format(target))

    # 6. fallback when the daemon cannot open this process's descriptors
    target = run_child('nondumpable', fd_mount, work_dir)
    if FD_TARGET.match(target):
        print('non-dumpable process: the daemon may open its descriptors, registered by fd')
    elif target.startswith('/dev/shm/'):
        print('non-dumpable process: the daemon turned down fd registration, fell back to /dev/shm')
    else:
        fail('non-dumpable process registered as {!r}'.format(target))

    print('usrbio fd registration: PASS')


if __name__ == '__main__':
    main()
