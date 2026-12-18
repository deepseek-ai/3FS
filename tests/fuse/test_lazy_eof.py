#!/usr/bin/env python3
"""Lazy EOF through real FUSE mounts and their normal Blob storage clients.

Use a shared directory with a 64 KiB chunk layout. Meta must run with lazy_eof=true,
as the test cluster's meta config does.
Temporarily set both mounts' fdatasync_update_length=true: lazy EOF only changes the
DataSyncs that setting makes fdatasync issue, whether the file opted in through the
ioctl or the mount detected its small appends (usr.auto_lazy_eof). Restore the previous
configuration when the suite exits. Disable attribute caching and stat-triggered sync
so readers exercise EOF resolution without accidentally materializing it.
This suite is wired to run.sh's 500 ms initial periodic timer; use that harness
rather than a preexisting mount with an arbitrarily long pending scan interval.
No extra inspection RPC is needed: an unchanged peer mtime after a same-chunk
append proves that fdatasync left the time event pending. Enabling periodic sync
later checks that the real dirty-inode queue retained that event.
"""
import argparse
from contextlib import contextmanager, ExitStack
import errno
import fcntl
import os
from pathlib import Path
import tempfile
import time
import unittest

from test_runtime_readonly import get_conf, set_conf

ENABLE_LAZY_EOF = (ord("h") << 8) | 20  # _IO('h', 20), no payload
CHUNK = 64 * 1024
MIN_APPENDS = 3  # the default auto_lazy_eof_min_appends


def auto(min_appends=MIN_APPENDS):
    return {"usr.auto_lazy_eof": "true", "usr.auto_lazy_eof_min_appends": str(min_appends)}


@contextmanager
def configuration(mount, changes):
    saved = []
    try:
        for key, value in changes.items():
            saved.append((key, get_conf(mount, key)))
            set_conf(mount, key, value)
        yield
    finally:
        for key, value in reversed(saved):
            set_conf(mount, key, value)


