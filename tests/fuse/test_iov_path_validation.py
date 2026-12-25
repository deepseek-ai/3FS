#!/usr/bin/env python3
"""Path-based iov registration must stay on the shared-memory filesystems.

Usage: python3 test_iov_path_validation.py <mount_point> <work_dir_on_hf3fs>

Hand-made registrations (a symlink under 3fs-virt/iovs naming a host file)
are the legacy /dev/shm protocol: the daemon maps the named file with its
own credentials and unlinks it when the registering process goes away.
That must be confined to files the caller may own anyway: a regular file
on tmpfs or hugetlbfs, owned by the caller (a shared '.s' registration
may name the owner's file instead). In particular a file on an ordinary
filesystem -- here, a file on the 3FS mount itself -- must be rejected
and must survive the daemon's cleanup sweep.

Checks, in order:
  1. a file on the 3FS mount cannot be registered, and survives a listing
     of 3fs-virt/iovs (which makes the daemon sweep this process's iovs)
  2. a symlink in /dev/shm pointing at that file cannot be registered
  3. a caller-owned /dev/shm file still registers, and the sweep still
     removes it (and its registration) afterwards
  4. a missing path and an empty /dev/shm file are rejected
  5. as root: a /dev/shm file owned by another uid is rejected unless the
     registration is shared ('.s')

Exit code 0 means PASS.
"""

import errno
import os
import sys
import time
import uuid

PAYLOAD = b'HOST_FILE_DATA' + b'\x00' * (4096 - 14)


def fail(message):
    print('iov path validation: FAIL: {}'.format(message), file=sys.stderr)
    raise SystemExit(1)


def iovs_dir(mount):
    return os.path.join(mount, '3fs-virt', 'iovs')


def trigger_sweep(mount):
    # listing the iovs directory opens and releases a dir handle; releasing
    # the last one makes the daemon sweep this process's registrations
    os.listdir(iovs_dir(mount))
    time.sleep(0.35)  # RELEASEDIR is delivered asynchronously


def expect_rejected(mount, target, key, what):
    link = os.path.join(iovs_dir(mount), key)
    try:
        os.symlink(target, link)
    except OSError as e:
        if e.errno != errno.EINVAL:
            fail('{}: registering {} failed with {}, want EINVAL'.format(
                what, target, errno.errorcode.get(e.errno, e.errno)))
        return
    try:
        os.unlink(link)
    except OSError:
        pass
    fail('{}: registering {} succeeded, want EINVAL'.format(what, target))


def write_file(path, data):
    with open(path, 'wb') as f:
        f.write(data)


def check_intact(path, what):
    try:
        with open(path, 'rb') as f:
            data = f.read()
    except OSError as e:
        fail('{}: {} cannot be read after the sweep: {}'.format(what, path, e))
    if data != PAYLOAD:
        fail('{}: {} changed after the sweep'.format(what, path))


def wait_gone(path, what):
    for _ in range(20):
        if not os.path.lexists(path):
            return
        time.sleep(0.1)
    fail('{}: {} still exists after the sweep'.format(what, path))


def main():
    if len(sys.argv) != 3:
        fail('usage: python3 test_iov_path_validation.py <mount_point> <work_dir_on_hf3fs>')
    mount = sys.argv[1].rstrip('/') or '/'
    work_dir = sys.argv[2]

    # 1. a file on an ordinary filesystem (the 3FS mount itself): the daemon
    # must not map it, and the sweep must not unlink it
    victim = os.path.join(work_dir, 'victim-{}'.format(uuid.uuid4()))
    write_file(victim, PAYLOAD)
    expect_rejected(mount, victim, str(uuid.uuid4()), 'file on the 3FS mount')
    trigger_sweep(mount)
    check_intact(victim, 'file on the 3FS mount')

    # 2. the same file named through a symlink in /dev/shm
    shm_link = '/dev/shm/hf3fs-iov-test-link-{}'.format(uuid.uuid4())
    os.symlink(victim, shm_link)
    try:
        expect_rejected(mount, shm_link, str(uuid.uuid4()), 'symlink to a non-shm file')
        trigger_sweep(mount)
        check_intact(victim, 'symlink to a non-shm file')
    finally:
        os.unlink(shm_link)

    # 3. the legacy protocol still works for a caller-owned /dev/shm file,
    # and the sweep still cleans it up when the owner goes away
    shm_file = '/dev/shm/hf3fs-iov-test-{}'.format(uuid.uuid4())
    write_file(shm_file, PAYLOAD * 256)
    key = str(uuid.uuid4())
    link = os.path.join(iovs_dir(mount), key)
    try:
        os.symlink(shm_file, link)
    except OSError as e:
        fail('own /dev/shm file: registering {} failed with {}'.format(
            shm_file, errno.errorcode.get(e.errno, e.errno)))
    target = os.readlink(link)
    if not target.startswith('/dev/shm/'):
        fail('own /dev/shm file: registration {} reads back as {!r}'.format(link, target))
    trigger_sweep(mount)
    wait_gone(link, 'own /dev/shm file: registration')
    wait_gone(shm_file, 'own /dev/shm file')

    # 4. a missing path and an empty shm file are rejected
    expect_rejected(mount, shm_file, str(uuid.uuid4()), 'missing shm file')
    empty = '/dev/shm/hf3fs-iov-test-empty-{}'.format(uuid.uuid4())
    write_file(empty, b'')
    try:
        expect_rejected(mount, empty, str(uuid.uuid4()), 'empty shm file')
    finally:
        os.unlink(empty)

    # 5. another user's shm file: rejected unless shared. Only a root-run
    # test can create a file owned by a different uid.
    if os.geteuid() == 0:
        other = '/dev/shm/hf3fs-iov-test-other-{}'.format(uuid.uuid4())
        write_file(other, PAYLOAD)
        os.chown(other, 65534, 65534)
        try:
            expect_rejected(mount, other, str(uuid.uuid4()), "another user's shm file")
            shared_link = os.path.join(iovs_dir(mount), '{}.s'.format(uuid.uuid4()))
            try:
                os.symlink(other, shared_link)
            except OSError as e:
                fail("another user's shm file: shared registration failed with {}".format(
                    errno.errorcode.get(e.errno, e.errno)))
            os.unlink(shared_link)
        finally:
            os.unlink(other)
    else:
        print("SKIP: another user's shm file checks need root to chown the file")

    os.unlink(victim)
    print('iov path validation: PASS')


if __name__ == '__main__':
    main()
