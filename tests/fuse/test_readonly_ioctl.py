"""Check that 3FS ioctls which modify the file system honor the readonly config.

Usage: python3 test_readonly_ioctl.py <mount_point> <test_dir>

test_dir must be a new or empty directory inside the mount. The test turns on
the current user's readonly mode through 3fs-virt/set-conf/usr.readonly, which
uses the same check as the cluster-wide `readonly` fuse config, and turns it off
again before exiting.
"""

import errno
import fcntl
import os
import struct
import sys

NAME_MAX = 255
FS_IOC_SETFLAGS = 0x40086602
FS_HUGE_FILE_FL = 0x00040000


def iow(nr, size):
    return (1 << 30) | (size << 16) | (ord("h") << 8) | nr


def ior(nr, size):
    return (2 << 30) | (size << 16) | (ord("h") << 8) | nr


HF3FS_IOC_RECURSIVE_RM = ior(10, 4)
HF3FS_IOC_HARDLINK = iow(12, 264)  # struct { ino_t ino; char str[NAME_MAX]; }
HF3FS_IOC_MOVE = iow(14, 536)
HF3FS_IOC_REMOVE = iow(15, 272)


def name(s):
    return s.encode().ljust(NAME_MAX + 1, b"\0")


def move(dir_fd, dir_ino, src, dst):
    buf = struct.pack("Q256sQ256s?", dir_ino, name(src), dir_ino, name(dst), False).ljust(536, b"\0")
    fcntl.ioctl(dir_fd, HF3FS_IOC_MOVE, buf)


def remove(dir_fd, dir_ino, n, recursive):
    buf = struct.pack("Q256s?", dir_ino, name(n), recursive).ljust(272, b"\0")
    fcntl.ioctl(dir_fd, HF3FS_IOC_REMOVE, buf)


def hardlink(file_fd, dir_ino, n):
    buf = struct.pack("Q255s", dir_ino, n.encode()).ljust(264, b"\0")
    fcntl.ioctl(file_fd, HF3FS_IOC_HARDLINK, buf)


def recursive_rm(dir_fd):
    fcntl.ioctl(dir_fd, HF3FS_IOC_RECURSIVE_RM, struct.pack("I", 0))


def set_iflags(fd, iflags):
    fcntl.ioctl(fd, FS_IOC_SETFLAGS, struct.pack("I", iflags))


def set_readonly(mnt, on):
    os.symlink("true" if on else "false", os.path.join(mnt, "3fs-virt/set-conf/usr.readonly"))


def main():
    mnt, d = sys.argv[1], sys.argv[2]
    os.makedirs(os.path.join(d, "sub"), exist_ok=True)
    for f in ("f", "sub/g"):
        with open(os.path.join(d, f), "wb") as fp:
            fp.write(b"x")
    before = sorted(os.listdir(d))
    dir_fd = os.open(d, os.O_RDONLY | os.O_DIRECTORY)
    sub_fd = os.open(os.path.join(d, "sub"), os.O_RDONLY | os.O_DIRECTORY)
    file_fd = os.open(os.path.join(d, "f"), os.O_RDONLY)
    dir_ino = os.fstat(dir_fd).st_ino

    cases = [
        ("move", lambda: move(dir_fd, dir_ino, "f", "f2")),
        ("remove", lambda: remove(dir_fd, dir_ino, "f", False)),
        ("remove_recursive", lambda: remove(dir_fd, dir_ino, "sub", True)),
        ("recursive_rm", lambda: recursive_rm(sub_fd)),
        ("hardlink", lambda: hardlink(file_fd, dir_ino, "f3")),
        ("setflags", lambda: set_iflags(file_fd, FS_HUGE_FILE_FL)),
    ]

    failed = []
    set_readonly(mnt, True)
    try:
        try:
            os.unlink(os.path.join(d, "f"))
            failed.append("unlink (control) succeeded")
        except OSError as ex:
            if ex.errno != errno.EROFS:
                failed.append(f"unlink (control): {ex}")
        for case, fn in cases:
            try:
                fn()
                failed.append(f"{case}: succeeded in readonly mode, expected EROFS")
            except OSError as ex:
                if ex.errno != errno.EROFS:
                    failed.append(f"{case}: expected EROFS, got {ex}")
    finally:
        set_readonly(mnt, False)

    after = sorted(os.listdir(d))
    sub = sorted(os.listdir(os.path.join(d, "sub"))) if "sub" in after else None
    if after != before or sub != ["g"]:
        failed.append(f"directory changed in readonly mode: {before} -> {after}, sub: {sub}")

    if failed:
        for f in failed:
            print("FAIL", f)
        print("FAILED")
        return 1

    # the same requests still work once readonly is off
    move(dir_fd, dir_ino, "f", "f2")
    hardlink(file_fd, dir_ino, "f3")
    if sorted(os.listdir(d)) != ["f2", "f3", "sub"]:
        failed.append(f"move/hardlink without readonly: {sorted(os.listdir(d))}")
    remove(dir_fd, dir_ino, "sub", True)
    if "sub" in os.listdir(d):
        failed.append("remove without readonly did not remove sub")

    for fd in (file_fd, sub_fd, dir_fd):
        os.close(fd)
    for f in failed:
        print("FAIL", f)
    print("PASS" if not failed else "FAILED")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
