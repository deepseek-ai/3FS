#!/usr/bin/env python3
"""Blob directory USRBIO e2e test.

Runs against a mount with blob_dir enabled. Every blob directory exposes the hidden
control file `.hf3fs_usrbio`; batches of records (lib/api/hf3fs_blob_usrbio.h) submitted
through a registered control fd read, put and delete blobs, mixed with ordinary USRBIO.
"""

import argparse
import errno
import multiprocessing.shared_memory
import os
import stat
import struct
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from test_blob_dir import create_blob_dir  # noqa: E402

CONTROL = ".hf3fs_usrbio"
READ, PUT, PUT_EXCL, DELETE = 1, 2, 3, 4
HEADER = struct.Struct("=4I256s")  # op, name_len, data_off, blob_len, name
assert HEADER.size == 272  # HF3FS_BLOB_IO_HDR_SIZE
SLOT = 1 << 20  # one record per 1 MiB slot of the shared buffer
SLOTS = 32


class Batch:
    def __init__(self, h3io, mount, read):
        self.h3io = h3io
        self.read = read
        self.shm = multiprocessing.shared_memory.SharedMemory(size=SLOT * SLOTS, create=True)
        self.iov = h3io.make_iovec(self.shm, mount, 0, -1)
        self.shm.unlink()
        self.ior = h3io.make_ioring(mount, 64, read, 0)
        self.pending = []

    def close(self):
        del self.ior
        del self.iov
        self.shm.close()

    def add(self, fd, op, name, data=b"", capacity=0, data_off=0, off=0):
        """One record: the header, then the data area from data_off (0 = right after the
        header) to the end of the record. `off` is the IO's file offset: the blob offset
        of a READ."""
        slot = len(self.pending)
        base = slot * SLOT
        name = name.encode() if isinstance(name, str) else name
        data_len = capacity if op == READ else len(data)
        start = data_off or HEADER.size
        if op == READ:
            self.shm.buf[base + start : base + start + capacity] = b"\0" * capacity
        else:
            self.shm.buf[base + start : base + start + len(data)] = data
        # the header last: an invalid data_off below its end must not clobber it
        self.shm.buf[base : base + HEADER.size] = HEADER.pack(op, len(name), data_off, 0, name)
        length = max(start + data_len, HEADER.size)
        self.ior.prepare(self.iov[base : base + length], self.read, fd, off, userdata=slot)
        self.pending.append((base, start))
        return slot

    def add_raw(self, fd, payload, off=0):
        """Ordinary USRBIO of `payload` (a write) or len(payload) bytes (a read) at `off`."""
        slot = len(self.pending)
        base = slot * SLOT
        if not self.read:
            self.shm.buf[base : base + len(payload)] = payload
        self.ior.prepare(self.iov[base : base + len(payload)], self.read, fd, off, userdata=slot)
        self.pending.append((base, 0))
        return slot

    def run(self):
        n = len(self.pending)
        done = self.ior.submit().wait(min_results=n)
        assert len(done) == n, f"expected {n} completions, got {len(done)}"
        results = [None] * n
        for iov in done:
            results[iov.userdata] = iov.result
        return results

    def data(self, slot, length):
        base, start = self.pending[slot]
        return bytes(self.shm.buf[base + start : base + start + length])

    def blob_len(self, slot):
        base, _ = self.pending[slot]
        return HEADER.unpack(bytes(self.shm.buf[base : base + HEADER.size]))[3]

    def reset(self):
        self.pending = []


def register(h3io, fd):
    # HF3FS_REG_FD_NO_DUPFD; older bindings do not export the constant
    h3io.register_fd(fd, getattr(h3io, "HF3FS_REG_FD_NO_DUPFD", 1))


def open_control(bd, flags):
    fd = os.open(os.path.join(bd, CONTROL), flags)
    return fd


def payload(size, salt):
    return bytes((i * 131 + salt) % 251 for i in range(size))


def test_control_file(bd):
    st = os.stat(os.path.join(bd, CONTROL))
    assert stat.S_ISREG(st.st_mode), oct(st.st_mode)
    assert st.st_size == 0
    assert CONTROL not in os.listdir(bd)
    for flags in (os.O_WRONLY | os.O_TRUNC, os.O_WRONLY | os.O_APPEND):
        try:
            os.close(os.open(os.path.join(bd, CONTROL), flags))
        except OSError as ex:
            assert ex.errno == errno.EINVAL, ex
        else:
            raise AssertionError(f"control open with {flags:#x} must fail")
    print("control file ok")


