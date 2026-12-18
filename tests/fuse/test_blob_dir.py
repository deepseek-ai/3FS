#!/usr/bin/env python3
"""Blob directory fuse integration test.

Runs against a mount with blob_dir enabled and estale_as_enoent=false
(CI uses StorageClientBlobImpl). Each run selects its first-read policy on both mounts;
with --expect-disabled it only asserts the ioctl gate answers ENOTSUP.
"""

import argparse
import concurrent.futures
import contextlib
import ctypes
import errno
import fcntl
import json
import mmap
import os
import shutil
import signal
import stat
import struct
import subprocess
import sys
import threading
import time

NAME_MAX = 255
DELETE_DIR = ".hf3fs_delete"

# HF3FS_IOC_CREATE_BLOB_DIR carries a variable-length JSON document, so the ioctl
# command's size field (bits 16..29) must be the payload's byte length, rebuilt on
# every call. Schema (name required; layout keys are a unit: all absent/0 inherits
# the parent layout, all three non-zero is explicit, partial -> EINVAL):
#   { "name": str, "perm": int=0o755,
#     "chunkSize": int, "stripeSize": int, "chainTableId": int }


def _IOW(ioc_type, nr, size):
    return (1 << 30) | (size << 16) | (ord(ioc_type) << 8) | nr


FS_IOC_GETFLAGS = 0x80086601
HF3FS_IOC_BLOB_SET_COMMIT_MODE = _IOW("h", 17, 4)


def set_blob_commit_mode(fd, mode=1):
    fcntl.ioctl(fd, HF3FS_IOC_BLOB_SET_COMMIT_MODE, struct.pack("=I", mode))


def open_manual(path, excl=False):
    fd = os.open(path, os.O_CREAT | os.O_WRONLY | (os.O_EXCL if excl else os.O_TRUNC))
    try:
        set_blob_commit_mode(fd)
        return fd
    except BaseException:
        os.close(fd)  # selection failed; AUTO may leave an empty blob
        raise


@contextlib.contextmanager
def expect_errno(*codes):
    try:
        yield
    except OSError as ex:
        assert ex.errno in codes, f"expected errno {codes}, got {ex.errno} ({ex})"
    else:
        raise AssertionError(f"expected OSError with errno {codes}, nothing raised")


