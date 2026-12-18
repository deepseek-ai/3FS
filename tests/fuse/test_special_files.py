#!/usr/bin/env python3
"""FIFO and Unix domain socket files on a 3FS mount (fuse enable_special_files=true).

Usage: test_special_files.py <writable dir on the mount>
       test_special_files.py <dir> --unchecked-peer <the same dir on a mount without default_permissions>
Both kinds are served by the local kernel: processes of this host talk through them,
3FS only stores the name and attributes.
"""
import ctypes
import errno
import os
import shutil
import socket
import stat
import sys
import tempfile
import threading
import time
import unittest

# the CI mounts' attr_timeout (tests/fuse/config/hf3fs_fuse_main.toml)
ATTR_TIMEOUT = 2


class SpecialFilesTest(unittest.TestCase):
    root = None

    def setUp(self):
        self.base = tempfile.mkdtemp(prefix="special-", dir=self.root)
        self.addCleanup(shutil.rmtree, self.base, True)

    def path(self, name):
        return os.path.join(self.base, name)

    def test_fifo(self):
        fifo = self.path("fifo")
        os.mkfifo(fifo, 0o640)
        st = os.lstat(fifo)
        self.assertTrue(stat.S_ISFIFO(st.st_mode))
        self.assertEqual(stat.S_IMODE(st.st_mode), 0o640 & ~current_umask())
        self.assertEqual(st.st_size, 0)
        with self.assertRaises(FileExistsError):
            os.mkfifo(fifo)

        got = []

        def reader():
            with open(fifo, "rb") as f:
                got.append(f.read())

        t = threading.Thread(target=reader)
        t.start()
        with open(fifo, "wb") as f:
            f.write(b"hello through 3fs fifo")
        t.join(30)
        self.assertFalse(t.is_alive())
        self.assertEqual(got, [b"hello through 3fs fifo"])

        os.chmod(fifo, 0o600)
        self.assertEqual(stat.S_IMODE(os.lstat(fifo).st_mode), 0o600)
        with self.assertRaises(OSError) as caught:
            os.truncate(fifo, 0)
        self.assertEqual(caught.exception.errno, errno.EINVAL)

    def test_open_fifo_after_unlink(self):
        # meta drops the inode with its last link; an open fd must still fstat, like on a local fs
        fifo = self.path("fifo")
        os.mkfifo(fifo, 0o640)
        fd = os.open(fifo, os.O_RDWR | os.O_NONBLOCK)
        self.addCleanup(os.close, fd)
        ino = os.fstat(fd).st_ino
        os.unlink(fifo)
        time.sleep(ATTR_TIMEOUT + 1)  # let the kernel's cached attributes expire
        st = os.fstat(fd)
        self.assertTrue(stat.S_ISFIFO(st.st_mode))
        self.assertEqual(st.st_ino, ino)
        self.assertEqual(st.st_nlink, 0)
        os.write(fd, b"x")
        self.assertEqual(os.read(fd, 1), b"x")
        self.assertFalse(os.path.lexists(fifo))

    def test_socket(self):
        path = self.path("sock")
        server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.addCleanup(server.close)
        server.bind(path)
        server.listen(1)
        self.assertTrue(stat.S_ISSOCK(os.lstat(path).st_mode))

        client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.addCleanup(client.close)
        client.connect(path)
        conn, _ = server.accept()
        self.addCleanup(conn.close)
        client.sendall(b"ping")
        self.assertEqual(conn.recv(4), b"ping")

        # a second bind to an existing path fails like on any filesystem
        other = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.addCleanup(other.close)
        with self.assertRaises(OSError) as caught:
            other.bind(path)
        self.assertEqual(caught.exception.errno, errno.EADDRINUSE)

    def test_namespace_ops(self):
        fifo = self.path("fifo")
        os.mkfifo(fifo)
        os.link(fifo, self.path("link"))
        self.assertEqual(os.lstat(fifo).st_nlink, 2)
        os.rename(self.path("link"), self.path("renamed"))
        self.assertEqual(os.lstat(self.path("renamed")).st_ino, os.lstat(fifo).st_ino)
        entries = {e.name: e for e in os.scandir(self.base)}
        self.assertEqual(set(entries), {"fifo", "renamed"})
        self.assertFalse(entries["fifo"].is_file(follow_symlinks=False))
        self.assertTrue(stat.S_ISFIFO(entries["fifo"].stat(follow_symlinks=False).st_mode))
        with self.assertRaises(NotADirectoryError):
            os.rmdir(fifo)
        with self.assertRaises(NotADirectoryError):
            os.mkdir(os.path.join(fifo, "child"))
        os.unlink(fifo)
        self.assertEqual(os.lstat(self.path("renamed")).st_nlink, 1)

        # a regular file renamed over a FIFO replaces it
        with open(self.path("file"), "wb") as f:
            f.write(b"data")
        os.rename(self.path("file"), self.path("renamed"))
        self.assertTrue(stat.S_ISREG(os.lstat(self.path("renamed")).st_mode))

        # recursive removal of a tree holding special files
        tree = self.path("tree/sub")
        os.makedirs(tree)
        os.mkfifo(os.path.join(tree, "fifo"))
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.bind(os.path.join(tree, "sock"))
        shutil.rmtree(self.path("tree"))
        self.assertFalse(os.path.exists(self.path("tree")))

    def test_readdir_type(self):
        # plain readdir and readdirplus must both report the type without a stat
        os.mkfifo(self.path("fifo"))
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.bind(self.path("sock"))
        types = dirent_types(self.base)
        self.assertEqual(types["fifo"], DT_FIFO)
        self.assertEqual(types["sock"], DT_SOCK)

    def test_devices_rejected(self):
        if os.geteuid() != 0:
            self.skipTest("mknod of devices needs CAP_MKNOD")
        with self.assertRaises(PermissionError):
            os.mknod(self.path("null"), 0o600 | stat.S_IFCHR, os.makedev(1, 3))


