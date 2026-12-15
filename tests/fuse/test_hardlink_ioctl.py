#!/usr/bin/env python3
"""HF3FS_IOC_HARDLINK and hf3fs_hardlink() edge cases.

usage: test_hardlink_ioctl.py <mount_point> <test_dir> [libhf3fs_api_shared.so]

The caller needs write permission on <mount_point> for the mount-root case (root, in tests/fuse/run.sh).
"""
import errno
import fcntl
import os
import struct
import subprocess
import sys

NAME_MAX = 255


def iow(nr, size):
    return (1 << 30) | (size << 16) | (ord("h") << 8) | nr


HF3FS_IOC_HARDLINK = iow(12, 264)  # struct { ino_t ino; char str[NAME_MAX]; } + 1 byte padding


def ioctl_hardlink(target, parent_ino, raw_name):
    buf = struct.pack("Q", parent_ino) + raw_name.ljust(256, b"\0")[:256]
    fd = os.open(target, os.O_RDONLY)
    try:
        fcntl.ioctl(fd, HF3FS_IOC_HARDLINK, buf)
        return 0
    except OSError as e:
        return e.errno
    finally:
        os.close(fd)


def lib_hardlink(lib, target, link_name, cwd):
    """Call hf3fs_hardlink() in a child process, so a crash in the library does not end the test."""
    code = (
        "import ctypes, sys; lib = ctypes.CDLL(sys.argv[1]); "
        "sys.exit(lib.hf3fs_hardlink(sys.argv[2].encode(), sys.argv[3].encode()))"
    )
    p = subprocess.run([sys.executable, "-c", code, lib, target, link_name], cwd=cwd, capture_output=True)
    return p.returncode


def same_inode(a, b):
    try:
        return os.stat(a).st_ino == os.stat(b).st_ino
    except OSError:
        return False


def main():
    mnt, test_dir = sys.argv[1], sys.argv[2]
    lib = sys.argv[3] if len(sys.argv) > 3 else None
    os.makedirs(test_dir, exist_ok=True)
    target = os.path.join(test_dir, "target")
    with open(target, "w") as f:
        f.write("x")

    results = []

    def check(case, got, want, link=None):
        ok = got == want and (link is None or same_inode(link, target))
        results.append(ok)
        print(f"{'PASS' if ok else 'FAIL'} {case}: got {got}, want {want}"
              + ("" if link is None else f", link ok {same_inode(link, target)}"))
        if link is not None and os.path.lexists(link):
            os.unlink(link)

    # every case uses its own name: a failed lookup leaves a negative dentry behind
    tag = os.getpid()
    test_ino = os.stat(test_dir).st_ino

    # 1. control: link into an ordinary directory
    name = f"plain-{tag}"
    check("ioctl into test dir", ioctl_hardlink(target, test_ino, name.encode()), 0, os.path.join(test_dir, name))

    # 2. link into the mount root, whose st_ino is FUSE_ROOT_ID (1)
    name = f"root-{tag}"
    nlink = os.stat(target).st_nlink
    check("ioctl into mount root", ioctl_hardlink(target, os.stat(mnt).st_ino, name.encode()), 0,
          os.path.join(mnt, name))
    print(f"     target nlink {nlink} -> {os.stat(target).st_nlink} after the root case")

    # 3. the new link is visible right after a lookup that missed it
    name = f"negative-{tag}"
    link = os.path.join(test_dir, name)
    assert not os.path.exists(link)
    check("ioctl after negative lookup", ioctl_hardlink(target, test_ino, name.encode()), 0, link)

    # 4. a NAME_MAX name fills str and the padding byte holds no NUL
    long_name = b"a" * NAME_MAX
    check("ioctl NAME_MAX name, no NUL", ioctl_hardlink(target, test_ino, long_name + b"b"), 0,
          os.path.join(test_dir, long_name.decode()))

    if lib:
        # 5. link_name without a directory part, relative to the cwd
        name = f"relative-{tag}"
        check("lib relative link_name", lib_hardlink(lib, target, name, test_dir), 0, os.path.join(test_dir, name))
        # 6. NAME_MAX name
        link = os.path.join(test_dir, "b" * NAME_MAX)
        check("lib NAME_MAX name", lib_hardlink(lib, target, link, test_dir), 0, link)
        # 7. a name longer than the ioctl buffer must be rejected, not copied
        check("lib over-long name", lib_hardlink(lib, target, os.path.join(test_dir, "c" * 400), test_dir),
              errno.ENAMETOOLONG)

    failed = results.count(False)
    print(f"{len(results) - failed}/{len(results)} passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