def create_blob_dir(parent, name, perm=0o755, chunk_size=0, stripe_size=0, chain_table_id=0):
    doc = {"name": name, "perm": perm}
    # layout keys travel together: only add them when the caller actually
    # specifies an explicit layout (the daemon rejects a partial one)
    if chunk_size or stripe_size or chain_table_id:
        doc.update(chunkSize=chunk_size, stripeSize=stripe_size, chainTableId=chain_table_id)
    payload = json.dumps(doc).encode()
    cmd = _IOW("h", 16, len(payload))
    fd = os.open(parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.ioctl(fd, cmd, payload)
    finally:
        os.close(fd)


def test_ioctl_readonly(workdir, bd):
    """Runtime readonly blocks creation but preserves directory identification."""
    mount = workdir
    while not os.path.isdir(os.path.join(mount, "3fs-virt", "set-conf")):
        parent = os.path.dirname(mount)
        assert parent != mount, "could not locate 3fs-virt/set-conf"
        mount = parent
    config = os.path.join(mount, "3fs-virt", "set-conf", "usr.readonly")
    old = os.readlink(os.path.join(mount, "3fs-virt", "get-conf", "usr.readonly"))
    delete_command = os.path.join(bd, DELETE_DIR, "readonly_delete")
    os.stat(os.path.join(bd, DELETE_DIR))  # retained portals enforce readonly at CREATE
    pending = os.path.join(bd, "readonly_pending")
    pending_fd = os.open(pending, os.O_CREAT | os.O_WRONLY | os.O_TRUNC)
    os.write(pending_fd, b"opened-before-readonly")
    put(os.path.join(bd, "readonly_delete"), b"delete-after-readonly")
    delete_fd = os.open(delete_command, os.O_WRONLY | os.O_CREAT)
    try:
        os.symlink("true", config)
        assert os.getxattr(bd, "hf3fs.blob_dir") == b"1"
        assert "hf3fs.blob_dir" in os.listxattr(bd)
        with expect_errno(errno.EROFS):
            create_blob_dir(workdir, "readonly_ioctl")
        with expect_errno(errno.EROFS):
            open_atomic(os.path.join(bd, "readonly_atomic"))
        with expect_errno(errno.EROFS):
            os.open(delete_command, os.O_WRONLY | os.O_CREAT)
        with expect_errno(errno.EROFS):
            os.fsync(pending_fd)
        with expect_errno(errno.EROFS):
            os.fsync(delete_fd)
        assert not os.path.exists(os.path.join(workdir, "readonly_ioctl"))
    finally:
        os.symlink(old, config)
        try:
            os.fsync(delete_fd)
        finally:
            os.close(delete_fd)
        try:
            os.fsync(pending_fd)
        finally:
            os.close(pending_fd)
    assert get(pending) == b"opened-before-readonly"
    assert not os.path.exists(os.path.join(bd, "readonly_delete"))


def pattern(size, seed=0):
    unit = bytes((seed + i) & 0xFF for i in range(256))
    return (unit * (size // 256 + 1))[:size]


def put(path, data, excl=False):
    """create-write-close, the canonical put; returns nothing, close commits."""
    flags = os.O_CREAT | os.O_WRONLY | (os.O_EXCL if excl else os.O_TRUNC)
    fd = os.open(path, flags)
    try:
        off = 0
        while off < len(data):
            off += os.pwrite(fd, data[off:], off)
    finally:
        os.close(fd)


def get(path):
    fd = os.open(path, os.O_RDONLY)
    try:
        chunks = []
        off = 0
        while True:
            b = os.pread(fd, 1 << 20, off)
            if not b:
                return b"".join(chunks)
            chunks.append(b)
            off += len(b)
    finally:
        os.close(fd)


def blob_ino_tag(ino):
    return ino >> 60


def test_ioctl_gate_disabled(workdir):
    """blob_dir off: the create ioctl answers ENOTSUP without touching meta."""
    with expect_errno(errno.ENOTSUP):
        create_blob_dir(workdir, "bd_disabled")
    assert not os.path.exists(os.path.join(workdir, "bd_disabled"))


def test_create_ioctl(workdir):
    bd = os.path.join(workdir, "bd")
    create_blob_dir(workdir, "bd", perm=0o755)
    st = os.stat(bd)
    assert stat.S_ISDIR(st.st_mode) and stat.S_IMODE(st.st_mode) == 0o755, st
    # the directory keeps its real inode id - no virt tag on st_ino
    assert blob_ino_tag(st.st_ino) == 0, hex(st.st_ino)
    assert os.listdir(bd) == []

    # creating the same name again is EEXIST, like any mkdir
    with expect_errno(errno.EEXIST):
        create_blob_dir(workdir, "bd")
    # partial explicit layout has no sane default
    with expect_errno(errno.EINVAL):
        create_blob_dir(workdir, "bd_partial", chunk_size=524288)
    # names with a path separator are not a name
    with expect_errno(errno.EINVAL):
        create_blob_dir(workdir, "a/b")
    # a fully-specified explicit layout works
    create_blob_dir(workdir, "bd_layout", chunk_size=524288, stripe_size=1, chain_table_id=1)
    assert stat.S_ISDIR(os.stat(os.path.join(workdir, "bd_layout")).st_mode)
    return bd


def test_create_ioctl_drops_negative_dentry(workdir):
    """Creation clears a negative dentry seeded under an older negative_timeout.

    The dcache is shared by all users while negative_timeout is per-user and hot-updated,
    so the requester's current value cannot decide whether a negative dentry exists.
    """
    mount = workdir
    while not os.path.isdir(os.path.join(mount, "3fs-virt", "set-conf")):
        parent = os.path.dirname(mount)
        assert parent != mount, "could not locate 3fs-virt/set-conf"
        mount = parent
    key = "usr.negative_timeout"
    config = os.path.join(mount, "3fs-virt", "set-conf", key)
    previous = os.readlink(os.path.join(mount, "3fs-virt", "get-conf", key))
    name = "bd_negative_dentry"
    path = os.path.join(workdir, name)
    try:
        os.symlink("60", config)
        with expect_errno(errno.ENOENT):
            os.stat(path)  # seeds a 60s negative dentry
        os.symlink("0", config)
        create_blob_dir(workdir, name)
        assert stat.S_ISDIR(os.stat(path).st_mode)
        assert os.getxattr(path, "hf3fs.blob_dir") == b"1"
    finally:
        os.symlink(previous, config)
        if os.path.isdir(path):
            os.rmdir(path)


def test_put_get_ryw(bd):
    """put via create-write-close, then read-your-writes right after close."""
    data = pattern((3 << 20) + (1 << 19) + 17)  # spans several 512K chunks + a tail
    p = os.path.join(bd, "obj1")
    put(p, data, excl=True)
    # close returned: stat/cat must see the full blob immediately
    st = os.stat(p)
    assert st.st_size == len(data), (st.st_size, len(data))
    assert stat.S_ISREG(st.st_mode)
    # mode synthesis 0444 | (dir mode & 0222), uid/gid inherited from the dir
    assert stat.S_IMODE(st.st_mode) == 0o644, oct(st.st_mode)
    assert st.st_uid == os.getuid() and st.st_gid == os.getgid()
    # entry vinos carry the kBlob tag
    assert blob_ino_tag(st.st_ino) == 0x9, hex(st.st_ino)
    # st_blksize reports the directory layout's chunkSize; st_blocks is the
    # length in the POSIX 512-byte unit, as for regular files
    assert st.st_blksize > 0, st.st_blksize
    assert st.st_blocks == -(-st.st_size // 512), (st.st_blocks, st.st_blksize, st.st_size)
    assert get(p) == data
    # unaligned reads across the 512K chunk boundaries
    fd = os.open(p, os.O_RDONLY)
    try:
        for off, ln in [(524287, 3), (2 * 524288 - 1000, 4096), (1, 524288), (len(data) - 5, 100)]:
            assert os.pread(fd, ln, off) == data[off : off + ln], (off, ln)
    finally:
        os.close(fd)


def test_blob_dir_xattr(bd, workdir):
    """The read-only marker identifies directory type by path and by fd."""
    attr = "hf3fs.blob_dir"
    assert os.getxattr(bd, attr) == b"1"
    assert attr in os.listxattr(bd)
    fd = os.open(bd, os.O_RDONLY | os.O_DIRECTORY)
    try:
        assert os.getxattr(fd, attr) == b"1"
        assert attr in os.listxattr(fd)
    finally:
        os.close(fd)

    ordinary = os.path.join(workdir, "ordinary_xattr_file")
    with open(ordinary, "xb") as f:
        f.write(b"ordinary")
    try:
        for path in (bd, workdir, ordinary):
            for value in (b"0", b"1"):
                with expect_errno(errno.EPERM):
                    os.setxattr(path, attr, value)
            with expect_errno(errno.EPERM):
                os.removexattr(path, attr)
        assert os.getxattr(bd, attr) == b"1"
        assert attr in os.listxattr(bd)
        for path in (workdir, ordinary):
            with expect_errno(errno.ENODATA):
                os.getxattr(path, attr)
            assert attr not in os.listxattr(path)
    finally:
        os.unlink(ordinary)


def test_provisional_invisible(bd):
    """During a put the name is ENOENT to every path op, fstat reports 0;
    the stats during the write must not seed a negative dentry that survives the
    commit (negative-cache regression)."""
    p = os.path.join(bd, "obj_prov")
    data = pattern(1 << 20, seed=1)
    fd = os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    try:
        with expect_errno(errno.ENOENT):
            os.stat(p)
        os.pwrite(fd, data[: 1 << 19], 0)
        with expect_errno(errno.ENOENT):
            os.stat(p)
        with expect_errno(errno.ENOENT):
            os.open(p, os.O_RDONLY)
        # session progress is never exposed: fstat answers length 0
        assert os.fstat(fd).st_size == 0
        # a put fd is write-only, reads on it are refused — by the kernel's fd-mode
        # check (EBADF on an O_WRONLY fd), before FUSE ever sees a READ
        with expect_errno(errno.EBADF):
            os.pread(fd, 16, 0)
        os.pwrite(fd, data[1 << 19 :], 1 << 19)
        with expect_errno(errno.ENOENT):
            os.stat(p)
    finally:
        os.close(fd)
    # commit landed on close: instantly visible despite all the misses above
    assert os.stat(p).st_size == len(data)
    assert get(p) == data


def test_open_mode_matrix(bd):
    """the put-only open model: everything but read and declared
    whole-blob replacement is EPERM."""
    p = os.path.join(bd, "obj_modes")
    put(p, b"seed", excl=True)
    fresh = os.path.join(bd, "obj_modes_fresh")
    # O_RDONLY|O_TRUNC is ambiguous and refused, not ignored; depending on the
    # kernel permission path this may surface as EACCES instead of the
    # daemon's EPERM
    with expect_errno(errno.EPERM, errno.EACCES):
        os.open(p, os.O_RDONLY | os.O_TRUNC)
    for path, flags in [
        (p, os.O_RDWR),  # write access still requires whole-blob replacement
        (p, os.O_RDWR | os.O_CREAT),
        (p, os.O_WRONLY),  # in-place rewrite does not exist
        (p, os.O_WRONLY | os.O_APPEND | os.O_TRUNC),
        (fresh, os.O_RDWR | os.O_CREAT),
        (fresh, os.O_RDWR | os.O_CREAT | os.O_APPEND | os.O_TRUNC),
        (fresh, os.O_WRONLY | os.O_CREAT),  # create without O_EXCL/O_TRUNC
        (fresh, os.O_WRONLY | os.O_CREAT | os.O_APPEND | os.O_TRUNC),
    ]:
        with expect_errno(errno.EPERM):
            os.open(path, flags)
    assert not os.path.exists(fresh)


def test_read_write_session(bd):
    """O_RDWR reads its own sparse put before and after publication."""
    for entry in ("create", "replace", "atomic"):
        p = os.path.join(bd, "read_write_" + entry)
        if entry == "replace":
            put(p, b"old", excl=True)
        path = os.path.join(bd, ATOMIC_PUT_DIR, os.path.basename(p)) if entry == "atomic" else p
        flags = os.O_RDWR | os.O_CREAT
        if entry != "atomic":
            flags |= os.O_EXCL if entry == "create" else os.O_TRUNC
        fd = os.open(path, flags)
        try:
            assert os.pread(fd, 16, 0) == b""  # never reads the replaced generation
            if entry != "atomic":
                os.close(os.dup(fd))  # empty publication may start a new UUID at first write
                assert os.pread(fd, 16, 0) == b""
                set_blob_commit_mode(fd)
            before = get(p) if os.path.exists(p) else None
            chunk = os.fstat(fd).st_blksize
            expected = bytearray(4 * chunk + 37)
            for off, data in ((len(expected) - 4, b"tail"), (7, b"head"),
                              (chunk - 3, b"boundary"), (2 * chunk + 5, b"data"),
                              (8, b"overwrite"), (2 * chunk + 6, b"new")):
                assert os.pwrite(fd, data, off) == len(data)
                expected[off:off + len(data)] = data
                assert os.pread(fd, len(expected) + 16, 0) == expected
                assert os.pread(fd, 29, chunk - 7) == expected[chunk - 7:chunk + 22]
                assert os.pread(fd, 1, len(expected)) == b""
                assert (get(p) if os.path.exists(p) else None) == before
            os.fsync(fd)
            assert os.pread(fd, len(expected) + 16, 0) == expected
            assert get(p) == expected
            with expect_errno(errno.EPERM):
                os.pwrite(fd, b"sealed", 0)
            put(p, b"replacement")
            with expect_errno(errno.ESTALE):
                os.pread(fd, 1, 0)  # the writer keeps its own committed UUID
        finally:
            os.close(fd)
    # Buffered language runtimes use O_RDWR|O_CREAT|O_TRUNC for w+b.
    with open(os.path.join(bd, "read_write_buffered"), "w+b") as f:
        f.write(b"buffered")
        f.seek(0)
        assert f.read() == b"buffered"


def test_excl_semantics(bd):
    # O_EXCL on a committed name: the kernel lookup finds it, EEXIST up front
    p = os.path.join(bd, "obj_excl")
    put(p, b"first", excl=True)
    with expect_errno(errno.EEXIST):
        os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY)

    # concurrent O_EXCL sessions on a fresh name: both opens succeed
    # (provisionals are invisible to each other), first committer wins, the
    # loser's close reports EEXIST - no double success
    q = os.path.join(bd, "obj_excl_race")
    fd1 = os.open(q, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    fd2 = os.open(q, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    os.pwrite(fd1, b"winner", 0)
    os.pwrite(fd2, b"loser..", 0)
    os.close(fd1)
    with expect_errno(errno.EEXIST):
        os.close(fd2)
    assert get(q) == b"winner"


def test_concurrent_wb(bd):
    """two 'wb' sessions on the same name: last committer wins, both succeed."""
    p = os.path.join(bd, "obj_wb_race")
    fd1 = os.open(p, os.O_CREAT | os.O_TRUNC | os.O_WRONLY)
    fd2 = os.open(p, os.O_CREAT | os.O_TRUNC | os.O_WRONLY)
    os.pwrite(fd1, b"AAAA", 0)
    os.pwrite(fd2, b"BBBBBBBB", 0)
    os.close(fd1)
    os.close(fd2)
    assert get(p) == b"BBBBBBBB"


def test_replace(bd):
    """OPEN-path O_TRUNC replace: existing fds retain their vino,
    the pinned old-generation read fd fails with ESTALE after cleanup."""
    p = os.path.join(bd, "obj_replace")
    old = pattern(1 << 20, seed=2)
    put(p, old, excl=True)
    ino0 = os.stat(p).st_ino

    rfd = os.open(p, os.O_RDONLY)
    try:
        assert os.pread(rfd, 4096, 0) == old[:4096]

        new = pattern((1 << 19) + 3, seed=3)
        wfd = os.open(p, os.O_WRONLY | os.O_TRUNC)
        # a replace session answers the old generation until commit
        assert os.fstat(wfd).st_size == len(old)
        assert os.stat(p).st_size == len(old)
        off = 0
        while off < len(new):
            off += os.pwrite(wfd, new[off:], off)
        os.close(wfd)

        # The live name keeps its normal vino across replacement.
        st = os.stat(p)
        assert os.fstat(rfd).st_ino == ino0
        assert st.st_ino == ino0
        assert st.st_size == len(new)
        assert get(p) == new
        # the old reader pinned the retired generation: ESTALE, no mixing
        with expect_errno(errno.ESTALE):
            os.pread(rfd, 4096, 0)
    finally:
        os.close(rfd)

    # AUTO zero-write close publishes an empty replacement on the same vino.
    wfd = os.open(p, os.O_WRONLY | os.O_TRUNC)
    os.close(wfd)
    st = os.stat(p)
    assert st.st_size == 0
    assert get(p) == b""


def test_concurrent_replace(bd):
    """two O_TRUNC replace sessions on one *existing* entry: kReplace is
    last-writer-wins, so the first commit (which retires the shared open-time
    generation) must not abort the second - both closes succeed."""
    p = os.path.join(bd, "obj_replace_race")
    put(p, b"original", excl=True)
    fd1 = os.open(p, os.O_WRONLY | os.O_TRUNC)
    fd2 = os.open(p, os.O_WRONLY | os.O_TRUNC)
    os.pwrite(fd1, b"first", 0)
    os.pwrite(fd2, b"secondsecond", 0)
    os.close(fd1)
    os.close(fd2)
    assert get(p) == b"secondsecond"
    os.unlink(p)


def test_setattr_xattr(bd, noop_setattr=True):
    p = os.path.join(bd, "obj_attr")
    put(p, b"attr", excl=True)
    # truncate never drives blob sessions
    with expect_errno(errno.EPERM):
        os.truncate(p, 0)
    before = os.stat(p)
    if noop_setattr:
        # The default accepts attribute restoration without persisting changes.
        os.utime(p, (0, 0))
        os.chmod(p, 0o600)
    else:
        with expect_errno(errno.EPERM):
            os.utime(p, (0, 0))
        with expect_errno(errno.EPERM):
            os.chmod(p, 0o600)
    after = os.stat(p)
    assert after.st_mode == before.st_mode
    assert after.st_mtime_ns == before.st_mtime_ns
    # xattr and legacy ioctls on entries: ENOTSUP (cp -a skips those silently)
    with expect_errno(errno.ENOTSUP):
        os.listxattr(p)
    with expect_errno(errno.ENOTSUP):
        os.setxattr(p, "user.k", b"v")
    with expect_errno(errno.ENOTSUP):
        os.getxattr(p, "hf3fs.blob_dir")
    with expect_errno(errno.ENOTSUP):
        os.setxattr(p, "hf3fs.blob_dir", b"1")
    with expect_errno(errno.ENOTSUP):
        os.removexattr(p, "hf3fs.blob_dir")
    fd = os.open(p, os.O_RDONLY)
    try:
        # the kernel's fd-mode check answers first: ftruncate on a read-only fd
        # is EINVAL at the VFS, FUSE never sees it (the daemon's EPERM is the
        # path-based truncate above)
        with expect_errno(errno.EINVAL):
            os.ftruncate(fd, 0)
        with expect_errno(errno.ENOTSUP):
            fcntl.ioctl(fd, FS_IOC_GETFLAGS, struct.pack("l", 0))
    finally:
        os.close(fd)
    assert get(p) == b"attr"


def test_namespace_bans(bd, workdir):
    """mknod/mkdir/link/symlink/rename are hard-banned in blob dirs."""
    p = os.path.join(bd, "obj_ns")
    put(p, b"ns", excl=True)
    outside = os.path.join(workdir, "plain_file")
    with open(outside, "wb") as f:
        f.write(b"plain")

    with expect_errno(errno.EPERM):
        os.mkdir(os.path.join(bd, "subdir"))
    with expect_errno(errno.EPERM):
        os.mknod(os.path.join(bd, "node"))
    with expect_errno(errno.EPERM):
        os.symlink("target", os.path.join(bd, "sym"))
    with expect_errno(errno.EPERM):
        os.link(outside, os.path.join(bd, "hardlink"))  # link into the dir
    with expect_errno(errno.EPERM):
        os.link(p, os.path.join(workdir, "hardlink"))  # a blob vino as link source
    with expect_errno(errno.EPERM):
        os.rename(p, os.path.join(bd, "renamed"))  # inside
    with expect_errno(errno.EPERM):
        os.rename(p, os.path.join(workdir, "moved_out"))  # source parent hit
    with expect_errno(errno.EPERM):
        os.rename(outside, os.path.join(bd, "moved_in"))  # target parent hit
    os.unlink(outside)


def test_empty_files(bd, workdir):
    """AUTO zero-write close publishes ordinary empty files, including cp/tar."""
    src = os.path.join(workdir, "empty_src")
    open(src, "wb").close()
    dst = os.path.join(bd, "obj_cp_empty")
    subprocess.run(["cp", src, dst], check=True)
    assert os.stat(dst).st_size == 0 and get(dst) == b""
    put(dst, b"previous content")
    subprocess.run(["cp", src, dst], check=True)
    assert get(dst) == b""
    tarball = os.path.join(workdir, "empty.tar")
    subprocess.run(["tar", "-cf", tarball, "-C", workdir, "empty_src"], check=True)
    # Attribute restoration may still fail under noop_setattr=false.
    subprocess.run(["tar", "-xf", tarball, "-C", bd], capture_output=True)
    assert get(os.path.join(bd, "empty_src")) == b""
    os.unlink(tarball)
    os.unlink(src)

    p = os.path.join(bd, "obj_empty_close")
    os.close(os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY))
    assert get(p) == b""
    with expect_errno(errno.EEXIST):
        os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    os.unlink(p)
    fd = os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    os.pwrite(fd, b"retry", 0)
    os.close(fd)
    assert get(p) == b"retry"

    # fsync commits an empty blob, and a zero-write O_EXCL fsync that loses
    # the conditional write reports EEXIST synchronously
    q = os.path.join(bd, "obj_empty_fsync")
    fd = os.open(q, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    os.fsync(fd)
    os.close(fd)
    assert os.stat(q).st_size == 0 and get(q) == b""
    r = os.path.join(bd, "obj_excl_fsync_lose")
    fd1 = os.open(r, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    fd2 = os.open(r, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    os.fsync(fd1)
    with expect_errno(errno.EEXIST):
        os.fsync(fd2)
    os.close(fd1)
    with expect_errno(errno.EEXIST):  # the seal replays on close
        os.close(fd2)
    assert os.stat(r).st_size == 0


def test_empty_publication_then_write(bd):
    """An early close publishes E; the same open can subsequently replace it."""
    for origin in ("excl", "create", "replace"):
        for change in ("none", "replace", "unlink", "recreate"):
            p = os.path.join(bd, f"empty_continue_{origin}_{change}")
            if origin == "replace":
                put(p, b"old contents")
            flags = os.O_WRONLY | os.O_CREAT | (os.O_EXCL if origin == "excl" else os.O_TRUNC)
            fd = os.open(p, flags)
            reader = None
            try:
                os.close(os.dup(fd))
                empty = os.stat(p)  # warm the committed zero-length attr cache
                assert empty.st_size == 0 and get(p) == b""
                assert os.fstat(fd).st_size == 0
                reader = os.open(p, os.O_RDONLY)
                assert os.pread(reader, 1, 0) == b""  # pin the confirmed empty generation
                set_blob_commit_mode(fd, 1)
                set_blob_commit_mode(fd, 0)  # E does not freeze the policy
                if change == "replace":
                    put(p, b"another writer")
                elif change in ("unlink", "recreate"):
                    os.unlink(p)
                    if change == "recreate":
                        put(p, b"another writer")
                # Repeated zero-write closes must never republish E.
                os.close(os.dup(fd))
                if change == "unlink":
                    assert not os.path.exists(p)
                else:
                    assert get(p) == (b"another writer" if change in ("replace", "recreate") else b"")
                payload = pattern((1 << 20) + 37, 42)
                assert os.pwrite(fd, payload, 0) == len(payload)
                # A non-owner fork close still cannot publish the data session.
                pid = os.fork()
                if pid == 0:
                    os._exit(0)
                _, status = os.waitpid(pid, 0)
                assert os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0
                if change == "none":
                    assert os.stat(p).st_size == 0 and get(p) == b""
                if origin == "excl" and change in ("replace", "recreate"):
                    with expect_errno(errno.EEXIST):
                        os.fsync(fd)
                    with expect_errno(errno.EEXIST):
                        os.close(fd)
                    fd = None
                    assert get(p) == b"another writer"
                    continue
                os.fsync(fd)
                assert os.stat(p).st_size == len(payload)
                assert os.fstat(fd).st_size == len(payload)
                assert get(p) == payload
                assert os.pread(reader, 1, 0) == b""  # the pinned empty length stays zero
                with expect_errno(errno.EPERM):
                    os.write(fd, b"sealed")
            finally:
                if reader is not None:
                    os.close(reader)
                if fd is not None:
                    os.close(fd)


def test_empty_publication_then_manual(bd):
    """Switching after E controls W; aborting W must leave E readable."""
    for replace in (False, True):
        for action in ("close", "fsync", "empty_close", "empty_fsync"):
            p = os.path.join(bd, f"empty_manual_{replace}_{action}")
            if replace:
                put(p, b"old contents")
            flags = os.O_WRONLY | os.O_CREAT | (os.O_TRUNC if replace else os.O_EXCL)
            fd = os.open(p, flags)
            reader = None
            try:
                os.close(os.dup(fd))
                assert get(p) == b""
                reader = os.open(p, os.O_RDONLY)
                assert os.pread(reader, 1, 0) == b""  # pin the confirmed empty generation
                set_blob_commit_mode(fd, 1)
                os.close(os.dup(fd))  # zero-write MANUAL close keeps the session open
                if not action.startswith("empty_"):
                    assert os.write(fd, b"replacement") == 11
                    with expect_errno(errno.EPERM):
                        set_blob_commit_mode(fd, 0)
                assert get(p) == b""
                if action.endswith("fsync"):
                    os.fsync(fd)
                    with expect_errno(errno.EPERM):
                        set_blob_commit_mode(fd, 0)
                else:
                    os.close(os.dup(fd))  # owner close aborts W, if writing began
                    if action == "close":
                        with expect_errno(errno.EPERM):
                            os.fsync(fd)
                assert get(p) == (b"replacement" if action == "fsync" else b"")
                if action != "fsync":
                    assert os.pread(reader, 1, 0) == b""  # E was not retired by abort
            finally:
                if reader is not None:
                    os.close(reader)
                os.close(fd)
            assert get(p) == (b"replacement" if action == "fsync" else b"")


def test_empty_publication_seal_and_conflict(bd):
    # fsync after E seals without publishing again, even if E was replaced/deleted.
    for change in ("none", "replace", "unlink"):
        p = os.path.join(bd, f"empty_seal_{change}")
        fd = os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
        try:
            os.close(os.dup(fd))
            if change == "replace":
                put(p, b"winner")
            elif change == "unlink":
                os.unlink(p)
            os.fsync(fd)
            os.fdatasync(fd)
            with expect_errno(errno.EPERM):
                os.write(fd, b"late")
        finally:
            os.close(fd)
        if change == "unlink":
            assert not os.path.exists(p)
        else:
            assert get(p) == (b"winner" if change == "replace" else b"")

    # An O_EXCL loser seals failed even when the losing close precedes all writes.
    p = os.path.join(bd, "empty_close_conflict")
    first = os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    second = os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    os.close(os.dup(first))
    with expect_errno(errno.EEXIST):
        os.close(os.dup(second))
    with expect_errno(errno.EPERM):
        os.write(second, b"loser")
    with expect_errno(errno.EEXIST):
        os.fsync(second)
    os.close(first)
    with expect_errno(errno.EEXIST):
        os.close(second)
    assert get(p) == b""

    # A failed continuation must preserve E and replay the original write error.
    p = os.path.join(bd, "empty_continue_poison")
    fd = os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    try:
        os.close(os.dup(fd))
        max_length = os.fstat(fd).st_blksize * 65536
        os.write(fd, b"uncommitted")
        with expect_errno(errno.EINVAL):
            os.pwrite(fd, b"overflow", max_length)
        with expect_errno(errno.EINVAL):
            os.fsync(fd)
    finally:
        with expect_errno(errno.EINVAL):
            os.close(fd)
    assert get(p) == b""


def test_empty_close_write_race(bd):
    # Either the write wins and close seals its data, or close publishes E and
    # write waits then continues. Neither ordering may reject the first write.
    with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool:
        for i in range(16):
            p = os.path.join(bd, f"empty_close_write_race_{i}")
            fd = os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
            duplicate = os.dup(fd)
            barrier = threading.Barrier(2)

            def close_duplicate():
                barrier.wait(timeout=30)
                os.close(duplicate)

            closed = pool.submit(close_duplicate)
            try:
                barrier.wait(timeout=30)
                assert os.write(fd, b"contents") == 8
                closed.result(timeout=60)
            finally:
                os.close(fd)
            assert get(p) == b"contents"


def test_shell_redirection(bd):
    """the commit protocol keeps shell redirection whole: the pre-write
    intermediate close may publish empty, the writer's exit commits the data."""
    p = os.path.join(bd, "obj_echo")
    subprocess.run(["bash", "-c", f"echo hello > {p}"], check=True)
    assert get(p) == b"hello\n"
    q = os.path.join(bd, "obj_cat")
    subprocess.run(["bash", "-c", f"cat {p} > {q}"], check=True)
    assert get(q) == b"hello\n"
    subprocess.run(["bash", "-c", f": > {q}"], check=True)
    assert get(q) == b""


def test_fork_and_dup(bd):
    # A forked child closes before anyone writes: E becomes visible and the
    # parent's inherited open remains writable and commits on owner close.
    p = os.path.join(bd, "obj_fork_empty")
    fd = os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    pid = os.fork()
    if pid == 0:
        os._exit(0)
    _, status = os.waitpid(pid, 0)
    assert os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0, status
    assert get(p) == b""
    assert os.write(fd, b"after child close") == 17
    os.close(fd)
    assert get(p) == b"after child close"

    # parent writes first -> parent owns the session; the forked child cannot
    # stir into the stream and its exit-close does not commit
    p = os.path.join(bd, "obj_fork_parent_owner")
    fd = os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    os.pwrite(fd, b"A" * 4096, 0)
    pid = os.fork()
    if pid == 0:  # child
        try:
            os.pwrite(fd, b"B" * 4096, 4096)
            os._exit(1)  # the write must not succeed
        except OSError as ex:
            os._exit(0 if ex.errno == errno.EPERM else 2)
    _, status = os.waitpid(pid, 0)
    assert os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0, status
    with expect_errno(errno.ENOENT):
        os.stat(p)  # the child's exit-close must not have committed
    os.pwrite(fd, b"C" * 4096, 4096)
    os.close(fd)
    assert get(p) == b"A" * 4096 + b"C" * 4096

    # child writes first -> the child owns and its close commits
    q = os.path.join(bd, "obj_fork_child_owner")
    fd = os.open(q, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    pid = os.fork()
    if pid == 0:  # child
        try:
            os.pwrite(fd, b"child", 0)
            os.close(fd)
            os._exit(0)
        except OSError:
            os._exit(1)
    _, status = os.waitpid(pid, 0)
    assert os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0, status
    assert get(q) == b"child"
    with expect_errno(errno.EPERM):
        os.pwrite(fd, b"parent", 0)  # sealed
    os.close(fd)  # replays the ok seal

    # same-process dup: the early close shares the owner's lock_owner and
    # commits early - the known edge case, fixed as a test
    r = os.path.join(bd, "obj_dup")
    fd = os.open(r, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    os.pwrite(fd, b"D" * 100, 0)
    dup = os.dup(fd)
    os.close(dup)  # commits
    assert os.stat(r).st_size == 100
    with expect_errno(errno.EPERM):
        os.pwrite(fd, b"E", 100)
    os.close(fd)


def test_kill_commits_partial(bd):
    """SIGKILL mid-put: the kernel still flushes on close, the arrived bytes
    commit as a whole blob - the known semantics, fixed as a test."""
    p = os.path.join(bd, "obj_kill")
    size = 1 << 20
    child_src = (
        "import os, sys, time\n"
        "fd = os.open(sys.argv[1], os.O_CREAT | os.O_EXCL | os.O_WRONLY)\n"
        f"assert os.pwrite(fd, b'K' * {size}, 0) == {size}\n"
        "print('ready', flush=True)\n"
        "time.sleep(600)\n"
    )
    proc = subprocess.Popen([sys.executable, "-c", child_src, p], stdout=subprocess.PIPE, text=True)
    try:
        assert proc.stdout.readline().strip() == "ready"
    finally:
        proc.kill()
        proc.wait()
    deadline = time.time() + 60
    while True:
        try:
            st = os.stat(p)
            break
        except FileNotFoundError:
            assert time.time() < deadline, "killed put never committed"
            time.sleep(0.5)
    assert st.st_size == size
    assert get(p) == b"K" * size


def test_manual_ioctl(bd):
    p = os.path.join(bd, "manual_mode_ioctl")
    fd = os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    try:
        with expect_errno(errno.EINVAL):
            set_blob_commit_mode(fd, 2)
        set_blob_commit_mode(fd, 1)
        set_blob_commit_mode(fd, 1)  # idempotent before writing
        set_blob_commit_mode(fd, 0)  # switching back before writing is legal
        os.write(fd, b"auto")
        with expect_errno(errno.EPERM):
            set_blob_commit_mode(fd, 1)
    finally:
        os.close(fd)
    assert get(p) == b"auto"
    mount = os.path.dirname(bd)
    while not os.path.isdir(os.path.join(mount, "3fs-virt", "get-conf")):
        parent = os.path.dirname(mount)
        assert parent != mount, "could not locate 3fs-virt/get-conf"
        mount = parent
    # Real and virtual directory fhs have a different type than file fhs.
    for path in (p, bd, os.path.dirname(bd), os.path.join(mount, "3fs-virt", "get-conf")):
        fd = os.open(path, os.O_RDONLY)
        try:
            with expect_errno(errno.ENOTSUP):
                set_blob_commit_mode(fd)
        finally:
            os.close(fd)

    # The same name has independent AUTO and MANUAL write opens. Aborting
    # the private manual generation must not delete the auto winner's name.
    q = os.path.join(bd, "manual_mode_isolation")
    manual = open_manual(q)
    try:
        os.write(manual, b"discard")
        put(q, b"winner")
    finally:
        os.close(manual)
    assert get(q) == b"winner"


def test_manual_commit(bd):
    for sync in (os.fsync, os.fdatasync):
        for replace in (False, True):
            for data in (b"", pattern((3 << 20) + 19, 71)):
                p = os.path.join(bd, f"manual_{sync.__name__}_{replace}_{len(data)}")
                if replace:
                    put(p, b"old")
                fd = open_manual(p, excl=not replace)
                try:
                    if data:
                        assert os.write(fd, data) == len(data)
                    if replace:
                        assert get(p) == b"old"
                    else:
                        assert not os.path.exists(p)
                    sync(fd)
                    assert get(p) == data
                    sync(fd)  # success is replayed, including for an empty blob
                    with expect_errno(errno.EPERM):
                        os.write(fd, b"late")
                    with expect_errno(errno.EPERM):
                        set_blob_commit_mode(fd, 0)
                finally:
                    os.close(fd)
                assert get(p) == data


def test_manual_close_abort(bd):
    for replace in (False, True):
        for size in (0, 123, (3 << 20) + 19):
            p = os.path.join(bd, f"manual_abort_{replace}_{size}")
            old = b"old committed generation"
            if replace:
                put(p, old)
            fd = open_manual(p, excl=not replace)
            try:
                if size:
                    data = pattern(size, 93)
                    assert os.write(fd, data) == len(data)
            finally:
                os.close(fd)  # abort success is a successful close
            if replace:
                assert get(p) == old
            else:
                assert not os.path.exists(p)
                put(p, b"retry", excl=True)  # no provisional blocks a new create
                assert get(p) == b"retry"


def test_manual_dup_fork(bd, opener=open_manual):
    p = os.path.join(bd, "manual_dup")
    fd = opener(p, excl=True)
    try:
        # Zero-write closes, including a dup of a MANUAL handle, do not seal it.
        os.close(os.dup(fd))
        os.write(fd, b"before fork")
        pid = os.fork()
        if pid == 0:
            try:
                with expect_errno(errno.EPERM):
                    os.write(fd, b"non-owner")
                os.close(fd)  # non-owner close must not abort the parent's put
                os._exit(0)
            except BaseException:
                os._exit(1)
        _, status = os.waitpid(pid, 0)
        assert os.WIFEXITED(status) and os.WEXITSTATUS(status) == 0, status
        os.write(fd, b"after fork")
        os.close(os.dup(fd))  # owner close aborts even with another fd alive
        assert not os.path.exists(p)
        with expect_errno(errno.EPERM):
            os.fsync(fd)
        with expect_errno(errno.EPERM):
            os.write(fd, b"late")
        with expect_errno(errno.EPERM):
            set_blob_commit_mode(fd, 0)
        with expect_errno(errno.ENOENT):
            os.fstat(fd)  # private provisional is dead; no published slot changed
    finally:
        os.close(fd)  # replay abort success, not EPERM


def test_manual_kill_aborts(bd, opener=open_manual):
    # The child is the writer; the parent keeps an inherited handle alive.
    # Its SIGKILL must abort at owner FLUSH, without waiting for final RELEASE.
    for replace in (False, True):
        p = os.path.join(bd, f"manual_kill_{replace}")
        old = b"old survives killed replacement"
        if replace:
            put(p, old)
        fd = opener(p, excl=not replace)
        reader = os.open(p, os.O_RDONLY) if replace else None
        try:
            pid = os.fork()
            if pid == 0:
                try:
                    data = pattern((3 << 20) + 19, 55)
                    assert os.write(fd, data) == len(data)
                    os.kill(os.getpid(), signal.SIGKILL)
                except BaseException:
                    os._exit(1)
            _, status = os.waitpid(pid, 0)
            assert os.WIFSIGNALED(status) and os.WTERMSIG(status) == signal.SIGKILL, status
            if replace:
                assert get(p) == old
                assert os.pread(reader, len(old), 0) == old
            else:
                assert not os.path.exists(p)
            with expect_errno(errno.EPERM):
                os.fsync(fd)  # cannot revive the killed writer's session
        finally:
            os.close(fd)
            if reader is not None:
                os.close(reader)


def test_manual_close_fsync_race(bd, opener=open_manual):
    for i in range(16):
        p = os.path.join(bd, f"manual_sync_close_race_{i}")
        fd = opener(p, excl=True)
        data = pattern((3 << 20) + 19 if i % 2 else 4096, i)
        try:
            assert os.write(fd, data) == len(data)
            closing = os.dup(fd)
            barrier = threading.Barrier(2, timeout=30)

            def commit():
                barrier.wait()
                try:
                    os.fsync(fd)
                    return True
                except OSError as ex:
                    assert ex.errno == errno.EPERM, ex
                    return False

            def abort():
                barrier.wait()
                os.close(closing)

            with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
                committed = pool.submit(commit)
                closed = pool.submit(abort)
                closed.result(timeout=60)
                if committed.result(timeout=60):
                    assert get(p) == data
                else:
                    assert not os.path.exists(p)
        finally:
            os.close(fd)


def test_manual_write_error(bd, opener=open_manual):
    for sync in (False, True):
        p = os.path.join(bd, f"manual_write_error_{sync}")
        fd = opener(p, excl=True)
        try:
            os.write(fd, pattern((3 << 20) + 19))
            max_length = os.fstat(fd).st_blksize * 65536
            with expect_errno(errno.EINVAL):
                os.pwrite(fd, b"overflow", max_length)
            if sync:
                with expect_errno(errno.EINVAL):
                    os.fsync(fd)  # poison must not become a successful commit
        finally:
            with expect_errno(errno.EINVAL):
                os.close(fd)  # both abort and commit paths preserve the error
        assert not os.path.exists(p)


ATOMIC_PUT_DIR = ".hf3fs_put"


def atomic_path(path):
    return os.path.join(os.path.dirname(path), ATOMIC_PUT_DIR, os.path.basename(path))


def open_atomic(path, flags=0):
    return os.open(atomic_path(path), os.O_CREAT | os.O_WRONLY | flags)


def assert_hidden(path):
    with expect_errno(errno.ENOENT):
        os.stat(atomic_path(path))
    with expect_errno(errno.ENOENT):
        os.open(atomic_path(path), os.O_WRONLY)


def test_atomic_put_visibility(bd):
    portal = os.path.join(bd, ATOMIC_PUT_DIR)
    assert stat.S_ISDIR(os.stat(portal).st_mode)
    assert blob_ino_tag(os.stat(portal).st_ino) == 0x8
    assert os.listdir(portal) == []
    assert ATOMIC_PUT_DIR not in os.listdir(bd)
    for replace in (False, True):
        for sync in (os.fsync, os.fdatasync):
            p = os.path.join(bd, f"atomic_visible_{replace}_{sync.__name__}")
            old = b"old generation"
            data = pattern((3 << 20) + 31, 29)
            if replace:
                put(p, old)
                os.stat(p)  # warm positive dentry AND attributes
                assert get(p) == old
            else:
                with expect_errno(errno.ENOENT):
                    os.stat(p)
            fd = open_atomic(p)  # no O_TRUNC, no mode-setting ioctl
            try:
                set_blob_commit_mode(fd, 1)
                with expect_errno(errno.EPERM):
                    set_blob_commit_mode(fd, 0)
                assert os.write(fd, data) == len(data)
                assert_hidden(p)
                assert os.listdir(portal) == []
                if replace:
                    assert get(p) == old
                else:
                    assert not os.path.exists(p)
                sync(fd)
                # No sleep/drop_caches between publication and these observations.
                assert os.stat(p).st_size == len(data)
                assert get(p) == data
                assert os.fstat(fd).st_size == len(data)
                assert_hidden(p)
                sync(fd)  # sealed result replay
                with expect_errno(errno.EPERM):
                    os.write(fd, b"late write")
                # Same-name CREATE while the previous fd is still open must
                # allocate a fresh session, never reopen the cached writer vino.
                another = open_atomic(p)
                try:
                    assert os.fstat(another).st_ino != os.fstat(fd).st_ino
                    os.write(another, b"second")
                    sync(another)
                    assert get(p) == b"second"
                    assert os.stat(p).st_size == 6
                    assert_hidden(p)
                finally:
                    os.close(another)
            finally:
                os.close(fd)


def test_atomic_put_abort_and_empty(bd):
    for replace in (False, True):
        for size in (0, 123, (3 << 20) + 17):
            p = os.path.join(bd, f"atomic_abort_{replace}_{size}")
            if replace:
                put(p, b"original")
            fd = open_atomic(p)
            if size:
                data = pattern(size, 43)
                assert os.write(fd, data) == size
            os.close(fd)
            assert_hidden(p)
            if replace:
                assert get(p) == b"original"
            else:
                assert not os.path.exists(p)
    for sync in (os.fsync, os.fdatasync):
        p = os.path.join(bd, f"atomic_empty_{sync.__name__}")
        fd = open_atomic(p)
        try:
            sync(fd)
            assert get(p) == b""
            assert os.stat(p).st_size == 0
            assert_hidden(p)
        finally:
            os.close(fd)


def test_atomic_put_excl(bd):
    # O_EXCL wins over O_TRUNC; existence is decided at sync, not CREATE.
    for sync in (os.fsync, os.fdatasync):
        p = os.path.join(bd, f"atomic_excl_{sync.__name__}")
        put(p, b"existing")
        fd = open_atomic(p, os.O_EXCL | os.O_TRUNC)
        try:
            os.write(fd, b"must not replace")
            with expect_errno(errno.EEXIST):
                sync(fd)
            assert get(p) == b"existing"
            os.unlink(p)
            with expect_errno(errno.EEXIST):
                sync(fd)  # deletion cannot revive a sealed failure
        finally:
            with expect_errno(errno.EEXIST):
                os.close(fd)
        fd = open_atomic(p, os.O_EXCL)
        try:
            sync(fd)
            assert get(p) == b""
        finally:
            os.close(fd)
    for existed in (False, True):
        p = os.path.join(bd, f"atomic_excl_changed_{existed}")
        if existed:
            put(p, b"old")
        fd = open_atomic(p, os.O_EXCL)
        try:
            os.write(fd, b"candidate")
            if existed:
                os.unlink(p)
                os.fsync(fd)
                assert get(p) == b"candidate"
            else:
                put(p, b"intervening creator", excl=True)
                with expect_errno(errno.EEXIST):
                    os.fsync(fd)
                assert get(p) == b"intervening creator"
        finally:
            if existed:
                os.close(fd)
            else:
                with expect_errno(errno.EEXIST):
                    os.close(fd)
    p = os.path.join(bd, "atomic_excl_concurrent")
    fds = [open_atomic(p, os.O_EXCL) for _ in range(2)]
    for i, fd in enumerate(fds):
        os.write(fd, bytes([i]) * 2048)
    barrier = threading.Barrier(2, timeout=30)

    def commit(fd):
        barrier.wait()
        try:
            os.fsync(fd)
            return True
        except OSError as ex:
            assert ex.errno == errno.EEXIST, ex
            return False

    try:
        with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
            results = list(pool.map(commit, fds))
        assert sum(results) == 1, results
        assert get(p) == bytes([results.index(True)]) * 2048
        assert_hidden(p)
    finally:
        for fd in fds:
            with contextlib.suppress(OSError):
                os.close(fd)


def test_atomic_put_owner_and_failures(bd):
    workdir = os.path.dirname(bd)
    name = "atomic_owner"
    create_blob_dir(workdir, name)
    directory = os.path.join(workdir, name)

    def opener(path, excl=False):
        return open_atomic(path, os.O_EXCL if excl else 0)

    for test in (test_manual_dup_fork, test_manual_kill_aborts,
                 test_manual_close_fsync_race, test_manual_write_error):
        test(directory, opener)
    for entry in os.listdir(directory):
        os.unlink(os.path.join(directory, entry))
    os.rmdir(directory)


def test_atomic_put_dirfd(bd):
    workdir = os.path.dirname(bd)
    before = os.path.join(workdir, "atomic_dirfd_before")
    after = os.path.join(workdir, "atomic_dirfd_after")
    create_blob_dir(workdir, os.path.basename(before))
    portal = os.path.join(before, ATOMIC_PUT_DIR)
    dh = os.open(portal, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.rename(before, after)
        fd = os.open("entry", os.O_CREAT | os.O_WRONLY, dir_fd=dh)
        try:
            os.write(fd, b"real id survives rename")
            os.fsync(fd)
            assert get(os.path.join(after, "entry")) == b"real id survives rename"
            with expect_errno(errno.ENOENT):
                os.stat("entry", dir_fd=dh)
        finally:
            os.close(fd)
        os.unlink(os.path.join(after, "entry"))
        os.rmdir(after)
        # Deletion detection uses the existing bounded liveness window;
        # test_commits_check_deleted_directory explicitly revokes that cache.
    finally:
        os.close(dh)


def test_atomic_put_rejected_ops(bd):
    portal = os.path.join(bd, ATOMIC_PUT_DIR)
    p = os.path.join(portal, "invalid")
    for flags in (os.O_CREAT | os.O_RDONLY, os.O_CREAT | os.O_WRONLY | os.O_APPEND,
                  os.O_CREAT | os.O_RDWR | os.O_APPEND):
        with expect_errno(errno.EPERM):
            os.open(p, flags)
    with expect_errno(errno.EPERM):
        os.open(os.path.join(portal, ".hf3fs_reserved"), os.O_CREAT | os.O_WRONLY)
    with expect_errno(errno.ENAMETOOLONG):
        os.open(os.path.join(portal, "x" * 256), os.O_CREAT | os.O_WRONLY)
    for operation in (lambda: os.mkdir(p), lambda: os.symlink("target", p),
                      lambda: os.mknod(p, stat.S_IFREG | 0o600), lambda: os.unlink(p)):
        with expect_errno(errno.EPERM, errno.ENOENT):
            operation()
    # The shared MKNOD handler rejects unsupported special-file types before
    # virtual-directory dispatch, with the EPERM mknod(2) gives a node type the
    # filesystem cannot hold.
    with expect_errno(errno.EPERM):
        os.mkfifo(p)


def delete_blob(command, *, dir_fd=None):
    fd = os.open(command, os.O_WRONLY | os.O_CREAT, dir_fd=dir_fd)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def test_delete_create(bd):
    portal = os.path.join(bd, DELETE_DIR)
    assert stat.S_ISDIR(os.stat(portal).st_mode)
    assert DELETE_DIR not in os.listdir(bd)
    assert os.listdir(portal) == []
    for flags in (os.O_WRONLY | os.O_CREAT, os.O_WRONLY | os.O_CREAT | os.O_EXCL):
        path = os.path.join(bd, f"delete_create_{flags}")
        command = os.path.join(portal, os.path.basename(path))
        for _ in range(2):
            put(path, b"old", excl=True)
            # An uncommitted close (including duplicated fd FLUSH) does nothing.
            abandoned = os.open(command, flags)
            os.close(os.dup(abandoned))
            os.close(abandoned)
            assert get(path) == b"old"
            reader = os.open(path, os.O_RDONLY)
            assert os.pread(reader, 3, 0) == b"old"
            fd = os.open(command, flags)
            try:
                assert stat.S_ISREG(os.fstat(fd).st_mode)
                assert get(path) == b"old"
                with expect_errno(errno.ENOENT):
                    os.stat(command)
                with expect_errno(errno.EPERM, errno.EACCES):
                    os.open(f"/proc/self/fd/{fd}", os.O_WRONLY)
                # Concurrent syncs of the same session share one outcome.
                with concurrent.futures.ThreadPoolExecutor(max_workers=8) as pool:
                    list(pool.map(lambda _: os.fsync(fd), range(16)))
                assert not os.path.exists(path)
                with expect_errno(errno.ESTALE):
                    os.pread(reader, 3, 0)
                put(path, b"new", excl=True)
                os.fsync(fd)
                os.fdatasync(fd)
                os.close(os.dup(fd))
                assert get(path) == b"new"
            finally:
                os.close(reader)
                os.close(fd)
            assert get(path) == b"new"
            delete_blob(command)
            assert not os.path.exists(path)
            # An absent-target commit is sealed too, even after recreation.
            fd = os.open(command, flags)
            try:
                os.fdatasync(fd)
                put(path, b"survive", excl=True)
                os.fsync(fd)
                assert get(path) == b"survive"
            finally:
                os.close(fd)
            os.unlink(path)


def test_delete_lookup_and_flags(bd):
    path = os.path.join(bd, "delete_flags")
    command = os.path.join(bd, DELETE_DIR, "delete_flags")
    put(path, b"keep", excl=True)
    for flags in (os.O_RDONLY, os.O_WRONLY, os.O_PATH):
        with expect_errno(errno.ENOENT):
            os.open(command, flags)
    for flags in (os.O_RDONLY, os.O_RDWR, os.O_WRONLY | os.O_TRUNC, os.O_WRONLY | os.O_APPEND):
        with expect_errno(errno.EPERM, errno.EACCES):
            os.open(command, flags | os.O_CREAT)
        assert get(path) == b"keep"
    # O_EXCL concerns the private session, not existence of the real blob.
    first = os.open(command, os.O_WRONLY | os.O_CREAT | os.O_EXCL)
    second = os.open(command, os.O_WRONLY | os.O_CREAT | os.O_EXCL)
    try:
        assert os.fstat(first).st_ino != os.fstat(second).st_ino
        for fd in (first, second):
            with expect_errno(errno.EPERM, errno.EBADF):
                os.write(fd, b"unsupported")
        with expect_errno(errno.ENOENT):
            os.stat(command)
    finally:
        os.close(first)
        os.close(second)
    assert get(path) == b"keep"
    with expect_errno(errno.EPERM, errno.ENOENT):
        os.unlink(command)
    with expect_errno(errno.EPERM):
        os.open(os.path.join(bd, DELETE_DIR, ".hf3fs_reserved"), os.O_WRONLY | os.O_CREAT)
    with expect_errno(errno.ENAMETOOLONG):
        os.open(os.path.join(bd, DELETE_DIR, "x" * 256), os.O_WRONLY | os.O_CREAT)
    os.unlink(path)


def test_delete_parallel(bd):
    portal = os.path.join(bd, DELETE_DIR)
    names = [f"delete_parallel_{i}" for i in range(32)]
    for name in names:
        put(os.path.join(bd, name), b"delete", excl=True)

    def delete(name):
        delete_blob(os.path.join(portal, name))

    with concurrent.futures.ThreadPoolExecutor(max_workers=16) as pool:
        # Include concurrent deletes of the same name: losers succeed too.
        list(pool.map(delete, names + names))
    for name in names:
        assert not os.path.exists(os.path.join(bd, name))


def test_delete_dirfd(bd):
    workdir = os.path.dirname(bd)
    before = os.path.join(workdir, "delete_dirfd_before")
    after = os.path.join(workdir, "delete_dirfd_after")
    create_blob_dir(workdir, os.path.basename(before))
    dh = os.open(os.path.join(before, DELETE_DIR), os.O_RDONLY | os.O_DIRECTORY)
    try:
        put(os.path.join(before, "entry"), b"delete after rename", excl=True)
        os.rename(before, after)
        delete_blob("entry", dir_fd=dh)
        assert not os.path.exists(os.path.join(after, "entry"))
        os.rmdir(after)
    finally:
        os.close(dh)


def test_portal_permission_refresh(bd, entry_timeout, peer_workdir=None):
    """Refresh retained portals; existing sessions retain CREATE-time authority."""
    if os.geteuid() == 0:
        print("  skipped: root bypasses permission bits", flush=True)
        return
    workdir = os.path.dirname(bd)
    name = "portal_acl_remote" if peer_workdir else "portal_acl_local"
    create_blob_dir(workdir, name, perm=0o755)
    directory = os.path.join(workdir, name)
    target = os.path.join(directory, "victim")
    put(target, b"keep", excl=True)
    update_path = os.path.join(peer_workdir, name) if peer_workdir else directory
    with contextlib.ExitStack() as stack:
        def opened(path, flags):
            fd = os.open(path, flags)
            stack.callback(os.close, fd)
            return fd

        put_dirfd = opened(os.path.join(directory, ATOMIC_PUT_DIR), os.O_RDONLY | os.O_DIRECTORY)
        delete_dirfd = opened(os.path.join(directory, DELETE_DIR), os.O_RDONLY | os.O_DIRECTORY)
        commandfd = opened(os.path.join(directory, DELETE_DIR, "victim"), os.O_WRONLY | os.O_CREAT)
        assert os.fstat(commandfd).st_mode & stat.S_IWUSR
        try:
            os.chmod(update_path, 0o555)
            if peer_workdir:
                # The test mounts use the default 60s revalidation interval.
                # Only fstat the retained virtual dirfd: a real-parent stat
                # here would hide a missing virtual-only refresh path.
                deadline = time.monotonic() + 65 + entry_timeout
                while stat.S_IMODE(os.fstat(put_dirfd).st_mode) != 0o555:
                    assert time.monotonic() < deadline, "remote portal ACL did not refresh"
                    time.sleep(0.1)
            else:
                assert stat.S_IMODE(os.fstat(put_dirfd).st_mode) == 0o555
            assert stat.S_IMODE(os.fstat(delete_dirfd).st_mode) == 0o555
            with expect_errno(errno.EACCES, errno.EPERM):
                os.open("denied", os.O_CREAT | os.O_WRONLY, dir_fd=put_dirfd)

            with expect_errno(errno.EACCES, errno.EPERM):
                os.open("victim", os.O_WRONLY | os.O_CREAT, dir_fd=delete_dirfd)
            assert get(target) == b"keep"
            # Existing fd authority, like a put, survives a later chmod.
            assert os.fstat(commandfd).st_mode & stat.S_IWUSR
            os.fsync(commandfd)
            assert not os.path.exists(target)
        finally:
            os.chmod(directory, 0o755)

        assert stat.S_IMODE(os.fstat(put_dirfd).st_mode) == 0o755
        fd = os.open("allowed", os.O_CREAT | os.O_WRONLY, dir_fd=put_dirfd)
        try:
            os.write(fd, b"allowed")
            os.fsync(fd)
        finally:
            os.close(fd)
        put(target, b"new grant", excl=True)
        delete_blob("victim", dir_fd=delete_dirfd)
        assert not os.path.exists(target)
        os.unlink(os.path.join(directory, "allowed"))
    os.rmdir(directory)


def test_readdir(bd):
    workdir = os.path.dirname(bd)
    create_blob_dir(workdir, "lsdir")
    d = os.path.join(workdir, "lsdir")
    # enough entries with long names to force the virtual-dir paging pipeline
    # through several READDIR round trips (one kernel buffer holds ~4KB)
    names = {f"blob-{i:04d}-" + "x" * 56 for i in range(128)}
    for n in sorted(names):
        put(os.path.join(d, n), n.encode(), excl=True)
    assert set(os.listdir(d)) == names
    # d_ino == st_ino while the dir handle pins the snapshot bindings
    with os.scandir(d) as it:
        seen = set()
        for ent in it:
            assert ent.is_file() and not ent.is_dir()
            st = os.stat(ent.path)
            assert ent.inode() == st.st_ino, (ent.name, hex(ent.inode()), hex(st.st_ino))
            assert blob_ino_tag(st.st_ino) == 0x9
            assert st.st_size == len(ent.name)
            seen.add(ent.name)
        assert seen == names
    for n in names:
        os.unlink(os.path.join(d, n))
    os.rmdir(d)


def test_readdirplus_replay(bd):
    """Rewinding a directory must not replay old attrs into an existing inode.

    Use raw getdents64 to preserve one FUSE directory handle across mutations.
    Check fstat before path stat: entry_timeout=0 alone could hide stale attrs
    by making path stat LOOKUP again, while the existing fd still sees them.
    """
    parent = os.path.dirname(bd)
    create_blob_dir(parent, "readdirplus_replay")
    directory = os.path.join(parent, "readdirplus_replay")
    path = os.path.join(directory, "obj")
    libc = ctypes.CDLL(None, use_errno=True)
    libc.getdents64.argtypes = [ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t]
    libc.getdents64.restype = ctypes.c_ssize_t

    def rewind_and_read(fd):
        os.lseek(fd, 0, os.SEEK_SET)  # READDIRPLUS in AUTO mode at position 0
        buf = ctypes.create_string_buffer(4096)
        n = libc.getdents64(fd, buf, len(buf))
        if n < 0:
            code = ctypes.get_errno()
            raise OSError(code, os.strerror(code))
        assert n > 0
        names = set()
        off = 0
        while off < n:
            reclen = struct.unpack_from("=H", buf.raw, off + 16)[0]
            assert reclen >= 20 and off + reclen <= n
            names.add(buf.raw[off + 19:off + reclen].split(b"\0", 1)[0])
            off += reclen
        assert b"obj" in names

    put(path, b"old", excl=True)
    dfd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
    rfd = os.open(path, os.O_RDONLY)
    try:
        rewind_and_read(dfd)
        put(path, b"N" * 8192)
        assert os.fstat(rfd).st_size == 8192
        for _ in range(2):
            rewind_and_read(dfd)
            assert os.fstat(rfd).st_size == 8192

        os.unlink(path)
        rewind_and_read(dfd)  # the old name is allowed in this directory snapshot
        with expect_errno(errno.ENOENT):
            os.stat(path)
        put(path, b"recreated", excl=True)
        current = os.stat(path)
        rewind_and_read(dfd)
        observed = os.stat(path)
        assert observed.st_ino == current.st_ino
        assert observed.st_size == len(b"recreated")
        assert get(path) == b"recreated"
    finally:
        os.close(rfd)
        os.close(dfd)
        if os.path.exists(path):
            os.unlink(path)
        os.rmdir(directory)


def test_fsync_commit_seal(bd):
    """write + fsync + close, the common durable-write shape: fsync is the
    commit point AND a final seal - not a checkpoint."""
    p = os.path.join(bd, "obj_fsync_seal")
    data = pattern(8192, seed=12)
    fd = os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    try:
        os.pwrite(fd, data, 0)
        os.fsync(fd)
        assert os.stat(p).st_size == len(data)  # visible before close
        with expect_errno(errno.EPERM):
            os.pwrite(fd, b"more", len(data))  # sealed for good
    finally:
        os.close(fd)  # replays the ok seal
    assert get(p) == data


def test_cp_tar(bd, workdir, noop_setattr=True):
    """the compatibility promise: plain cp/tar sequential drops work;
    attribute restoration succeeds with noop_setattr=true and fails with false,
    while the data lands in either case (setattr-compat)."""
    data = pattern((1 << 20) + 77, seed=11)
    src = os.path.join(workdir, "cp_src")
    with open(src, "wb") as f:
        f.write(data)

    dst = os.path.join(bd, "obj_cp")
    subprocess.run(["cp", src, dst], check=True)
    assert get(dst) == data

    # cp onto an existing blob: a real tool driving the OPEN-path O_TRUNC replace
    rev = data[::-1]
    with open(src, "wb") as f:
        f.write(rev)
    subprocess.run(["cp", src, dst], check=True)
    assert get(dst) == rev

    # copy out of the blob dir
    out = os.path.join(workdir, "cp_out")
    subprocess.run(["cp", dst, out], check=True)
    with open(out, "rb") as f:
        assert f.read() == rev

    # cp -p: attribute restoration follows noop_setattr; data always commits.
    pdst = os.path.join(bd, "obj_cp_p")
    r = subprocess.run(["cp", "-p", src, pdst], capture_output=True)
    assert (r.returncode == 0) == noop_setattr, (r.returncode, r.stderr)
    assert get(pdst) == rev

    # tar -x: extraction succeeds; attribute restoration follows noop_setattr.
    tarball = os.path.join(workdir, "t.tar")
    subprocess.run(["tar", "-cf", tarball, "-C", workdir, "cp_src"], check=True)
    r = subprocess.run(["tar", "-xf", tarball, "-C", bd], capture_output=True)
    assert (r.returncode == 0) == noop_setattr, (r.returncode, r.stderr)
    assert get(os.path.join(bd, "cp_src")) == rev

    # appending redirection is refused loudly (O_APPEND), never mangled
    r = subprocess.run(["bash", "-c", f"echo x >> {dst}"], capture_output=True)
    assert r.returncode != 0
    assert get(dst) == rev

    os.unlink(src)
    os.unlink(out)
    os.unlink(tarball)


def test_sparse_out_of_order(bd):
    """puts accept any offset in any order, holes read back zero-filled."""
    p = os.path.join(bd, "obj_sparse")
    tail = pattern(4096, seed=8)
    head = pattern(4096, seed=9)
    fd = os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    try:
        os.pwrite(fd, tail, 1 << 20)  # out of order: the tail lands first
        os.pwrite(fd, head, 0)
    finally:
        os.close(fd)
    assert os.stat(p).st_size == (1 << 20) + 4096
    data = get(p)
    assert data[:4096] == head
    assert data[4096 : 1 << 20] == b"\x00" * ((1 << 20) - 4096)
    assert data[1 << 20 :] == tail


def test_threaded_parallel_put(bd):
    """threads share the fd table, hence the lock_owner: a multi-threaded
    uploader on one fd is a single owner and just works."""
    p = os.path.join(bd, "obj_threads")
    data = pattern(4 << 20, seed=7)
    step = 1 << 19
    fd = os.open(p, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    try:

        def slice_writer(off):
            end = min(off + step, len(data))
            while off < end:
                off += os.pwrite(fd, data[off:end], off)

        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            list(pool.map(slice_writer, range(0, len(data), step)))
    finally:
        os.close(fd)
    assert os.stat(p).st_size == len(data)
    assert get(p) == data


def test_python_file_io(bd, workdir):
    """buffered python writes and shutil.copyfile (the sendfile fast path)."""
    p = os.path.join(bd, "obj_buffered")
    data = pattern(1 << 20, seed=10)
    with open(p, "wb") as f:  # buffered 'wb' -> the CREATE kReplace session
        for off in range(0, len(data), 4096):
            f.write(data[off : off + 4096])
    assert get(p) == data

    src = os.path.join(workdir, "shutil_src")
    with open(src, "wb") as f:
        f.write(data)
    q = os.path.join(bd, "obj_shutil")
    shutil.copyfile(src, q)
    assert get(q) == data
    out = os.path.join(workdir, "shutil_out")
    shutil.copyfile(p, out)
    with open(out, "rb") as f:
        assert f.read() == data
    os.unlink(src)
    os.unlink(out)


def test_mmap_unsupported(bd):
    """v1 blobs are direct_io, no page cache: shared mmap is ENODEV -
    fixed as a test so readers do not silently start depending on it."""
    p = os.path.join(bd, "obj_mmap")
    put(p, b"m" * 4096, excl=True)
    fd = os.open(p, os.O_RDONLY)
    try:
        with expect_errno(errno.ENODEV):
            mmap.mmap(fd, 4096, prot=mmap.PROT_READ)  # flags=MAP_SHARED
    finally:
        os.close(fd)


def test_nested_blob_dir_rejected(bd):
    """no directories of any kind inside a blob dir, the create ioctl included."""
    with expect_errno(errno.ENOTSUP, errno.EPERM):
        create_blob_dir(bd, "nested")
    assert not os.path.exists(os.path.join(bd, "nested"))


def test_dir_rename_publishes(workdir):
    """entry renames are banned, so publish-by-directory-rename is THE staging
    pattern - the dir identity op stays a plain meta rename."""
    create_blob_dir(workdir, "mv_src")
    src = os.path.join(workdir, "mv_src")
    put(os.path.join(src, "obj"), b"movable", excl=True)
    dst = os.path.join(workdir, "mv_dst")
    os.rename(src, dst)
    assert get(os.path.join(dst, "obj")) == b"movable"
    with expect_errno(errno.ENOENT):
        os.stat(os.path.join(src, "obj"))
    # rename-replace over a blob dir is refused outright: meta does not (yet)
    # probe storage for blob emptiness, so it never hands the dir to the
    # tombstone GC via rename.
    other = os.path.join(workdir, "mv_other")
    os.mkdir(other)
    with expect_errno(errno.ENOTEMPTY):
        os.rename(other, dst)
    os.rmdir(other)
    os.unlink(os.path.join(dst, "obj"))
    os.rmdir(dst)


def test_owner_permission_bits(bd, entry_timeout):
    """Disabled: ordinary blob entry vinos retain their own ACL snapshots.

    Directory observations now refresh the real inode and put/delete portals,
    but existing ordinary BlobInodeState ACLs still refresh only at binding or
    generation changes. This broader test also requires revoking replacement
    opens on retained ordinary entries; portal coverage is separate below.
    """
    return


def test_cross_mount(bd, peer_workdir, entry_timeout):
    """the multi-client shape: producer on this mount, consumer on a
    second blob-enabled mount over the same tree."""
    peer_bd = os.path.join(peer_workdir, os.path.basename(bd))
    p = os.path.join(bd, "obj_x")
    pp = os.path.join(peer_bd, "obj_x")

    # the peer's pre-commit miss must leave no negative residue, and a
    # fresh name is visible cross-mount immediately - no timeout to wait out
    with expect_errno(errno.ENOENT):
        os.stat(pp)
    data = pattern(1 << 20, seed=13)
    put(p, data, excl=True)
    st = os.stat(pp)
    assert st.st_size == len(data)
    assert get(pp) == data
    assert "obj_x" in os.listdir(peer_bd)
    peer_ino = st.st_ino

    # remote replace: the peer's pinned read fd sees the old generation whole
    # or ESTALE - never a mix; its path view converges to the new
    # generation on the same retained vino within the entry/attr timeout
    rfd = os.open(pp, os.O_RDONLY)
    try:
        assert os.pread(rfd, 4096, 0) == data[:4096]  # first read pins the generation
        new = pattern((1 << 19) + 11, seed=14)
        wfd = os.open(p, os.O_WRONLY | os.O_TRUNC)
        off = 0
        while off < len(new):
            off += os.pwrite(wfd, new[off:], off)
        os.close(wfd)
        time.sleep(entry_timeout + 1)
        st2 = os.stat(pp)
        assert st2.st_size == len(new)
        assert get(pp) == new
        assert st2.st_ino == peer_ino, hex(peer_ino)
        try:
            stale = b""
            while len(stale) < len(data):
                b = os.pread(rfd, 1 << 20, len(stale))
                assert b, "short read of the pinned old generation"
                stale += b
            assert stale == data  # the whole old generation ...
        except OSError as ex:
            assert ex.errno == errno.ESTALE, ex  # ... or ESTALE, never a mix
    finally:
        os.close(rfd)

    # remote unlink converges within the same window
    os.unlink(p)
    time.sleep(entry_timeout + 1)
    with expect_errno(errno.ENOENT):
        os.stat(pp)
    assert "obj_x" not in os.listdir(peer_bd)


def test_cross_mount_reopen_after_delete(bd, peer_workdir):
    """A retained normal vino must discover remote recreation when reopened directly."""
    name = "reopen_after_portal_delete"
    path = os.path.join(bd, name)
    peer = os.path.join(peer_workdir, os.path.basename(bd), name)
    put(path, b"old", excl=True)
    held = os.open(path, os.O_RDONLY)
    ino = os.fstat(held).st_ino
    pinned = f"/proc/self/fd/{held}"
    try:
        delete_blob(os.path.join(bd, DELETE_DIR, name))
        # Still absent: a direct reopen must fail without creating a read session.
        with expect_errno(errno.ENOENT):
            os.close(os.open(pinned, os.O_RDONLY))
        put(peer, b"recreated on the other mount", excl=True)
        # No path lookup or fstat on the retained inode before reopening it.
        # /proc bypasses the real-name dentry and addresses that same vino.
        reopened = os.open(pinned, os.O_RDONLY)
        try:
            assert os.fstat(reopened).st_ino == ino
            assert os.pread(reopened, 128, 0) == b"recreated on the other mount"
        finally:
            os.close(reopened)
        named = os.open(path, os.O_RDONLY)
        try:
            assert os.pread(named, 128, 0) == b"recreated on the other mount"
        finally:
            os.close(named)
    finally:
        os.close(held)
        if os.path.exists(peer):
            os.unlink(peer)


def test_cross_mount_getattr_without_read(bd, peer_workdir, attr_timeout):
    """Only fstat on retained consumer fds: no data reads or renewed path lookups."""
    name = "getattr_without_read"
    path = os.path.join(bd, name)
    peer = os.path.join(peer_workdir, os.path.basename(bd), name)
    writer = open_atomic(peer)
    reader = None
    initial = b"initial contents"
    try:
        assert os.write(writer, initial) == len(initial)
        os.fsync(writer)
        reader = os.open(peer, os.O_RDONLY)
        ino = os.fstat(reader).st_ino
        assert os.fstat(reader).st_size == len(initial)
        for payload in (b"", b"replacement contents" * 10, b"short"):
            put(path, payload)  # a different mount changes storage, not the consumer's cache
            time.sleep(attr_timeout + 1)
            current = os.fstat(reader)
            assert current.st_ino == ino
            assert current.st_size == len(payload)
            assert os.fstat(writer).st_size == len(initial)
        os.unlink(path)
        time.sleep(attr_timeout + 1)
        with expect_errno(errno.ENOENT):
            os.fstat(reader)
        assert os.fstat(writer).st_size == len(initial)  # private GETATTR never revalidates the name
        put(path, b"recreated", excl=True)
        time.sleep(attr_timeout + 1)
        current = os.fstat(reader)
        assert current.st_ino == ino
        assert current.st_size == len(b"recreated")
        assert os.fstat(writer).st_size == len(initial)
    finally:
        if reader is not None:
            os.close(reader)
        os.close(writer)
        if os.path.exists(path):
            os.unlink(path)


def test_cross_mount_lazy_read(bd, peer_workdir, revalidate, attr_timeout):
    """Remote replacement exercises recovery with a stale hint and each policy's EOF boundary."""
    peer_bd = os.path.join(peer_workdir, os.path.basename(bd))
    for old, new, offset in [(b"", b"new data", 0),
                             (b"old", b"replacement", 3),
                             (b"old", b"longer replacement", 0),
                             (b"old data", b"new", 0),
                             (b"old data", b"", 0)]:
        path = os.path.join(bd, "obj_lazy")
        peer = os.path.join(peer_bd, "obj_lazy")
        put(path, old)
        assert get(peer) == old
        fd = os.open(peer, os.O_RDONLY)
        try:
            before = os.fstat(fd)  # must not fix this fd's generation
            put(path, new)
            cached_eof = not revalidate and offset >= len(old)
            expected = b"" if cached_eof else new[offset:]
            # Do not stat or look up the consumer name after the remote write:
            # false must recover through the failed data read, not a refreshed hint.
            assert os.pread(fd, 64, offset) == expected
            if cached_eof:
                # No data IO means no diagnosis in lazy mode. GETATTR can refresh
                # public attrs later, but it cannot change this fd's selected version.
                time.sleep(attr_timeout + 1)
            after = os.fstat(fd)
            assert after.st_ino == before.st_ino
            assert after.st_size == len(new)
            if cached_eof and old:
                with expect_errno(errno.ESTALE):
                    os.pread(fd, 1, 0)
            else:
                assert os.pread(fd, 1, len(new)) == b""
            if cached_eof and not old:
                assert os.pread(fd, 64, 0) == b""  # fixed empty version survives attr refresh
        finally:
            os.close(fd)
        # A new reader uses the refreshed hint, independently of the old fd's pin.
        assert get(peer) == new


def test_cross_mount_shared_inode_attributes(bd, peer_workdir, entry_timeout):
    """A new reader refreshes shared attrs without changing another fd's data pin."""
    peer = os.path.join(peer_workdir, os.path.basename(bd), "shared_read_attrs")
    path = os.path.join(bd, "shared_read_attrs")
    put(path, b"old", excl=True)
    first = os.open(peer, os.O_RDONLY)
    second = None
    try:
        assert os.pread(first, 3, 0) == b"old"
        ino = os.fstat(first).st_ino
        second = os.open(peer, os.O_RDONLY)
        assert os.fstat(second).st_ino == ino
        put(path, b"replacement contents")
        assert os.pread(second, 64, 0) == b"replacement contents"
        for fd in (first, second):
            assert os.fstat(fd).st_ino == ino
            assert os.fstat(fd).st_size == len(b"replacement contents")
        with expect_errno(errno.ESTALE):
            os.pread(first, 3, 0)
        assert os.fstat(second).st_size == len(b"replacement contents")
        # A real path lookup also keeps the same retained name identity.
        time.sleep(entry_timeout + 1)
        fresh = os.open(peer, os.O_RDONLY)
        try:
            assert os.fstat(fresh).st_ino == ino
            assert os.fstat(fresh).st_size == len(b"replacement contents")
            assert os.pread(fresh, 64, 0) == b"replacement contents"
            assert os.fstat(second).st_ino == ino
        finally:
            os.close(fresh)
    finally:
        os.close(first)
        if second is not None:
            os.close(second)
        os.unlink(path)


def test_replace_after_remote_rebind(bd, peer_workdir, entry_timeout):
    """An OPEN writer commits after a remote replacement refreshed its name."""
    path = os.path.join(bd, "rebound_replace")
    peer = os.path.join(peer_workdir, os.path.basename(bd), "rebound_replace")
    put(path, b"original", excl=True)
    fd = os.open(path, os.O_WRONLY | os.O_TRUNC)
    try:
        original_ino = os.fstat(fd).st_ino
        put(peer, b"remote replacement")
        time.sleep(entry_timeout + 1)
        rebound = os.stat(path)
        assert rebound.st_ino == original_ino
        assert get(path) == b"remote replacement"
        payload = b"last local commit" * 100
        assert os.write(fd, payload) == len(payload)
        os.fsync(fd)
        # No timeout after our own commit: the shared inode exposes the new attrs.
        assert os.fstat(fd).st_size == len(payload)
        assert os.stat(path).st_size == len(payload)
        assert get(path) == payload
    finally:
        os.close(fd)
    assert get(path) == payload
    os.unlink(path)


def test_atomic_put_retained_inode_after_remote_rebind(bd, peer_workdir, entry_timeout):
    """Remote and local publications share the normal inode; writer P is private."""
    path = os.path.join(bd, "atomic_retained_inode")
    peer = os.path.join(peer_workdir, os.path.basename(bd), os.path.basename(path))
    put(path, b"old", excl=True)
    reader = os.open(path, os.O_RDONLY)
    writer = open_atomic(path)
    try:
        cached_ino = os.fstat(reader).st_ino
        assert os.pread(reader, 3, 0) == b"old"  # fix the data version before replacement
        writer_ino = os.fstat(writer).st_ino
        assert cached_ino != writer_ino
        put(peer, b"remote replacement")
        time.sleep(entry_timeout + 1)
        rebound = os.stat(path)
        assert rebound.st_ino == cached_ino
        assert os.fstat(reader).st_size == len(b"remote replacement")
        pinned = f"/proc/self/fd/{reader}"
        reopened = os.open(pinned, os.O_RDONLY)
        try:
            assert os.pread(reopened, 64, 0) == b"remote replacement"
        finally:
            os.close(reopened)
        payload = b"local atomic replacement" * 512
        assert os.write(writer, payload) == len(payload)
        os.fsync(writer)
        # No wait or cache eviction after commit. Checking A first detects the
        # omission even if a subsequent real-path LOOKUP refreshes the slot.
        current = os.fstat(reader)
        assert current.st_ino == cached_ino
        assert current.st_size == len(payload)
        assert os.fstat(writer).st_size == len(payload)
        assert os.stat(path).st_size == len(payload)
        assert get(path) == payload
        # Reopening A must use its newly published state, even though the
        # original reader still pins the displaced generation below.
        reopened = os.open(pinned, os.O_RDONLY)
        try:
            assert os.fstat(reopened).st_ino == cached_ino
            assert os.pread(reopened, len(payload), 0) == payload
        finally:
            os.close(reopened)
        with expect_errno(errno.ESTALE):
            os.pread(reader, 3, 0)
        assert_hidden(path)
    finally:
        os.close(writer)
        os.close(reader)
        os.unlink(path)


def test_read_validation_config(bd):
    """Hot changes select new read handles; existing handles retain their policy."""
    mount = bd
    while not os.path.isdir(os.path.join(mount, "3fs-virt", "set-conf")):
        parent = os.path.dirname(mount)
        assert parent != mount, "could not locate 3fs-virt/set-conf"
        mount = parent
    key = "sys.blob_dir.revalidate_on_first_read"
    config = os.path.join(mount, "3fs-virt", "set-conf", key)
    previous = os.readlink(os.path.join(mount, "3fs-virt", "get-conf", key))
    path = os.path.join(bd, "read_validation_config")
    handles = []
    try:
        for old in (b"", b"old"):
            for final_setting in ("true", "false"):
                put(path, old)
                os.symlink("true", config)
                checked = os.open(path, os.O_RDONLY)
                handles.append(checked)
                os.symlink("false", config)
                cached = os.open(path, os.O_RDONLY)
                handles.append(cached)
                os.symlink(final_setting, config)
                put(path, b"new contents")
                assert os.pread(checked, 64, 0) == b"new contents"
                # Local commit updates the dynamic hint, including an empty old blob.
                assert os.pread(cached, 64, 0) == b"new contents"
                put(path, b"third version")
                with expect_errno(errno.ESTALE):
                    os.pread(cached, 64, 0)  # selected readers never switch again
                for fd in handles:
                    os.close(fd)
                handles.clear()
    finally:
        for fd in handles:
            os.close(fd)
        os.symlink(previous, config)
        if os.path.exists(path):
            os.unlink(path)


def test_read_errno_compatibility(bd):
    """Map errors after recovery; hot changes also apply to already-open fds."""
    mount = bd
    while not os.path.isdir(os.path.join(mount, "3fs-virt", "set-conf")):
        parent = os.path.dirname(mount)
        assert parent != mount, "could not locate 3fs-virt/set-conf"
        mount = parent
    validation = "sys.blob_dir.revalidate_on_first_read"
    compatibility = "sys.blob_dir.estale_as_enoent"
    previous = {key: os.readlink(os.path.join(mount, "3fs-virt", "get-conf", key))
                for key in (validation, compatibility)}

    def configure(key, value):
        os.symlink(value, os.path.join(mount, "3fs-virt", "set-conf", key))

    def check_stale(fd):
        for enabled, expected in [("true", errno.ENOENT), ("false", errno.ESTALE),
                                  ("true", errno.ENOENT)]:
            configure(compatibility, enabled)
            with expect_errno(expected):
                os.pread(fd, 64, 0)

    path = os.path.join(bd, "read_errno_compatibility")
    try:
        for revalidate in ("false", "true"):
            configure(validation, revalidate)
            for compatible in ("true", "false"):
                configure(compatibility, compatible)
                put(path, b"old")
                fd = os.open(path, os.O_RDONLY)
                try:
                    put(path, b"new contents")
                    # ENOENT compatibility must not hide the internal ESTALE from
                    # first-read recovery, including with validation disabled.
                    assert os.pread(fd, 64, 0) == b"new contents"
                    put(path, b"third version")
                    check_stale(fd)  # this fd must remain pinned to the second version
                finally:
                    os.close(fd)
        writer = os.open(path, os.O_RDWR | os.O_TRUNC)
        try:
            assert os.write(writer, b"writer contents") == len(b"writer contents")
            os.fsync(writer)
            put(path, b"replacement")
            check_stale(writer)  # committed O_RDWR reads use the same errno policy
        finally:
            os.close(writer)
    finally:
        for key, value in previous.items():
            configure(key, value)
        if os.path.exists(path):
            os.unlink(path)


def test_commits_check_deleted_directory(bd):
    """Open puts can keep writing after directory deletion, but their commits must fail."""
    workdir = os.path.dirname(bd)
    mount = workdir
    while not os.path.isdir(os.path.join(mount, "3fs-virt", "set-conf")):
        parent = os.path.dirname(mount)
        assert parent != mount, "could not locate 3fs-virt/set-conf"
        mount = parent
    key = "usr.attr_timeout"
    config = os.path.join(mount, "3fs-virt", "set-conf", key)
    previous = os.readlink(os.path.join(mount, "3fs-virt", "get-conf", key))
    directory = os.path.join(workdir, "liveness_deleted")
    writers = []
    empty_writers = []
    dirfd = None
    deletefd = None
    delete_session = None
    os.symlink("0", config)
    try:
        create_blob_dir(workdir, "liveness_deleted")
        dirfd = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
        deletefd = os.open(os.path.join(directory, DELETE_DIR), os.O_RDONLY | os.O_DIRECTORY)
        delete_session = os.open("first", os.O_WRONLY | os.O_CREAT, dir_fd=deletefd)
        for name in ["first", "second", "atomic"]:
            path = os.path.join(directory, name)
            fd = (open_atomic(path, os.O_EXCL) if name == "atomic" else
                  os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL))
            writers.append(fd)
            assert os.pwrite(fd, b"pending", 0) == 7
        for name in ("empty_fsync", "empty_write"):
            empty_writers.append(os.open(os.path.join(directory, name), os.O_WRONLY | os.O_CREAT | os.O_TRUNC))
        # No put has an index yet, so the directory is still empty.
        os.rmdir(directory)
        # With attr_timeout=0 this reaches GETATTR, whose tombstone/ENOENT
        # invalidates the positive cache without touching any put session.
        try:
            os.fstat(dirfd)
        except OSError as ex:
            assert ex.errno == errno.ENOENT, ex
        with expect_errno(errno.ENOENT):
            os.open("first", os.O_WRONLY | os.O_CREAT, dir_fd=deletefd)
        for _ in range(2):
            with expect_errno(errno.ENOENT):
                os.fsync(delete_session)
        for fd in empty_writers:
            # dup-close issues a zero-write AUTO FLUSH while keeping the open alive.
            # Both the initial failure and a later flush must report the real error.
            for _ in range(2):
                with expect_errno(errno.ENOENT):
                    os.close(os.dup(fd))
        with expect_errno(errno.ENOENT):
            os.fsync(empty_writers[0])  # must not seal a failed empty commit as success
        with expect_errno(errno.EPERM):
            os.pwrite(empty_writers[1], b"continued", 0)  # the failed flush already sealed the handle
        with expect_errno(errno.ENOENT):
            os.fsync(empty_writers[1])  # replay the flush error, not a fresh commit
        for fd in writers:
            assert os.pwrite(fd, b"continued", 7) == 9
            with expect_errno(errno.ENOENT):
                os.fsync(fd)
    finally:
        for fd in writers + empty_writers:
            with contextlib.suppress(OSError):  # close can replay the failed commit
                os.close(fd)
        if dirfd is not None:
            os.close(dirfd)
        if delete_session is not None:
            os.close(delete_session)
        if deletefd is not None:
            os.close(deletefd)
        os.symlink(previous, config)
        if os.path.isdir(directory):
            for name in os.listdir(directory):
                os.unlink(os.path.join(directory, name))
            os.rmdir(directory)


def test_name_recreation_and_private_commit_attrs(bd):
    for atomic, private_first in ((False, False), (False, True), (True, False), (True, True)):
        path = os.path.join(bd, f"name_recreation_{atomic}_{private_first}")
        target = os.path.join(bd, ATOMIC_PUT_DIR, os.path.basename(path)) if atomic else path
        flags = os.O_CREAT | os.O_RDWR | (0 if atomic else os.O_EXCL)
        writer = os.open(target, flags)
        lazy = fixed = sibling = None
        try:
            assert os.write(writer, b"first") == 5
            os.fsync(writer)
            assert os.fstat(writer).st_size == 5
            # Dup keeps the original session; reopening a private inode creates none.
            duplicate = os.dup(writer)
            try:
                assert os.pread(duplicate, 5, 0) == b"first"
            finally:
                os.close(duplicate)
            for reopen_flags in (os.O_RDONLY, os.O_WRONLY | os.O_TRUNC, os.O_RDWR | os.O_TRUNC):
                with expect_errno(errno.ENOENT):
                    os.close(os.open(f"/proc/self/fd/{writer}", reopen_flags))
            lazy = os.open(path, os.O_RDONLY)
            fixed = os.open(path, os.O_RDONLY)
            sibling = os.open(path, os.O_RDONLY)
            ino = os.fstat(lazy).st_ino
            assert os.pread(fixed, 5, 0) == b"first"
            assert os.pread(sibling, 5, 0) == b"first"
            put(path, b"long replacement")
            assert os.stat(path).st_ino == ino
            assert os.fstat(lazy).st_size == len(b"long replacement")
            assert os.fstat(writer).st_size == 5
            first, other = (writer, fixed) if private_first else (fixed, writer)
            with expect_errno(errno.ESTALE):
                os.pread(first, 1, 0)
            assert os.pread(other, 1, 1000) == b""  # no stale broadcast across vinos
            with expect_errno(errno.ESTALE):
                os.pread(other, 1, 0)  # this fd makes its own data diagnosis
            for fd in (writer, fixed, sibling):
                with expect_errno(errno.ESTALE):
                    os.pread(fd, 1, 1000)
            os.unlink(path)
            assert os.fstat(writer).st_size == 5  # private attrs outlive the public name
            for fd in (lazy, fixed, sibling):
                with expect_errno(errno.ENOENT):
                    os.fstat(fd)
            put(path, b"recreated", excl=True)
            assert os.stat(path).st_ino == ino
            assert os.fstat(writer).st_size == 5
            assert os.pread(lazy, 64, 0) == b"recreated"
            with expect_errno(errno.ESTALE):
                os.pread(writer, 1, 0)  # never switches to the rebuilt name
        finally:
            for fd in (writer, lazy, fixed, sibling):
                if fd is not None:
                    os.close(fd)
            if os.path.exists(path):
                os.unlink(path)


def test_unlink_rmdir(bd, workdir):
    p = os.path.join(bd, "obj_unlink")
    put(p, b"bye", excl=True)
    with expect_errno(errno.ENOTEMPTY):  # rmdir precheck sees the blobs
        os.rmdir(bd)
    rfd = os.open(p, os.O_RDONLY)
    try:
        # Reopen the pinned vino directly, bypassing a pathname lookup that
        # would already reject an unlinked name. It is readable while live.
        pinned = f"/proc/self/fd/{rfd}"
        os.close(os.open(pinned, os.O_RDONLY))
        os.unlink(p)
        # Known deletion rejects new opens and attributes while retaining the inode.
        with expect_errno(errno.ENOENT):
            os.fstat(rfd)
        with expect_errno(errno.ENOENT):
            os.close(os.open(pinned, os.O_RDONLY))
    finally:
        os.close(rfd)
    with expect_errno(errno.ENOENT):
        os.stat(p)
    with expect_errno(errno.ENOENT):
        os.unlink(p)
    # drain everything the earlier tests committed, then rmdir succeeds
    for n in os.listdir(bd):
        os.unlink(os.path.join(bd, n))
    os.rmdir(bd)
    with expect_errno(errno.ENOENT):
        os.stat(bd)
    os.rmdir(os.path.join(workdir, "bd_layout"))


def leave_cross_mount_witness(workdir):
    """leave one committed blob behind: run.sh asserts a blob_dir-disabled
    mount browses the same directory as empty (gate semantics)."""
    create_blob_dir(workdir, "keep")
    put(os.path.join(workdir, "keep", "witness"), b"keep", excl=True)
    assert os.listdir(os.path.join(workdir, "keep")) == ["witness"]


@contextlib.contextmanager
def read_validation_policy(workdirs, value):
    """Set the policy before opening any readers; restore both mounts afterwards."""
    previous = {}
    try:
        for workdir in filter(None, workdirs):
            mount = os.path.realpath(workdir)
            while not os.path.isdir(os.path.join(mount, "3fs-virt", "set-conf")):
                parent = os.path.dirname(mount)
                assert parent != mount, "could not locate 3fs-virt/set-conf"
                mount = parent
            key = "sys.blob_dir.revalidate_on_first_read"
            config = os.path.join(mount, "3fs-virt", "set-conf", key)
            if config in previous:
                continue
            get_config = os.path.join(mount, "3fs-virt", "get-conf", key)
            previous[config] = os.readlink(get_config)
            os.symlink(value, config)
            assert os.readlink(get_config) == value
        yield
    finally:
        for config, value in previous.items():
            os.symlink(value, config)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("workdir", help="a normal directory on the mount under test")
    parser.add_argument("--expect-disabled", action="store_true",
                        help="only assert the create ioctl answers ENOTSUP")
    parser.add_argument("--check-disabled-rmdir", action="store_true",
                        help="assert the disabled mount cannot remove the nonempty witness directory")
    parser.add_argument("--perm-only", action="store_true",
                        help="only run put/get and attribute/tool checks plus the permission-bit "
                             "matrix; used by run.sh on the mount without "
                             "default_permissions, where the daemon-side "
                             "checkBlobAcl fallback does the judging")
    parser.add_argument("--noop-setattr", choices=("true", "false"), default="true",
                        help="expected blob_dir.noop_setattr setting on this mount")
    parser.add_argument("--peer", default=None,
                        help="the same workdir via a second blob-enabled mount, "
                             "enables the cross-mount tests")
    parser.add_argument("--entry-timeout", type=float, default=2.0,
                        help="the mount's entry/attr timeout, bounds remote convergence")
    parser.add_argument("--revalidate-on-first-read", choices=("false", "true"), default="false",
                        help="first-read policy to exercise on both mounts (default: production policy)")
    args = parser.parse_args()
    if args.expect_disabled or args.check_disabled_rmdir:
        run_tests(args)
    else:
        with read_validation_policy((args.workdir, args.peer), args.revalidate_on_first_read):
            print(f"- revalidate_on_first_read={args.revalidate_on_first_read}", flush=True)
            run_tests(args)


def run_tests(args):
    noop_setattr = args.noop_setattr == "true"

    workdir = os.path.realpath(args.workdir)
    os.makedirs(workdir, exist_ok=True)

    if args.check_disabled_rmdir:
        witness = os.path.join(workdir, "keep")
        assert os.getxattr(witness, "hf3fs.blob_dir") == b"1"
        assert "hf3fs.blob_dir" in os.listxattr(witness)
        with expect_errno(errno.ENOTEMPTY):
            os.rmdir(witness)
        return

    if args.expect_disabled:
        test_ioctl_gate_disabled(workdir)
        print("blob dir ioctl gate: ENOTSUP as expected")
        return

    if args.perm_only:
        bd = os.path.join(workdir, "bd")
        create_blob_dir(workdir, "bd", perm=0o755)
        print("- test_put_get_ryw", flush=True)
        test_put_get_ryw(bd)
        test_setattr_xattr(bd, noop_setattr)
        test_cp_tar(bd, workdir, noop_setattr)
        test_portal_permission_refresh(bd, args.entry_timeout)
        print("blob dir perm-only test finished")
        return

    bd = test_create_ioctl(workdir)
    test_create_ioctl_drops_negative_dentry(workdir)
    test_ioctl_readonly(workdir, bd)
    for test in [
        test_put_get_ryw,
        test_provisional_invisible,
        test_open_mode_matrix,
        test_read_write_session,
        test_excl_semantics,
        test_concurrent_wb,
        test_replace,
        test_read_validation_config,
        test_read_errno_compatibility,
        test_concurrent_replace,
        test_fsync_commit_seal,
        test_sparse_out_of_order,
        test_threaded_parallel_put,
        test_setattr_xattr,
        test_mmap_unsupported,
        test_nested_blob_dir_rejected,
        test_readdir,
        test_readdirplus_replay,
        test_shell_redirection,
        test_fork_and_dup,
        test_empty_publication_then_write,
        test_empty_publication_then_manual,
        test_empty_publication_seal_and_conflict,
        test_empty_close_write_race,
        test_kill_commits_partial,
        test_atomic_put_visibility,
        test_atomic_put_abort_and_empty,
        test_atomic_put_excl,
        test_atomic_put_dirfd,
        test_atomic_put_owner_and_failures,
        test_atomic_put_rejected_ops,
        test_delete_create,
        test_delete_lookup_and_flags,
        test_delete_parallel,
        test_delete_dirfd,
        test_manual_ioctl,
        test_manual_commit,
        test_manual_close_abort,
        test_manual_dup_fork,
        test_manual_kill_aborts,
        test_manual_close_fsync_race,
        test_manual_write_error,
        test_commits_check_deleted_directory,
    ]:
        print(f"- {test.__name__}", flush=True)
        if test is test_setattr_xattr:
            test(bd, noop_setattr)
        else:
            test(bd)
    for test in [test_blob_dir_xattr, test_cp_tar, test_python_file_io, test_namespace_bans, test_empty_files]:
        print(f"- {test.__name__}", flush=True)
        if test is test_cp_tar:
            test(bd, workdir, noop_setattr)
        else:
            test(bd, workdir)
    print("- test_dir_rename_publishes", flush=True)
    test_dir_rename_publishes(workdir)
    test_portal_permission_refresh(bd, args.entry_timeout)
    if args.peer:
        test_portal_permission_refresh(bd, args.entry_timeout, os.path.realpath(args.peer))
        print("- test_cross_mount", flush=True)
        test_cross_mount(bd, os.path.realpath(args.peer), args.entry_timeout)
        test_cross_mount_reopen_after_delete(bd, os.path.realpath(args.peer))
        test_cross_mount_getattr_without_read(bd, os.path.realpath(args.peer), args.entry_timeout)
        test_cross_mount_lazy_read(bd, os.path.realpath(args.peer),
                                   args.revalidate_on_first_read == "true", args.entry_timeout)
        test_cross_mount_shared_inode_attributes(bd, os.path.realpath(args.peer), args.entry_timeout)
        test_replace_after_remote_rebind(bd, os.path.realpath(args.peer), args.entry_timeout)
        test_atomic_put_retained_inode_after_remote_rebind(bd, os.path.realpath(args.peer), args.entry_timeout)
    print("- test_unlink_rmdir", flush=True)
    test_name_recreation_and_private_commit_attrs(bd)
    test_unlink_rmdir(bd, workdir)
    leave_cross_mount_witness(workdir)
    print("blob dir test finished")


if __name__ == "__main__":
    main()
