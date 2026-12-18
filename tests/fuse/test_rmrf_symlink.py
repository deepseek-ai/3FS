#!/usr/bin/env python3
"""rm-rf symlink semantics.

- A removed entry is invisible as soon as symlink() returns, even with a cached dentry.
- Direct children of the mount root are rejected with EPERM before the Meta remove RPC.
"""

import argparse
import contextlib
import errno
import os
import uuid


@contextlib.contextmanager
def expect_errno(code):
    try:
        yield
    except OSError as error:
        assert error.errno == code, f"expected errno {code}, got {error}"
    else:
        raise AssertionError(f"operation succeeded, expected errno {code}")


def rmrf(mount, path):
    os.symlink(os.path.realpath(path), os.path.join(mount, "3fs-virt", "rm-rf", uuid.uuid4().hex))


def test_removed_entry_invisible(mount, workdir):
    victim = os.path.join(workdir, f"victim-{uuid.uuid4().hex}")
    os.makedirs(os.path.join(victim, "child"))
    os.stat(os.path.join(victim, "child"))  # cache positive dentries for both names
    rmrf(mount, victim)
    with expect_errno(errno.ENOENT):
        os.stat(victim)
    with expect_errno(errno.ENOENT):
        os.stat(os.path.join(victim, "child"))


def test_top_level_rejected(mount):
    # A missing name distinguishes the up-front rejection from meta's ENOENT.
    with expect_errno(errno.EPERM):
        rmrf(mount, os.path.join(mount, f"rmrf-top-level-missing-{uuid.uuid4().hex}"))

    top = os.path.join(mount, f"rmrf-top-level-{uuid.uuid4().hex}")
    try:
        os.mkdir(top)
    except PermissionError:
        print("skip existing top-level entry: mount root is not writable", flush=True)
        return
    try:
        with expect_errno(errno.EPERM):
            rmrf(mount, top)
        assert os.path.isdir(top)
    finally:
        os.rmdir(top)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mount")
    args = parser.parse_args()
    mount = os.path.realpath(args.mount)
    workdir = os.path.join(mount, "test", f"rmrf-symlink-{uuid.uuid4().hex}")
    os.makedirs(workdir)
    try:
        test_removed_entry_invisible(mount, workdir)
        test_top_level_rejected(mount)
    finally:
        os.rmdir(workdir)
    print("rm-rf symlink test passed", flush=True)


if __name__ == "__main__":
    main()
