#!/usr/bin/env python3
"""Reads of holes below the file length, with read_hole_zerofill enabled.

Without --3fs the POSIX subset runs on a local file system as an oracle for the
test itself. With --3fs the directory is on a mount started with
read_hole_zerofill=true. --page-cache tells that its ordinary opens read through
the page cache (enable_read_cache); otherwise they get FOPEN_DIRECT_IO. --peer
names the same directory through a second such mount (--peer-page-cache
likewise), which opens files only after the writer's fsync or close. The chunk
size is taken from st_blksize; keep it small (run.sh sets 64KB) so files of a few
chunks stay cheap.
"""
import argparse
import errno
import fcntl
import mmap
import os
from pathlib import Path
import subprocess
import tempfile
import threading
import time
import unittest

# Flushes and syncs with a storage length query instead of the local length hint.
HF3FS_IOC_FSYNC = (2 << 30) | (4 << 16) | (ord("h") << 8) | 11


def storage_fsync(fd):
    fcntl.ioctl(fd, HF3FS_IOC_FSYNC, bytearray(4))


def read_all(fd, size, offset=0):
    """pread until EOF or size bytes; a short reply is not taken as EOF."""
    out = b""
    while len(out) < size:
        data = os.pread(fd, size - len(out), offset + len(out))
        if not data:
            break
        out += data
    return out


def aligned(data):
    """A page-aligned copy of data, as O_DIRECT IO may require."""
    buf = mmap.mmap(-1, max(len(data), 1))
    buf[: len(data)] = data
    return buf


def direct_read(fd, size, offset):
    """One read(2) of size bytes at offset into a page-aligned buffer."""
    buf = mmap.mmap(-1, size)
    try:
        n = os.preadv(fd, [buf], offset)
        return buf[:n]
    finally:
        buf.close()


def direct_write(fd, data, offset):
    buf = aligned(data)
    try:
        view = memoryview(buf)[: len(data)]
        try:
            return os.pwritev(fd, [view], offset)
        finally:
            view.release()
    finally:
        buf.close()


