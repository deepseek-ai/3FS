#!/usr/bin/env python3
"""HF3FS_IOC_HARDLINK: the parent inode and the visibility of the new link.

usage: test_hardlink_ioctl.py <mount_point> <test_dir>

The caller needs write permission on the mount root.
"""
import fcntl
import os
import struct
import sys

# struct Hf3fsIoctlHardlinkArg { ino_t ino; char str[NAME_MAX]; }, padded to 264 bytes
HARDLINK_ARG = struct.Struct("=Q255sx")
HF3FS_IOC_HARDLINK = (1 << 30) | (HARDLINK_ARG.size << 16) | (ord("h") << 8) | 12


def hardlink(target, link):
    parent, name = os.path.split(link)
    fd = os.open(target, os.O_RDONLY)
    try:
        fcntl.ioctl(fd, HF3FS_IOC_HARDLINK, HARDLINK_ARG.pack(os.stat(parent).st_ino, name.encode()))
    finally:
        os.close(fd)


def check_link(target, link):
    hardlink(target, link)
    try:
        assert os.path.exists(link), f"{link} is not visible"
        assert os.path.samefile(target, link)
    finally:
        if os.path.lexists(link):
            os.unlink(link)


def test_plain_directory(mount_point, test_dir, target):
    check_link(target, os.path.join(test_dir, "plain"))


def test_mount_root(mount_point, test_dir, target):
    # The st_ino of the mount root is FUSE_ROOT_ID, which is not its InodeId.
    check_link(target, os.path.join(mount_point, f"hardlink-ioctl-{os.getpid()}"))


def test_after_negative_lookup(mount_point, test_dir, target):
    link = os.path.join(test_dir, "negative")
    assert not os.path.exists(link)  # leaves a negative dentry
    check_link(target, link)


if __name__ == "__main__":
    mount_point, test_dir = sys.argv[1:3]
    os.makedirs(test_dir, exist_ok=True)
    target = os.path.join(test_dir, "target")
    with open(target, "w") as f:
        f.write("x")
    failed = []
    for test in (test_plain_directory, test_mount_root, test_after_negative_lookup):
        try:
            test(mount_point, test_dir, target)
        except (AssertionError, OSError) as e:
            failed.append(test.__name__)
            print(f"{test.__name__} failed: {e}")
    assert not failed, failed
    print("hardlink ioctl tests passed")