class LazyEofTest(unittest.TestCase):
    writer_mount = None
    reader_mount = None
    relative_root = None

    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="case-", dir=self.writer_mount / self.relative_root)
        self.addCleanup(tmp.cleanup)
        self.writer_dir = Path(tmp.name)
        relative = self.writer_dir.relative_to(self.writer_mount)
        self.reader_dir = self.reader_mount / relative
        self.fds = set()
        self.addCleanup(self.close_all)

    def close_all(self):
        for fd in list(self.fds):
            self.close(fd)

    def open(self, path, flags):
        fd = os.open(path, flags | os.O_CLOEXEC, 0o600)
        self.fds.add(fd)
        return fd

    def close(self, fd):
        self.fds.remove(fd)
        os.close(fd)

    def new_writer(self, name="file"):
        fd = self.open(self.writer_dir / name, os.O_RDWR | os.O_CREAT | os.O_EXCL)
        self.assertEqual(fcntl.ioctl(fd, ENABLE_LAZY_EOF), 0)
        return fd

    def append(self, fd, expected, data):
        self.assertEqual(os.pwrite(fd, data, len(expected)), len(data))
        expected.extend(data)
        os.fdatasync(fd)

    def peer(self, expected, name="file"):
        path = self.reader_dir / name
        st = os.stat(path)
        self.assertEqual(st.st_size, len(expected))
        fd = self.open(path, os.O_RDONLY)
        try:
            self.assertEqual(os.fstat(fd).st_size, len(expected))
            self.assertEqual(os.pread(fd, len(expected) + 1, 0), bytes(expected))
            self.assertEqual(os.pread(fd, 1, len(expected)), b"")
        finally:
            self.close(fd)
        return st

    def pending_append(self):
        fd = self.new_writer()
        expected = bytearray()
        self.append(fd, expected, b"seed")  # necessary first length write activates the mode
        committed = self.peer(expected)
        self.append(fd, expected, b"-pending")
        pending = self.peer(expected)
        self.assertEqual(pending.st_mtime_ns, committed.st_mtime_ns)
        return fd, expected, committed

    def test_small_appends_and_repeated_fdatasync(self):
        fd, expected, committed = self.pending_append()
        for value in range(5):
            self.append(fd, expected, bytes([value]))
            self.assertEqual(self.peer(expected).st_mtime_ns, committed.st_mtime_ns)
            # A repeated fdatasync without another write is skipped and must not
            # consume the pending timestamps.
            os.fdatasync(fd)
            self.assertEqual(self.peer(expected).st_mtime_ns, committed.st_mtime_ns)
        os.fsync(fd)
        self.assertGreater(self.peer(expected).st_mtime_ns, committed.st_mtime_ns)

    def test_chunk_boundary_and_reactivation_after_fsync(self):
        fd, expected, _ = self.pending_append()
        self.append(fd, expected, b"a" * (CHUNK - len(expected)))
        at_boundary = self.peer(expected)
        self.append(fd, expected, b"b")
        crossed = self.peer(expected)
        self.assertGreater(crossed.st_mtime_ns, at_boundary.st_mtime_ns)
        self.append(fd, expected, b"c")
        self.assertEqual(self.peer(expected).st_mtime_ns, crossed.st_mtime_ns)
        os.fsync(fd)
        full = self.peer(expected)
        self.assertGreater(full.st_mtime_ns, crossed.st_mtime_ns)
        # Full sync clears remote state, not the local opt-in. Growth reactivates.
        self.append(fd, expected, b"d")
        activated = self.peer(expected)
        self.assertGreater(activated.st_mtime_ns, full.st_mtime_ns)
        self.append(fd, expected, b"e")
        self.assertEqual(self.peer(expected).st_mtime_ns, activated.st_mtime_ns)

    def test_close_flush_publishes_pending_times(self):
        fd, expected, committed = self.pending_append()
        self.close(fd)  # exercise actual FUSE FLUSH and RELEASE, not an explicit fsync
        self.assertGreater(self.peer(expected).st_mtime_ns, committed.st_mtime_ns)

    def test_second_mount_writer_keeps_lazy_eof(self):
        fd, expected, committed = self.pending_append()
        # Lazy EOF needs no sole writer. Another mount's write session neither
        # publishes the file nor stops deferral; its client resolves the tail.
        contender = self.open(self.reader_dir / "file", os.O_RDWR)
        self.assertEqual(os.fstat(contender).st_size, len(expected))
        self.append(fd, expected, b"-after-open")
        self.assertEqual(self.peer(expected).st_mtime_ns, committed.st_mtime_ns)

        # The contender has no local permission: its fsync is an ordinary
        # publication of exact EOF, covering what the first writer deferred.
        data = b"-contender"
        self.assertEqual(os.pwrite(contender, data, len(expected)), len(data))
        expected.extend(data)
        os.fsync(contender)
        published = self.peer(expected)
        self.assertGreater(published.st_mtime_ns, committed.st_mtime_ns)
        self.close(contender)

        # Growth by the opted-in writer reactivates the mode.
        self.append(fd, expected, b"-reactivated")
        activated = self.peer(expected)
        self.assertGreater(activated.st_mtime_ns, published.st_mtime_ns)
        self.append(fd, expected, b"-deferred")
        self.assertEqual(self.peer(expected).st_mtime_ns, activated.st_mtime_ns)

    def test_same_mount_handles_share_lazy_policy(self):
        fd, expected, committed = self.pending_append()
        other = self.open(self.writer_dir / "file", os.O_RDWR)
        # Another handle of the same cached inode shares the local policy: its
        # open and fdatasync neither end the mode nor materialize pending metadata.
        self.assertEqual(self.peer(expected).st_mtime_ns, committed.st_mtime_ns)
        self.append(other, expected, b"-same-session")
        self.assertEqual(self.peer(expected).st_mtime_ns, committed.st_mtime_ns)
        self.close(other)  # FLUSH materializes EOF; the policy stays with the inode.
        flushed = self.peer(expected)
        self.assertGreater(flushed.st_mtime_ns, committed.st_mtime_ns)
        self.append(fd, expected, b"-reactivated")
        activated = self.peer(expected)
        self.assertGreater(activated.st_mtime_ns, flushed.st_mtime_ns)
        self.append(fd, expected, b"-deferred")
        self.assertEqual(self.peer(expected).st_mtime_ns, activated.st_mtime_ns)

    def test_truncate_then_append(self):
        fd, expected, _ = self.pending_append()
        self.append(fd, expected, b"x" * (CHUNK + 23 - len(expected)))
        os.ftruncate(fd, 3)
        del expected[3:]
        shrunk = self.peer(expected)
        self.append(fd, expected, b"u")
        activated = self.peer(expected)
        self.assertGreater(activated.st_mtime_ns, shrunk.st_mtime_ns)
        self.append(fd, expected, b"v")
        self.assertEqual(self.peer(expected).st_mtime_ns, activated.st_mtime_ns)
        os.ftruncate(fd, 0)
        expected.clear()
        self.peer(expected)
        self.append(fd, expected, b"after-zero")
        self.peer(expected)

    def test_periodic_sync_keeps_partial_acknowledgement_dirty(self):
        fd, expected, committed = self.pending_append()
        for _ in range(3):
            os.fdatasync(fd)
        # No close, fsync or further write may rescue a lost dirty-inode entry.
        with configuration(self.writer_mount, {"sys.periodic_sync.interval": "'100ms'",
                                               "sys.periodic_sync.enable": "true"}):
            deadline = time.monotonic() + 15
            while True:
                st = os.stat(self.reader_dir / "file")
                if st.st_mtime_ns > committed.st_mtime_ns:
                    self.assertEqual(st.st_size, len(expected))
                    break
                if time.monotonic() >= deadline:
                    self.fail("periodic sync lost the pending DataSync time event")
                time.sleep(0.05)
        self.peer(expected)

    def test_ioctl_keeps_flush_only_fdatasync(self):
        with configuration(self.writer_mount, {"sys.fdatasync_update_length": "false"}):
            fd = self.new_writer()
            data = b"flush-only"
            self.assertEqual(os.pwrite(fd, data, 0), len(data))
            os.fdatasync(fd)
            # The policy does not make fdatasync confirm the length: nothing reached Meta.
            self.assertEqual(os.stat(self.reader_dir / "file").st_size, 0)
        # It applies as soon as fdatasync issues DataSyncs again.
        expected = bytearray(data)
        self.append(fd, expected, b"-seed")
        committed = self.peer(expected)
        self.append(fd, expected, b"-pending")
        self.assertEqual(self.peer(expected).st_mtime_ns, committed.st_mtime_ns)

    def published_append(self, fd, expected, last, name="file"):
        """A small append whose fdatasync writes the inode: the peer sees a newer mtime."""
        self.append(fd, expected, b"p")
        st = self.peer(expected, name)
        if last is not None:
            self.assertGreater(st.st_mtime_ns, last.st_mtime_ns)
        return st

    def auto_writer(self, name="file", min_appends=MIN_APPENDS):
        """Small appends on a file that never opted in, until the mount detects them."""
        fd = self.open(self.writer_dir / name, os.O_RDWR | os.O_CREAT | os.O_EXCL)
        expected = bytearray()
        last = None
        # One DataSync as the baseline, `min_appends` more to detect the pattern, and the
        # first one allowing lazy EOF activates it. Each still writes the inode.
        for _ in range(min_appends + 2):
            last = self.published_append(fd, expected, last, name)
        return fd, expected, last

    def test_auto_detects_small_appends(self):
        with configuration(self.writer_mount, auto()):
            fd, expected, activated = self.auto_writer()
            for value in range(5):
                self.append(fd, expected, bytes([value]))
                self.assertEqual(self.peer(expected).st_mtime_ns, activated.st_mtime_ns)
            # A small append over the chunk boundary moves the anchor and stays lazy.
            self.append(fd, expected, b"a" * (CHUNK - len(expected) + 1))
            crossed = self.peer(expected)
            self.assertGreater(crossed.st_mtime_ns, activated.st_mtime_ns)
            self.append(fd, expected, b"b")
            self.assertEqual(self.peer(expected).st_mtime_ns, crossed.st_mtime_ns)
            os.fsync(fd)
            self.assertGreater(self.peer(expected).st_mtime_ns, crossed.st_mtime_ns)

    def test_auto_stops_after_large_append(self):
        with configuration(self.writer_mount, auto()):
            fd, expected, _ = self.auto_writer()
            self.append(fd, expected, b"x" * CHUNK)
            last = self.peer(expected)
            # Ordinary DataSyncs again: the first publishes the EOF, and each commits its
            # growth until the pattern is detected once more and the next one activates.
            for _ in range(MIN_APPENDS + 1):
                last = self.published_append(fd, expected, last)
            self.append(fd, expected, b"z")
            self.assertEqual(self.peer(expected).st_mtime_ns, last.st_mtime_ns)

    def test_auto_min_appends_is_configurable(self):
        for min_appends in (1, MIN_APPENDS + 2):
            name = f"min-{min_appends}"
            with self.subTest(min_appends=min_appends), configuration(self.writer_mount, auto(min_appends)):
                fd, expected, activated = self.auto_writer(name, min_appends)
                self.append(fd, expected, b"z")
                self.assertEqual(self.peer(expected, name).st_mtime_ns, activated.st_mtime_ns)

    def test_small_appends_stay_published_without_auto(self):
        with configuration(self.writer_mount, {"usr.auto_lazy_eof": "false"}):
            fd, expected, last = self.auto_writer()
            for _ in range(3):
                last = self.published_append(fd, expected, last)

    def test_ioctl_rejects_readonly_fd_directory_and_readonly_policy(self):
        path = self.writer_dir / "permissions"
        fd = self.open(path, os.O_RDWR | os.O_CREAT | os.O_EXCL)
        readonly = self.open(path, os.O_RDONLY)
        directory = self.open(self.writer_dir, os.O_RDONLY | os.O_DIRECTORY)
        for invalid in (readonly, directory):
            with self.assertRaises(OSError) as error:
                fcntl.ioctl(invalid, ENABLE_LAZY_EOF)
            self.assertEqual(error.exception.errno, errno.EBADF)
        with configuration(self.writer_mount, {"usr.readonly": "true"}):
            with self.assertRaises(OSError) as error:
                fcntl.ioctl(fd, ENABLE_LAZY_EOF)
            self.assertEqual(error.exception.errno, errno.EROFS)
        # Repeated no-payload calls are harmless.
        self.assertEqual(fcntl.ioctl(fd, ENABLE_LAZY_EOF), 0)
        self.assertEqual(fcntl.ioctl(fd, ENABLE_LAZY_EOF), 0)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("writer_mount", type=Path)
    parser.add_argument("reader_mount", type=Path)
    parser.add_argument("relative_root", type=Path)
    args = parser.parse_args()
    if args.relative_root.is_absolute() or ".." in args.relative_root.parts:
        parser.error("relative_root must stay inside the mounts")
    LazyEofTest.writer_mount = args.writer_mount.resolve()
    LazyEofTest.reader_mount = args.reader_mount.resolve()
    LazyEofTest.relative_root = args.relative_root
    # Float settings are read back in TOML form; set_conf compares exact strings.
    changes = {"sys.fdatasync_update_length": "true", "sys.periodic_sync.enable": "false",
               "usr.sync_on_stat": "false",
               "usr.flush_on_stat": "false", "usr.enable_read_cache": "false",
               "usr.attr_timeout": "0.0", "usr.entry_timeout": "0.0", "usr.negative_timeout": "0.0"}
    with ExitStack() as stack:
        for mount in (LazyEofTest.writer_mount, LazyEofTest.reader_mount):
            stack.enter_context(configuration(mount, changes))
        suite = unittest.defaultTestLoader.loadTestsFromTestCase(LazyEofTest)
        result = unittest.TextTestRunner(verbosity=2).run(suite)
    raise SystemExit(0 if result.wasSuccessful() else 1)


if __name__ == "__main__":
    main()