def test_put_read_delete(h3io, mount, bd, chunk_size):
    sizes = [0, 1, 1000, chunk_size, chunk_size + 1, 3 * chunk_size + 17]
    blobs = {f"u{i}": payload(size, i) for i, size in enumerate(sizes)}

    wfd = open_control(bd, os.O_RDWR)
    rfd = open_control(bd, os.O_RDONLY)
    register(h3io, wfd)
    register(h3io, rfd)
    writes = Batch(h3io, mount, False)
    reads = Batch(h3io, mount, True)
    try:
        # one batch of exclusive creates, one with an aligned data area
        slots = {}
        for i, (name, data) in enumerate(blobs.items()):
            slots[name] = writes.add(wfd, PUT_EXCL, name, data, data_off=4096 if i == 2 else 0)
        results = writes.run()
        for name, data in blobs.items():
            assert results[slots[name]] == len(data), (name, results[slots[name]])
        writes.reset()
        # the kernel path sees new names at once (blob entries cache no negative dentries)
        for name, data in blobs.items():
            with open(os.path.join(bd, name), "rb") as f:
                assert f.read() == data, name
        assert sorted(os.listdir(bd)) == sorted(blobs)

        # whole, partial, past-the-end and missing reads in one batch
        whole = {name: reads.add(rfd, READ, name, capacity=len(data) + 16) for name, data in blobs.items()}
        big = f"u{len(sizes) - 1}"
        part = reads.add(rfd, READ, big, capacity=100, off=chunk_size - 50)
        short = reads.add(rfd, READ, big, capacity=1 << 16, off=len(blobs[big]) - 10)
        past = reads.add(rfd, READ, "u2", capacity=10, off=5000)
        missing = reads.add(rfd, READ, "absent", capacity=10)
        results = reads.run()
        for name, data in blobs.items():
            slot = whole[name]
            assert results[slot] == len(data), (name, results[slot])
            assert reads.data(slot, len(data)) == data, name
            assert reads.blob_len(slot) == len(data), (name, reads.blob_len(slot))
        assert results[part] == 100 and reads.data(part, 100) == blobs[big][chunk_size - 50 : chunk_size + 50]
        assert results[short] == 10 and reads.data(short, 10) == blobs[big][-10:]
        assert results[past] == 0
        assert results[missing] == -errno.ENOENT, results[missing]
        reads.reset()

        # replace, conflict and delete, checked through USRBIO: names the kernel has cached
        # may show their old attributes until they time out, as after another mount's change
        new = payload(2 * chunk_size + 5, 99)
        replace = writes.add(wfd, PUT, "u1", new)
        conflict = writes.add(wfd, PUT_EXCL, "u2", b"x")
        create = writes.add(wfd, PUT, "fresh", b"fresh")
        results = writes.run()
        assert results[replace] == len(new), results[replace]
        assert results[conflict] == -errno.EEXIST, results[conflict]
        assert results[create] == 5, results[create]
        writes.reset()
        r1 = reads.add(rfd, READ, "u1", capacity=len(new))
        r2 = reads.add(rfd, READ, "u2", capacity=len(blobs["u2"]))
        results = reads.run()
        assert results[r1] == len(new) and reads.data(r1, len(new)) == new
        assert results[r2] == len(blobs["u2"]) and reads.data(r2, len(blobs["u2"])) == blobs["u2"]
        reads.reset()

        removed = writes.add(wfd, DELETE, "u3")
        gone = writes.add(wfd, DELETE, "absent")
        results = writes.run()
        assert results[removed] == 0, results[removed]
        assert results[gone] == -errno.ENOENT, results[gone]
        writes.reset()
        r3 = reads.add(rfd, READ, "u3", capacity=10)
        assert reads.run()[r3] == -errno.ENOENT
        reads.reset()
        assert "u3" not in os.listdir(bd)
    finally:
        h3io.deregister_fd(wfd)
        h3io.deregister_fd(rfd)
        os.close(wfd)
        os.close(rfd)
        writes.close()
        reads.close()
    print("put/read/delete ok")


def test_invalid_records(h3io, mount, bd):
    wfd = open_control(bd, os.O_RDWR)
    rfd = open_control(bd, os.O_RDONLY)
    register(h3io, wfd)
    register(h3io, rfd)
    writes = Batch(h3io, mount, False)
    reads = Batch(h3io, mount, True)
    try:
        cases = [
            writes.add(wfd, PUT, "offset", b"x", off=1),  # file offset must be 0
            writes.add(wfd, READ, "wrong-ring", capacity=1),
            writes.add(wfd, PUT, "bad/name", b"x"),
            writes.add(wfd, PUT, ".hf3fs_reserved", b"x"),
            writes.add(wfd, 7, "unknown-op", b"x"),
            writes.add(wfd, DELETE, "delete-offset", off=1),
            writes.add(wfd, PUT, "overlap", b"x", data_off=8),  # data inside the header
        ]
        results = writes.run()
        for slot in cases:
            assert results[slot] == -errno.EINVAL, (slot, results[slot])
        assert not os.path.exists(os.path.join(bd, "offset"))

        mutation = reads.add(rfd, PUT, "read-ring", b"x")
        beyond = reads.add(rfd, READ, "beyond-4g", capacity=1, off=1 << 32)
        results = reads.run()
        assert results[mutation] == -errno.EINVAL, results[mutation]
        assert results[beyond] == -errno.EFBIG, results[beyond]
    finally:
        h3io.deregister_fd(wfd)
        h3io.deregister_fd(rfd)
        os.close(wfd)
        os.close(rfd)
        writes.close()
        reads.close()

    # a read-only control fd cannot be prepared on a write ring
    rfd = open_control(bd, os.O_RDONLY)
    register(h3io, rfd)
    writes = Batch(h3io, mount, False)
    try:
        try:
            writes.add(rfd, PUT, "denied", b"x")
        except OSError as ex:
            assert ex.errno == errno.EACCES, ex
        else:
            raise AssertionError("read-only control fd accepted a write")
    finally:
        h3io.deregister_fd(rfd)
        os.close(rfd)
        writes.close()
    print("invalid records ok")