def current_umask():
    mask = os.umask(0)
    os.umask(mask)
    return mask


DT_FIFO, DT_SOCK = 1, 12


class Dirent(ctypes.Structure):
    # glibc struct dirent on 64-bit Linux
    _fields_ = [("d_ino", ctypes.c_uint64), ("d_off", ctypes.c_int64), ("d_reclen", ctypes.c_ushort),
                ("d_type", ctypes.c_ubyte), ("d_name", ctypes.c_char * 256)]


LIBC = ctypes.CDLL(None, use_errno=True)
LIBC.opendir.restype = ctypes.c_void_p
LIBC.opendir.argtypes = [ctypes.c_char_p]
LIBC.readdir.restype = ctypes.POINTER(Dirent)
LIBC.readdir.argtypes = [ctypes.c_void_p]
LIBC.closedir.argtypes = [ctypes.c_void_p]


def dirent_types(path):
    """d_type of every entry, straight from readdir(3) (os.scandir hides DT_UNKNOWN behind a stat)."""
    d = LIBC.opendir(os.fsencode(path))
    if not d:
        code = ctypes.get_errno()
        raise OSError(code, os.strerror(code), path)
    try:
        types = {}
        while True:
            ent = LIBC.readdir(d)
            if not ent:
                return types
            types[os.fsdecode(ent.contents.d_name)] = ent.contents.d_type
    finally:
        LIBC.closedir(d)


def check_unchecked_peer(root, peer):
    """Without default_permissions nothing enforces the mode of a FIFO or socket, as the kernel
    opens them without a FUSE open. Such a mount lists their names but neither creates nor
    exposes them."""
    base = tempfile.mkdtemp(prefix="special-peer-", dir=root)
    try:
        os.mkfifo(os.path.join(base, "fifo"), 0o600)
        peer_base = os.path.join(peer, os.path.basename(base))
        types = dirent_types(peer_base)
        assert types.get("fifo") == DT_FIFO, types
        fifo = os.path.join(peer_base, "fifo")
        for name, op in (("lstat", os.lstat), ("open", lambda p: os.open(p, os.O_RDWR | os.O_NONBLOCK))):
            try:
                op(fifo)
            except OSError as e:
                assert e.errno == errno.EOPNOTSUPP, (name, e)
            else:
                raise AssertionError(f"{name} of a special file succeeded on {peer}")
        try:
            os.mkfifo(os.path.join(peer_base, "new"), 0o600)
        except OSError as e:
            assert e.errno == errno.EPERM, e
        else:
            raise AssertionError(f"mkfifo succeeded on {peer}")
    finally:
        shutil.rmtree(base, True)
    print("unchecked peer: ok")


if __name__ == "__main__":
    if len(sys.argv) == 4 and sys.argv[2] == "--unchecked-peer":
        check_unchecked_peer(sys.argv[1], sys.argv[3])
        sys.exit(0)
    SpecialFilesTest.root = sys.argv.pop(1)
    unittest.main(verbosity=2)
