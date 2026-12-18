#!/usr/bin/env python3
"""File timestamp rules on one mount.

Without --3fs the POSIX subset runs on a local file system as an oracle, with
coarse kernel timestamps allowed to repeat. With --3fs the same-mount 3FS
guarantees are checked as well: strict advance on every write+close and
truncate, no ctime event for an unchanged chmod and a ctime that an
explicit future mtime does not drag along. --dir-time-granularity states
the meta dir_time_granularity in seconds: 0 checks that entry changes leave the
parent alone, a positive value that they update it once the window is over.
The directory must be writable.
"""
import argparse
import os
from pathlib import Path
import shutil
import tempfile
import threading
import time
import unittest

PAST_NS = 1_000_000_123_456_789
FUTURE_S = 10 * 3600


def overwrite(path, data=b"x"):
    with open(path, "r+b", buffering=0) as f:
        f.write(data)


class TimestampTest(unittest.TestCase):
    root = None
    is3fs = False
    dir_granularity = None

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="timestamps-", dir=self.root)
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)

    def advanced(self, after, before):
        # Local file systems may reuse a coarse timestamp; 3FS advances by at least 1us.
        if self.is3fs:
            self.assertGreater(after, before)
        else:
            self.assertGreaterEqual(after, before)

    def test_write_close_advances(self):
        path = self.base / "f"
        path.write_bytes(b"a")
        before = path.stat()
        for _ in range(5):
            overwrite(path)
            after = path.stat()
            self.advanced(after.st_mtime_ns, before.st_mtime_ns)
            self.advanced(after.st_ctime_ns, before.st_ctime_ns)
            before = after

    def test_explicit_time_survives_close(self):
        # cp -p / tar -x: the write before futimens must not override the explicit time.
        path = self.base / "f"
        with open(path, "wb", buffering=0) as f:
            f.write(b"data")
            os.utime(f.fileno(), ns=(PAST_NS, PAST_NS))
        st = path.stat()
        self.assertEqual(st.st_mtime_ns // 1000, PAST_NS // 1000)
        self.assertEqual(st.st_atime_ns // 1000, PAST_NS // 1000)
        # A write after it is a time event of its own: its time comes from the clock, not the
        # explicit one. Coarse local timestamps may lag the clock by a tick.
        start = time.time_ns()
        with open(path, "r+b", buffering=0) as f:
            f.write(b"d")
            os.utime(f.fileno(), ns=(PAST_NS, PAST_NS))
            f.write(b"e")
        self.assertGreaterEqual(path.stat().st_mtime_ns, start - 100_000_000)

    def test_copied_time_equals_source(self):
        # cp -p, touch -r: a copied time equals its source, or make rebuilds the copy every time.
        src, dst = self.base / "src", self.base / "dst"
        src.write_bytes(b"a")
        shutil.copy2(src, dst)
        self.assertEqual(dst.stat().st_mtime_ns, src.stat().st_mtime_ns)

    def test_explicit_time_on_dir_and_symlink(self):
        d = self.base / "d"
        d.mkdir()
        os.utime(d, ns=(PAST_NS, PAST_NS))
        self.assertEqual(d.stat().st_mtime_ns // 1000, PAST_NS // 1000)
        link = self.base / "l"
        os.symlink("d", link)
        os.utime(link, ns=(PAST_NS, PAST_NS), follow_symlinks=False)
        self.assertEqual(os.lstat(link).st_mtime_ns // 1000, PAST_NS // 1000)

    def test_future_mtime_restored_by_write(self):
        path = self.base / "f"
        path.write_bytes(b"a")
        future = time.time_ns() + FUTURE_S * 10**9
        os.utime(path, ns=(future, future))
        overwrite(path)
        st = path.stat()
        self.assertLess(st.st_ctime_ns, future)
        if self.is3fs:
            self.assertLess(st.st_mtime_ns, future)
            self.assertEqual(st.st_mtime_ns, st.st_ctime_ns)

    def test_entry_changes_and_parents(self):
        if self.is3fs and self.dir_granularity is None:
            self.skipTest("dir_time_granularity not given")
        d1, d2 = self.base / "d1", self.base / "d2"
        d1.mkdir()
        d2.mkdir()
        steps = [
            (lambda: (d1 / "f").write_bytes(b""), [d1]),
            (lambda: os.link(d1 / "f", d1 / "g"), [d1]),
            (lambda: os.unlink(d1 / "g"), [d1]),
            (lambda: os.rename(d1 / "f", d2 / "f"), [d1, d2]),
        ]
        off = self.is3fs and self.dir_granularity == 0
        for step, parents in steps:
            if not off and self.is3fs:
                time.sleep(self.dir_granularity * 1.1)
            before = [d.stat() for d in parents]
            step()
            for d, b in zip(parents, before):
                a = d.stat()
                if off:
                    self.assertEqual(a.st_mtime_ns, b.st_mtime_ns, d)
                    self.assertEqual(a.st_ctime_ns, b.st_ctime_ns, d)
                else:
                    self.advanced(a.st_mtime_ns, b.st_mtime_ns)
                    self.advanced(a.st_ctime_ns, b.st_ctime_ns)

    def test_same_length_truncate_is_time_event(self):
        if not self.is3fs:
            self.skipTest("Linux file systems may skip a same-length truncate")
        path = self.base / "f"
        path.write_bytes(b"abcd")
        before = path.stat()
        with open(path, "r+b", buffering=0) as f:
            os.ftruncate(f.fileno(), 4)
        after = path.stat()
        self.assertGreater(after.st_mtime_ns, before.st_mtime_ns)
        self.assertGreater(after.st_ctime_ns, before.st_ctime_ns)

    def test_unchanged_chmod_is_no_ctime_event(self):
        if not self.is3fs:
            self.skipTest("Linux file systems advance ctime on any chmod")
        path = self.base / "f"
        path.write_bytes(b"")
        os.chmod(path, 0o644)
        before = path.stat()
        os.chmod(path, 0o644)
        after = path.stat()
        self.assertEqual(after.st_ctime_ns, before.st_ctime_ns)
        os.chmod(path, 0o600)
        self.assertGreater(path.stat().st_ctime_ns, before.st_ctime_ns)

    def test_close_with_concurrent_metadata_changes(self):
        # A chmod or link reply that the kernel installs after the close's commit must not
        # hide the write, nor may a truncate that commits the write first. The
        # window is narrow, so this only catches the bug by chance.
        if not self.is3fs:
            self.skipTest("needs 1us timestamps")
        path = self.base / "f"
        path.write_bytes(b"a")
        stop = threading.Event()

        def churn():
            i = 0
            while not stop.is_set():
                os.chmod(path, 0o644 if i % 2 else 0o600)
                link = self.base / f"l{i % 4}"
                if link.exists():
                    os.unlink(link)
                os.link(path, link)
                os.truncate(path, 1)
                os.close(os.open(path, os.O_WRONLY | os.O_TRUNC))
                i += 1

        thread = threading.Thread(target=churn)
        thread.start()
        try:
            for _ in range(200):
                before = path.stat().st_mtime_ns
                overwrite(path)
                self.assertGreater(path.stat().st_mtime_ns, before)
        finally:
            stop.set()
            thread.join()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--3fs", dest="is3fs", action="store_true")
    parser.add_argument("--dir-time-granularity", dest="dir_granularity", type=float)
    args = parser.parse_args()
    TimestampTest.root = args.directory.resolve()
    TimestampTest.is3fs = args.is3fs
    TimestampTest.dir_granularity = args.dir_granularity
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(TimestampTest)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    raise SystemExit(not result.wasSuccessful())