def test_requires_open(h3io, mount, bd):
    """Records reach a directory only while the ring's user holds its control file open.
    The library keeps preparing IOs with the inode of a registered fd after it is closed."""
    rfd = open_control(bd, os.O_RDONLY)
    register(h3io, rfd)
    reads = Batch(h3io, mount, True)

    def expect(what, want):
        # the daemon learns of a close by an asynchronous RELEASE
        deadline = time.time() + 10
        while True:
            reads.reset()
            reads.add(rfd, READ, "absent", capacity=16)
            got = reads.run()[0]
            if got == want:
                return
            if time.time() > deadline:
                raise AssertionError(f"{what}: result {got}, want {want}")
            time.sleep(0.1)

    fd = None
    try:
        expect("read with the control file open", -errno.ENOENT)
        os.close(rfd)
        expect("read with the control file closed", -errno.EPERM)
        fd = open_control(bd, os.O_RDONLY)
        expect("read with the control file open again", -errno.ENOENT)
    finally:
        h3io.deregister_fd(rfd)
        if fd is not None:
            os.close(fd)
        reads.close()
    print("control file open required ok")


def test_mixed_with_files(h3io, mount, workdir, bd):
    """Ordinary file IO and blob records share one ring and one submission."""
    path = os.path.join(workdir, "usrbio_plain")
    ffd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_TRUNC, 0o644)
    wfd = open_control(bd, os.O_WRONLY)
    rfd = open_control(bd, os.O_RDONLY)
    for fd in (ffd, wfd, rfd):
        register(h3io, fd)
    writes = Batch(h3io, mount, False)
    reads = Batch(h3io, mount, True)
    try:
        plain = payload(5000, 7)
        blob = payload(3000, 8)
        s1 = writes.add_raw(ffd, plain)
        s2 = writes.add(wfd, PUT, "mixed", blob)
        results = writes.run()
        assert results[s1] == len(plain) and results[s2] == len(blob), results

        r1 = reads.add_raw(ffd, b"\0" * len(plain))
        r2 = reads.add(rfd, READ, "mixed", capacity=len(blob))
        results = reads.run()
        assert results[r1] == len(plain) and results[r2] == len(blob), results
        assert reads.data(r1, len(plain)) == plain
        assert reads.data(r2, len(blob)) == blob
    finally:
        for fd in (ffd, wfd, rfd):
            h3io.deregister_fd(fd)
            os.close(fd)
        writes.close()
        reads.close()
        os.unlink(path)
    print("mixed file/blob batch ok")


def test_throughput_batch(h3io, mount, bd):
    """A full ring of puts and reads completes as single submissions."""
    wfd = open_control(bd, os.O_WRONLY)
    rfd = open_control(bd, os.O_RDONLY)
    register(h3io, wfd)
    register(h3io, rfd)
    writes = Batch(h3io, mount, False)
    reads = Batch(h3io, mount, True)
    try:
        blobs = {f"t{i}": payload(4096 + i, i) for i in range(SLOTS)}
        for name, data in blobs.items():
            writes.add(wfd, PUT, name, data)
        assert all(r > 0 for r in writes.run())
        slots = {name: reads.add(rfd, READ, name, capacity=len(data)) for name, data in blobs.items()}
        results = reads.run()
        for name, data in blobs.items():
            assert results[slots[name]] == len(data) and reads.data(slots[name], len(data)) == data, name
        writes.reset()
        for name in blobs:
            writes.add(wfd, DELETE, name)
        assert writes.run() == [0] * len(blobs)
    finally:
        h3io.deregister_fd(wfd)
        h3io.deregister_fd(rfd)
        os.close(wfd)
        os.close(rfd)
        writes.close()
        reads.close()
    print("batched ring ok")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("workdir", help="directory on a blob_dir enabled mount")
    args = parser.parse_args()
    try:
        import hf3fs_fuse.io as h3io
    except ImportError:
        print("hf3fs_fuse.io not available, skip blob usrbio test")
        return
    workdir = os.path.abspath(args.workdir)
    os.makedirs(workdir, exist_ok=True)
    mount = h3io.extract_mount_point(workdir)
    chunk_size = 65536
    name = f"usrbio_{os.getpid()}"
    create_blob_dir(workdir, name, chunk_size=chunk_size, stripe_size=1, chain_table_id=1)
    bd = os.path.join(workdir, name)

    test_control_file(bd)
    test_put_read_delete(h3io, mount, bd, chunk_size)
    test_invalid_records(h3io, mount, bd)
    test_requires_open(h3io, mount, bd)
    test_mixed_with_files(h3io, mount, workdir, bd)
    test_throughput_batch(h3io, mount, bd)
    print("blob usrbio tests passed")


if __name__ == "__main__":
    main()
