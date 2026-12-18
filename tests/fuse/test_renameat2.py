#!/usr/bin/env python3
"""Linux renameat2 contract tests; pass --mount for 3FS-specific rejection tests.

Without --mount the same matrix runs on a local filesystem as a Linux oracle.
The supplied directory must be writable; all data lives in a temporary subdir.
3FS mounts must be started with enable_renameat2=true; this script does not
change their configuration.
"""
import argparse
import concurrent.futures
import ctypes
import errno
import os
from pathlib import Path
import tempfile
import threading
import unittest

NOREPLACE, EXCHANGE, WHITEOUT = 1, 2, 4
LIBC = ctypes.CDLL(None, use_errno=True)
LIBC.renameat2.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_int,
                          ctypes.c_char_p, ctypes.c_uint]
LIBC.renameat2.restype = ctypes.c_int


def rename(src, dst, flags, srcfd=-100, dstfd=-100):
    if LIBC.renameat2(srcfd, os.fsencode(src), dstfd, os.fsencode(dst), flags):
        code = ctypes.get_errno()
        raise OSError(code, os.strerror(code), str(src), None, str(dst))


class Renameat2Test(unittest.TestCase):
    root = None
    mount = None

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory(prefix="renameat2-", dir=self.root)
        self.addCleanup(self.tmp.cleanup)
        self.base = Path(self.tmp.name)

    def error(self, code, src, dst, flags):
        with self.assertRaises(OSError) as caught:
            rename(src, dst, flags)
        self.assertEqual(caught.exception.errno, code)

    def create(self, path, kind):
        if kind == "file":
            path.write_bytes(os.fsencode(path.name))
        elif kind in ("empty", "nonempty"):
            path.mkdir()
            if kind == "nonempty":
                (path / "child").write_bytes(b"child")
        elif kind == "symlink":
            path.symlink_to("missing-target")

    def test_type_matrix(self):
        kinds = ("file", "empty", "nonempty", "symlink")
        for flags in (0, NOREPLACE, EXCHANGE):
            for src_kind in kinds:
                for dst_kind in (*kinds, "absent"):
                    with self.subTest(flags=flags, src=src_kind, dst=dst_kind):
                        case = self.base / f"{flags}-{src_kind}-{dst_kind}"
                        (case / "p").mkdir(parents=True)
                        (case / "q").mkdir()
                        src, dst = case / "p/src", case / "q/dst"
                        self.create(src, src_kind)
                        self.create(dst, dst_kind)
                        src_stat = src.lstat()
                        dst_stat = dst.lstat() if dst_kind != "absent" else None
                        expected = None
                        src_dir = src_kind in ("empty", "nonempty")
                        dst_dir = dst_kind in ("empty", "nonempty")
                        if flags == NOREPLACE and dst_stat:
                            expected = errno.EEXIST
                        elif flags == EXCHANGE and not dst_stat:
                            expected = errno.ENOENT
                        elif flags == 0 and dst_stat:
                            if not src_dir and dst_dir:
                                expected = errno.EISDIR
                            elif src_dir and not dst_dir:
                                expected = errno.ENOTDIR
                            elif dst_kind == "nonempty":
                                expected = errno.ENOTEMPTY
                        if expected:
                            self.error(expected, src, dst, flags)
                            self.assertEqual(src.lstat().st_ino, src_stat.st_ino)
                            if dst_stat:
                                self.assertEqual(dst.lstat().st_ino, dst_stat.st_ino)
                            else:
                                self.assertFalse(os.path.lexists(dst))
                            continue
                        rename(src, dst, flags)
                        self.assertEqual(dst.lstat().st_ino, src_stat.st_ino)
                        if src_kind == "nonempty":
                            self.assertEqual((dst / "child").read_bytes(), b"child")
                        if src_kind == "symlink":
                            self.assertEqual(os.readlink(dst), "missing-target")
                        if flags == EXCHANGE:
                            self.assertEqual(src.lstat().st_ino, dst_stat.st_ino)
                            if dst_kind == "nonempty":
                                self.assertEqual((src / "child").read_bytes(), b"child")
                            if dst_kind == "symlink":
                                self.assertEqual(os.readlink(src), "missing-target")
                        else:
                            self.assertFalse(os.path.lexists(src))

    def test_same_inode(self):
        src, alias = self.base / "file", self.base / "alias"
        src.write_bytes(b"payload")
        os.link(src, alias)
        ino = src.stat().st_ino
        for flags in (0, NOREPLACE, EXCHANGE):
            for dst in (src, alias):
                if flags == NOREPLACE:
                    self.error(errno.EEXIST, src, dst, flags)
                else:
                    rename(src, dst, flags)
                for path in (src, alias):
                    self.assertEqual(path.stat().st_ino, ino)
                    self.assertEqual(path.stat().st_nlink, 2)

    def test_loops_and_missing_source(self):
        src = self.base / "a"
        (src / "b").mkdir(parents=True)
        for flags in (0, NOREPLACE):
            for dst in (src / "new", src / "b/new"):
                self.error(errno.EINVAL, src, dst, flags)
                self.assertTrue((src / "b").is_dir())
        for old, new in ((src, src / "b"), (src / "b", src)):
            self.error(errno.EINVAL, old, new, EXCHANGE)
        for flags in (0, NOREPLACE, EXCHANGE):
            self.error(errno.ENOENT, self.base / "missing", src, flags)

    def test_invalid_flags(self):
        src, dst = self.base / "file", self.base / "dest"
        src.touch()
        for flags in (NOREPLACE | EXCHANGE, WHITEOUT | EXCHANGE, 8, 0x10000):
            self.error(errno.EINVAL, src, dst, flags)
            self.assertTrue(src.exists())
            self.assertFalse(dst.exists())

    def test_dirfds_and_open_descriptors(self):
        p, q = self.base / "p", self.base / "q"
        p.mkdir()
        q.mkdir()
        (p / "a").write_bytes(b"a")
        (q / "b").write_bytes(b"b")
        with (p / "a").open("rb") as a, (q / "b").open("rb") as b:
            pfd = os.open(p, os.O_RDONLY | os.O_DIRECTORY)
            qfd = os.open(q, os.O_RDONLY | os.O_DIRECTORY)
            try:
                rename("a", "b", EXCHANGE, pfd, qfd)
                self.assertEqual((p / "a").read_bytes(), b"b")
                self.assertEqual((q / "b").read_bytes(), b"a")
                self.assertEqual(a.read(), b"a")
                self.assertEqual(b.read(), b"b")
                rename("b", "c", NOREPLACE, qfd, pfd)
                self.assertEqual((p / "c").read_bytes(), b"a")
                rename("c", "a", 0, pfd, pfd)
                b.seek(0)
                self.assertEqual(b.read(), b"b")
            finally:
                os.close(pfd)
                os.close(qfd)

    def test_noreplace_race(self):
        for iteration in range(20):
            paths = [self.base / f"src-{iteration}-{i}" for i in range(2)]
            dst = self.base / f"dst-{iteration}"
            for i, path in enumerate(paths):
                path.write_bytes(bytes([i]))
            barrier = threading.Barrier(2)

            def contender(path):
                barrier.wait()
                try:
                    rename(path, dst, NOREPLACE)
                    return 0
                except OSError as ex:
                    return ex.errno

            with concurrent.futures.ThreadPoolExecutor(2) as pool:
                results = list(pool.map(contender, paths))
            self.assertEqual(sorted(results), [0, errno.EEXIST])
            winner = results.index(0)
            self.assertEqual(dst.read_bytes(), bytes([winner]))
            self.assertFalse(paths[winner].exists())
            self.assertEqual(paths[1 - winner].read_bytes(), bytes([1 - winner]))

    def test_fuse_rejected_flags(self):
        if not self.mount:
            self.skipTest("requires a 3FS mount")
        src, dst = self.base / "src", self.base / "dst"
        src.touch()
        rename(src, dst, NOREPLACE)
        # A rejected operation must not set the kernel's no_rename2 latch.
        for flags in (WHITEOUT, WHITEOUT | NOREPLACE):
            before = dst.lstat()
            # Some kernels require CAP_MKNOD for WHITEOUT before calling FUSE.
            # An unprivileged runner then gets EPERM rather than FUSE's EINVAL.
            with self.assertRaises(OSError) as caught:
                rename(dst, src, flags)
            self.assertIn(caught.exception.errno, (errno.EINVAL, errno.EPERM))
            self.assertEqual(dst.lstat().st_ino, before.st_ino)
            self.assertFalse(os.path.lexists(src))
            rename(dst, src, NOREPLACE)
            rename(src, dst, NOREPLACE)
        # Virtual commands must never consume a flagged rename as rm-rf.
        self.error(errno.EINVAL, dst, self.mount / "3fs-virt/rm-rf/ignored", NOREPLACE)
        self.assertTrue(dst.exists())
        virtual = self.mount / "3fs-virt/get-conf/usr.attr_timeout"
        # With default_permissions, the kernel may reject this read-only
        # parent before FUSE receives the request. Either way no move occurs.
        with self.assertRaises(OSError) as caught:
            rename(virtual, src, NOREPLACE)
        self.assertIn(caught.exception.errno, (errno.EINVAL, errno.EACCES, errno.EPERM))
        self.assertTrue(os.path.lexists(virtual))
        self.assertFalse(src.exists())
        src.touch()
        with self.assertRaises(OSError) as caught:
            rename(src, virtual, EXCHANGE)
        self.assertIn(caught.exception.errno, (errno.EINVAL, errno.EACCES, errno.EPERM))
        self.assertTrue(src.exists())
        self.assertTrue(os.path.lexists(virtual))
        rename(src, dst, EXCHANGE)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--mount", type=Path)
    args = parser.parse_args()
    Renameat2Test.root = args.directory.resolve()
    Renameat2Test.mount = args.mount.resolve() if args.mount else None
    suite = unittest.defaultTestLoader.loadTestsFromTestCase(Renameat2Test)
    result = unittest.TextTestRunner(verbosity=2).run(suite)
    raise SystemExit(not result.wasSuccessful())