class ReadHoleZerofillTest(unittest.TestCase):
    root = None
    peer = None
    is3fs = False
    page_cache = True
    peer_page_cache = True
    attr_timeout = 2.0

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="zerofill-", dir=self.root)
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)
        self.chunk = os.stat(self.base).st_blksize

    def open(self, name, flags=os.O_RDWR | os.O_CREAT):
        fd = os.open(self.base / name, flags, 0o644)
        self.addCleanup(os.close, fd)
        return fd

    def open_direct(self, name, flags=os.O_RDONLY):
        """An O_DIRECT descriptor, or None where the file system does not support it."""
        try:
            return self.open(name, flags | os.O_DIRECT)
        except OSError as e:
            if e.errno == errno.EINVAL and not self.is3fs:
                return None
            raise

    def check_reads(self, fd, expected):
        self.assertEqual(read_all(fd, len(expected) + self.chunk), expected)
        # Reads that start inside a hole and end at or before the length.
        for off in range(0, len(expected), self.chunk):
            end = min(off + self.chunk, len(expected))
            self.assertEqual(os.pread(fd, end - off, off), expected[off:end], f"[{off}, {end})")
        self.assertEqual(os.pread(fd, self.chunk, len(expected)), b"")

    def check_file(self, fd, expected):
        self.assertEqual(os.fstat(fd).st_size, len(expected))
        self.check_reads(fd, expected)

    def check_direct(self, name, expected):
        """O_DIRECT reads, chunk-aligned so that a local oracle accepts them too."""
        fd = self.open_direct(name)
        if fd is None:
            return
        c = self.chunk
        for off in range(0, len(expected) + c, c):
            self.assertEqual(direct_read(fd, c, off), expected[off : off + c], f"direct [{off}, {off + c})")
        whole = (len(expected) // c + 2) * c
        self.assertEqual(direct_read(fd, whole, 0), expected)

    def check_mmap(self, fd, expected):
        c = self.chunk
        # FOPEN_DIRECT_IO handles only map privately.
        flags = [mmap.MAP_PRIVATE] + ([mmap.MAP_SHARED] if self.page_cache or not self.is3fs else [])
        for flag in flags:
            with mmap.mmap(fd, len(expected), flags=flag, prot=mmap.PROT_READ) as m:
                for off in range(0, len(expected), c):
                    self.assertEqual(m[off : off + c], expected[off : off + c], f"mmap {flag} [{off}, {off + c})")
                self.assertEqual(m[:], expected)

    def peer_path(self, name):
        return self.peer / self.base.name / name

    def check_peer(self, name, expected):
        """The second mount opens the file after the writer's fsync or close."""
        if self.peer is None:
            return
        path = self.peer_path(name)
        self.assertEqual(os.stat(path).st_size, len(expected))
        fd = os.open(path, os.O_RDONLY)
        try:
            self.check_file(fd, expected)
        finally:
            os.close(fd)

    def test_extending_write_leaves_zero_hole(self):
        c = self.chunk
        fd = self.open("extend")
        os.pwrite(fd, b"a" * 100, 0)
        os.pwrite(fd, b"b" * 100, 3 * c + 50)
        expected = b"a" * 100 + bytes(3 * c - 50) + b"b" * 100
        # Before any sync: the length comes from this mount's acknowledged writes.
        self.check_file(fd, expected)
        self.check_mmap(fd, expected)
        self.check_direct("extend", expected)
        os.fsync(fd)
        self.check_file(fd, expected)
        self.check_direct("extend", expected)
        self.check_peer("extend", expected)

    def test_direct_read_after_setfl(self):
        # F_SETFL O_DIRECT on an ordinary descriptor: the reads carry O_DIRECT from then on.
        c = self.chunk
        fd = self.open("setfl")
        os.pwrite(fd, b"c" * 100, 2 * c)
        expected = bytes(2 * c) + b"c" * 100
        self.assertEqual(os.pread(fd, c, 0), bytes(c))
        try:
            fcntl.fcntl(fd, fcntl.F_SETFL, fcntl.fcntl(fd, fcntl.F_GETFL) | os.O_DIRECT)
        except OSError as e:
            if e.errno != errno.EINVAL:
                raise
            self.skipTest("F_SETFL O_DIRECT is not supported here")
        self.assertEqual(direct_read(fd, c, c), bytes(c))
        self.assertEqual(direct_read(fd, 2 * c, c), expected[c:])
        self.assertEqual(direct_read(fd, c, 3 * c), b"")

    def test_truncate_shrink_then_extend(self):
        c = self.chunk
        fd = self.open("truncate")
        os.pwrite(fd, b"c" * (2 * c + 10), 0)
        os.ftruncate(fd, c // 2)
        expected = b"c" * (c // 2)
        self.check_file(fd, expected)
        self.check_direct("truncate", expected)
        os.ftruncate(fd, 2 * c)
        expected = b"c" * (c // 2) + bytes(2 * c - c // 2)
        self.check_file(fd, expected)
        self.check_mmap(fd, expected)
        self.check_direct("truncate", expected)
        # Appends land at the extended length.
        append = self.open("truncate", os.O_WRONLY | os.O_APPEND)
        os.write(append, b"x")
        expected += b"x"
        self.check_file(fd, expected)
        self.check_direct("truncate", expected)
        os.fsync(fd)
        self.check_peer("truncate", expected)

    def test_truncate_extends_empty_file(self):
        fd = self.open("sparse")
        os.ftruncate(fd, 3 * self.chunk)
        expected = bytes(3 * self.chunk)
        self.check_file(fd, expected)
        self.check_direct("sparse", expected)
        os.fsync(fd)
        self.check_peer("sparse", expected)

    def test_fsync_publishes_length_to_other_openers(self):
        c = self.chunk
        fd = self.open("publish")
        other = self.open("publish", os.O_RDONLY)
        os.pwrite(fd, b"e" * 100, 5 * c)
        expected = bytes(5 * c) + b"e" * 100
        os.fsync(fd)
        self.check_file(other, expected)
        self.check_peer("publish", expected)

    def test_attribute_replies_keep_unsynced_length(self):
        # Attribute replies before the writes are synced must not shrink the file.
        c = self.chunk
        path = self.base / "attr"
        fd = self.open("attr")
        expected = b"d" * (c + 10)
        os.write(fd, expected)
        subprocess.run(["ls", "-l", str(self.base)], check=True, stdout=subprocess.DEVNULL)
        self.assertEqual(os.fstat(fd).st_size, len(expected))
        self.assertEqual(subprocess.run(["cat", str(path)], check=True, capture_output=True).stdout, expected)
        append = self.open("attr", os.O_WRONLY | os.O_APPEND)
        os.write(append, b"x")
        expected += b"x"
        self.check_file(fd, expected)
        # The kernel installs the size of a SETATTR reply without checking whether it is stale.
        os.pwrite(fd, b"e" * 10, 2 * c)
        expected += bytes(2 * c - len(expected)) + b"e" * 10
        os.fchmod(fd, 0o600)
        os.write(append, b"y")
        expected += b"y"
        self.check_file(fd, expected)
        os.utime(fd, (1, 1))
        os.write(append, b"z")
        expected += b"z"
        subprocess.run(["ls", "-l", str(self.base)], check=True, stdout=subprocess.DEVNULL)
        self.assertEqual(os.stat(path).st_size, len(expected))
        self.check_file(fd, expected)
        self.check_mmap(fd, expected)
        os.fsync(fd)
        self.check_peer("attr", expected)

    def test_force_fsync_keeps_length(self):
        if not self.is3fs:
            self.skipTest("HF3FS_IOC_FSYNC")
        c = self.chunk
        fd = self.open("force")
        os.pwrite(fd, b"g" * 100, 0)
        os.pwrite(fd, b"h" * 100, 2 * c + 10)
        expected = b"g" * 100 + bytes(2 * c - 90) + b"h" * 100
        storage_fsync(fd)
        self.check_file(fd, expected)
        self.check_direct("force", expected)
        self.check_peer("force", expected)

    def test_peer_reads_after_close(self):
        if self.peer is None:
            self.skipTest("--peer")
        c = self.chunk
        expected = bytes(2 * c) + b"f" * 100
        for name, peer_saw_empty in (("closed", False), ("closed-stale", True)):
            path = self.base / name
            os.close(os.open(path, os.O_WRONLY | os.O_CREAT, 0o644))
            if peer_saw_empty:
                # The peer caches the empty file's attributes before it is written.
                self.assertEqual(os.stat(self.peer_path(name)).st_size, 0)
            fd = os.open(path, os.O_WRONLY)
            os.pwrite(fd, b"f" * 100, 2 * c)
            os.close(fd)
            fd = os.open(self.peer_path(name), os.O_RDONLY)
            try:
                if not peer_saw_empty:
                    self.check_file(fd, expected)
                    continue
                if not self.peer_page_cache:
                    # Direct reads see another mount's data at once while that mount has no write in flight.
                    self.assertEqual(read_all(fd, len(expected) + c), expected)
                # Everything else follows once the cached attributes expire.
                time.sleep(self.attr_timeout + 0.5)
                self.check_file(fd, expected)
            finally:
                os.close(fd)

    def assert_no_zeros(self, data):
        self.assertEqual(data.find(b"\0"), -1, f"a zero byte in {len(data)} bytes read")

    def run_threads(self, *targets):
        errors = []

        def wrap(target):
            try:
                target()
            except BaseException as e:
                errors.append(e)

        threads = [threading.Thread(target=wrap, args=(t,)) for t in targets]
        for t in threads:
            t.start()
        for t in threads:
            t.join()
        if errors:
            raise errors[0]

    def test_concurrent_appends_never_read_as_zeros(self):
        # Multi-chunk appends land chunk by chunk in any order, and storage length queries run
        # meanwhile: a direct read must never return a range of zeros in place of data.
        c = self.chunk
        block = b"z" * (3 * c)
        count = 32
        writer = self.open_direct("append", os.O_RDWR | os.O_CREAT)
        if writer is None:
            self.skipTest("O_DIRECT")
        reader = self.open_direct("append")
        syncer = self.open("append", os.O_WRONLY)
        done = threading.Event()

        def write():
            try:
                for i in range(count):
                    self.assertEqual(direct_write(writer, block, i * len(block)), len(block))
            finally:
                done.set()

        def sync():
            while self.is3fs and not done.is_set():
                storage_fsync(syncer)

        def read():
            last = 0
            while not done.is_set():
                data = direct_read(reader, count * len(block), 0)
                self.assert_no_zeros(data)
                self.assertGreaterEqual(len(data), last)
                last = len(data)

        self.run_threads(write, sync, read)
        self.check_direct("append", block * count)

    def test_sequential_writes_never_read_as_zeros(self):
        # Ordinary writes, buffered on a mount with a write buffer: pieces that cross a full buffer go out while
        # still being copied, together with the tails of earlier writes.
        piece = 100_000
        count = 40
        writer = self.open("sequential")
        reader = self.open_direct("sequential")
        if reader is None:
            self.skipTest("O_DIRECT")
        done = threading.Event()

        def write():
            try:
                for i in range(count):
                    self.assertEqual(os.write(writer, bytes([ord("a") + i % 26]) * piece), piece)
            finally:
                done.set()

        def read():
            last = 0
            size = (count * piece // self.chunk + 1) * self.chunk
            while not done.is_set():
                data = direct_read(reader, size, 0)
                self.assert_no_zeros(data)
                self.assertGreaterEqual(len(data), last)
                last = len(data)

        self.run_threads(write, read)
        expected = b"".join(bytes([ord("a") + i % 26]) * piece for i in range(count))
        self.check_file(writer, expected)
        self.check_direct("sequential", expected)
        os.fsync(writer)
        self.check_peer("sequential", expected)

    def test_truncate_and_direct_read_never_read_as_zeros(self):
        # A direct read overlapping a truncate returns the data before it, or what is left after it.
        c = self.chunk
        block = b"y" * (3 * c)
        writer = self.open_direct("retruncate", os.O_RDWR | os.O_CREAT)
        if writer is None:
            self.skipTest("O_DIRECT")
        reader = self.open_direct("retruncate")
        truncater = self.open("retruncate", os.O_WRONLY)
        done = threading.Event()

        def truncate():
            try:
                for _ in range(50):
                    os.ftruncate(truncater, 0)
                    self.assertEqual(direct_write(writer, block, 0), len(block))
            finally:
                done.set()

        def read():
            while not done.is_set():
                self.assert_no_zeros(direct_read(reader, len(block), 0))

        self.run_threads(truncate, read)
        self.check_direct("retruncate", block)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--peer", type=Path, help="the same directory through a second mount")
    parser.add_argument("--3fs", dest="is3fs", action="store_true")
    parser.add_argument("--page-cache", action="store_true", help="ordinary opens on this mount use the page cache")
    parser.add_argument("--peer-page-cache", action="store_true", help="ordinary opens on the peer use the page cache")
    parser.add_argument("--attr-timeout", type=float, default=2.0, help="attr_timeout of the peer mount")
    args = parser.parse_args()
    ReadHoleZerofillTest.root = args.directory.resolve()
    ReadHoleZerofillTest.peer = args.peer.resolve() if args.peer else None
    ReadHoleZerofillTest.is3fs = args.is3fs
    ReadHoleZerofillTest.page_cache = args.page_cache
    ReadHoleZerofillTest.peer_page_cache = args.peer_page_cache
    ReadHoleZerofillTest.attr_timeout = args.attr_timeout
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(ReadHoleZerofillTest)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    raise SystemExit(not result.wasSuccessful())
