#!/usr/bin/env python3

import argparse
import errno
import fcntl
import os
import struct
import time


HF3FS_IOC_RECURSIVE_RM = (2 << 30) | (4 << 16) | (ord("h") << 8) | 10


def wait_path(path, timeout=10):
    deadline = time.monotonic() + timeout
    while not os.path.isdir(path):
        if time.monotonic() >= deadline:
            raise RuntimeError(f"path did not appear: {path}")
        time.sleep(0.1)


def get_conf(mount, key):
    path = os.path.join(mount, "3fs-virt", "get-conf", key)
    wait_path(os.path.dirname(path))
    return os.readlink(path)


def set_conf(mount, key, value):
    conf_dir = os.path.join(mount, "3fs-virt", "set-conf")
    wait_path(conf_dir)
    os.symlink(value, os.path.join(conf_dir, key))
    deadline = time.monotonic() + 10
    while get_conf(mount, key) != value:
        if time.monotonic() >= deadline:
            raise RuntimeError(f"config did not update: {key}={value}")
        time.sleep(0.1)


def expect_erofs(fn, description):
    try:
        fn()
    except OSError as error:
        if error.errno != errno.EROFS:
            raise AssertionError(f"{description}: expected EROFS, got errno {error.errno}") from error
    else:
        raise AssertionError(f"{description}: expected EROFS")


def run(mount, pending_buffer):
    test_root = os.path.join(mount, "test", f"runtime-readonly-{os.getpid()}")
    os.makedirs(test_root)
    file_path = os.path.join(test_root, "file")
    directory = os.path.join(test_root, "dir")
    os.mkdir(directory)
    with open(file_path, "wb") as file:
        file.write(b"seed")

    old_readonly = get_conf(mount, "usr.readonly")
    old_flush_on_stat = get_conf(mount, "usr.flush_on_stat")
    old_periodic_sync = get_conf(mount, "sys.periodic_sync.enable")
    fd = None
    try:
        set_conf(mount, "usr.flush_on_stat", "false")
        set_conf(mount, "sys.periodic_sync.enable", "false")

        if pending_buffer:
            fd = os.open(file_path, os.O_RDWR | os.O_TRUNC)
            os.write(fd, b"written-before-readonly")

        set_conf(mount, "usr.readonly", "true")
        assert get_conf(mount, "usr.readonly") == "true"

        expect_erofs(lambda: os.mkdir(os.path.join(test_root, "blocked")), "mkdir")
        expect_erofs(lambda: os.open(file_path, os.O_WRONLY), "open for write")
        expect_erofs(lambda: os.chmod(file_path, 0o600), "chmod")
        expect_erofs(lambda: os.truncate(file_path, 0), "truncate")
        expect_erofs(lambda: os.unlink(file_path), "unlink")
        if hasattr(os, "setxattr"):
            expect_erofs(lambda: os.setxattr(directory, "hf3fs.lock", b"try_lock"), "setxattr")

        dir_fd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
        try:
            expect_erofs(
                lambda: fcntl.ioctl(dir_fd, HF3FS_IOC_RECURSIVE_RM, struct.pack("I", 0)),
                "recursive-rm ioctl",
            )
        finally:
            os.close(dir_fd)

        if fd is not None:
            expect_erofs(lambda: os.fsync(fd), "fsync buffered write")

        set_conf(mount, "usr.readonly", "false")
        if fd is not None:
            os.fsync(fd)
            os.close(fd)
            fd = None
            with open(file_path, "rb") as file:
                assert file.read() == b"written-before-readonly"
    finally:
        if fd is not None:
            try:
                os.close(fd)
            except OSError:
                pass
        set_conf(mount, "usr.readonly", old_readonly)
        set_conf(mount, "usr.flush_on_stat", old_flush_on_stat)
        set_conf(mount, "sys.periodic_sync.enable", old_periodic_sync)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("mount")
    parser.add_argument("--pending-buffer", action="store_true")
    args = parser.parse_args()
    run(args.mount, args.pending_buffer)


if __name__ == "__main__":
    main()
