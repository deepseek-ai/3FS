#!/usr/bin/env python3
"""End-to-end chown-transfer through FUSE and admin_cli.

Run as root on one of run.sh's blob-enabled mounts: they use a root token and allow_other, hence
default_permissions, so the kernel rejects a plain chown and Meta trusts the caller's uid/gid. The script registers
its own users with admin_cli, acts as them in child processes and transfers inodes with the Meta JSON chown.
"""

import argparse
import contextlib
import errno
import fcntl
import json
import os
from pathlib import Path
import pickle
import random
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import traceback
import uuid

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tools.fs import hf3fs_chown
from tools.fs.meta_json import meta_json, meta_json_ioctl

DELETE_DIR = ".hf3fs_delete"


@contextlib.contextmanager
def expect_errno(*codes):
    try:
        yield
    except OSError as error:
        assert error.errno in codes, f"expected errno {codes}, got {error}"
    else:
        raise AssertionError(f"operation succeeded, expected errno {codes}")


class User:
    def __init__(self, uid, name, groups=(), caps=None, admin=False):
        # admin_cli user-add gives a user the gid equal to its uid
        self.uid, self.gid, self.name = uid, uid, name
        self.groups, self.caps, self.admin = list(groups), caps, admin


def run_as(user, fn, *args):
    """Run fn(*args) in a child process with the user's credentials; return its result or raise its OSError."""
    read_end, write_end = os.pipe()
    pid = os.fork()
    if pid == 0:
        try:
            os.close(read_end)
            try:
                os.setgroups(user.groups)
                os.setresgid(user.gid, user.gid, user.gid)
                os.setresuid(user.uid, user.uid, user.uid)
                result = ("ok", fn(*args))
            except OSError as error:
                result = ("oserror", error.errno, str(error))
            except BaseException:
                result = ("error", traceback.format_exc())
            with os.fdopen(write_end, "wb") as pipe:
                pipe.write(pickle.dumps(result))
        finally:
            os._exit(0)
    os.close(write_end)
    with os.fdopen(read_end, "rb") as pipe:
        data = pipe.read()
    _, status = os.waitpid(pid, 0)
    assert status == 0 and data, f"child acting as uid {user.uid} died, status {status}"
    result = pickle.loads(data)
    if result[0] == "oserror":
        raise OSError(result[1], result[2])
    if result[0] == "error":
        raise AssertionError(f"as uid {user.uid}:\n{result[1]}")
    return result[1]


class AdminCli:
    def __init__(self, command):
        # Keep the caller's working directory, which relative binary, config and FDB paths depend on; only move
        # admin_cli's ./cli.log, so that root leaves no file of its own there.
        self.logdir = tempfile.mkdtemp(prefix="chown-transfer-cli-")
        self.command = shlex.split(command)
        split = self.command.index("--") if "--" in self.command else len(self.command)
        log = f"--config.log=DBG:normal; normal=file:path={self.logdir}/cli.log,async=true,sync_level=ERR"
        self.command.insert(split, log)

    def __call__(self, *args, ok=True):
        proc = subprocess.run(self.command + [str(arg) for arg in args], capture_output=True, text=True)
        output = proc.stdout + proc.stderr
        assert (proc.returncode == 0) == ok, f"admin_cli {' '.join(map(str, args))} exited {proc.returncode}:\n{output}"
        return output


def field(output, name):
    """The value of a row of an admin_cli key/value table; columns are separated by two or more spaces."""
    match = re.search(rf"^{re.escape(name)}  +(.*?)\s*$", output, re.MULTILINE)
    assert match, f"no {name} in:\n{output}"
    return match.group(1)


def column(output, uid, name):
    """The `name` column of the row of `uid` in a table with a header row."""
    rows = [re.split(r"  +", line.strip()) for line in output.splitlines() if line.strip()]
    header = next(row for row in rows if name in row)
    row = next(row for row in rows if row[0] == str(uid))
    return row[header.index(name)]


def drop_user_cache(admin, uid):
    """Every Meta must drop the cached user, or one of them keeps serving the old capabilities."""
    output = admin("drop-user-cache", "-u", uid)
    rows = [line.split() for line in output.splitlines() if re.match(r"\d+  ", line)]
    assert rows and all(row[1] == "Succeed" for row in rows), output


def chown_fd(path, args, directory=False):
    """The JSON chown on an opened file or directory: FUSE binds the request to its inode."""
    fd = os.open(path, os.O_RDONLY | (os.O_DIRECTORY if directory else 0))
    try:
        return json.loads(meta_json_ioctl(fd, json.dumps({"op": "chown", "args": args})))
    finally:
        os.close(fd)


def chown_inode(mount, inode, args):
    """Unbound JSON chown through the command file (rejected for all inode types)."""
    return json.loads(meta_json(str(mount), json.dumps({"op": "chown", "args": dict(args, inode=inode)})))


def create_blob_dir(parent, name, perm):
    """HF3FS_IOC_CREATE_BLOB_DIR, see tests/fuse/test_blob_dir.py."""
    payload = json.dumps({"name": name, "perm": perm}).encode()
    fd = os.open(parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.ioctl(fd, (1 << 30) | (len(payload) << 16) | (ord("h") << 8) | 16, payload)
    finally:
        os.close(fd)


def put(path, data):
    fd = os.open(path, os.O_CREAT | os.O_WRONLY | os.O_EXCL)
    try:
        os.write(fd, data)
    finally:
        os.close(fd)  # commits the blob


def delete_blob(portal_dirfd, name):
    fd = os.open(name, os.O_WRONLY | os.O_CREAT, dir_fd=portal_dirfd)
    try:
        os.fsync(fd)  # commits the deletion
    finally:
        os.close(fd)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mount")
    parser.add_argument("--admin-cli", required=True, help="the admin_cli command line, e.g. 'admin_cli --cfg x --'")
    args = parser.parse_args()
    assert os.geteuid() == 0, "run as root: the test acts as the users it registers"
    mount = Path(args.mount)
    admin = AdminCli(args.admin_cli)

    base = random.randrange(60000, 69000, 10)
    shared, sender_group, foreign, unregistered = base + 6, base + 7, base + 8, base + 9
    sender = User(base + 1, "ct-sender", [sender_group], caps="chown-transfer")
    alice = User(base + 2, "ct-alice", [shared])
    bob = User(base + 3, "ct-bob")
    admin_user = User(base + 4, "ct-admin", admin=True)
    sender2 = User(base + 5, "ct-sender2", caps="chown-transfer")

    print("### admin_cli grants chown-transfer", flush=True)
    for user in (sender, alice, bob, admin_user, sender2):
        command = ["user-add", user.uid, user.name]
        if user.groups:
            command += ["--groups", ",".join(map(str, user.groups))]
        if user.caps:
            command += ["--caps", user.caps]
        if user.admin:
            command += ["--admin"]
        assert field(admin(*command), "Capabilities") == (user.caps or "none")
    assert "unknown user capability" in admin("user-add", unregistered, "ct-bad", "--caps", "bogus", ok=False)
    listing = admin("user-list")
    assert column(listing, sender.uid, "Capabilities") == "chown-transfer", listing
    assert column(listing, alice.uid, "Capabilities") == "none", listing
    assert field(admin("user-stat", sender.uid), "Capabilities") == "chown-transfer"

    work = mount / f"chown-transfer-{uuid.uuid4().hex[:8]}"
    work.mkdir()
    os.chmod(work, 0o777)
    names = ("private", "readable", "dir", "link", "suid", "other")
    private, readable, directory, link, privileged, other = (work / name for name in names)
    blobs = work / "blobs"

    def produce():
        private.write_text("payload")
        os.chmod(private, 0o600)
        readable.write_text("readable")
        os.chmod(readable, 0o644)
        directory.mkdir()
        os.chmod(directory, 0o2775)
        os.symlink("private", link)
        privileged.write_text("x")
        os.chmod(privileged, 0o6755)
        other.write_text("x")
        create_blob_dir(work, blobs.name, 0o700)
        put(blobs / "victim", b"keep")
        return os.lstat(link).st_ino

    link_ino = run_as(sender, produce)

    print("### the kernel rejects a plain chown without CAP_CHOWN", flush=True)
    with expect_errno(errno.EPERM):
        run_as(sender, os.chown, private, alice.uid, -1)

    print("### transfer through an fd", flush=True)

    def transfer_private():
        assert os.stat(private).st_uid == sender.uid  # caches the attributes in the kernel
        response = chown_fd(private, {"uid": alice.uid, "gid": shared})
        after = os.stat(private)  # within attr_timeout, fresh only because FUSE dropped the cached attributes
        with expect_errno(errno.EACCES):
            open(private).close()
        return response, after.st_uid, after.st_gid

    response, uid, gid = run_as(sender, transfer_private)
    assert (response["uid"], response["gid"], response["original_owner"]) == (alice.uid, shared, sender.uid), response
    assert (uid, gid) == (alice.uid, shared)
    assert run_as(alice, private.read_text) == "payload"
    # The new owner has ordinary owner rights, but no capability.
    run_as(alice, os.chmod, private, 0o640)
    with expect_errno(errno.EPERM):
        run_as(alice, chown_fd, private, {"uid": bob.uid})

    # Retrying the same transfer succeeds without a change; the inode is no longer the sender's to give.
    assert run_as(sender, chown_fd, readable, {"uid": alice.uid})["uid"] == alice.uid
    assert run_as(sender, chown_fd, readable, {"uid": alice.uid})["original_owner"] == sender.uid
    with expect_errno(errno.EPERM):
        run_as(sender, chown_fd, readable, {"uid": bob.uid})

    print("### set-ID bits are dropped, directories and symlinks transfer too", flush=True)
    assert run_as(sender, chown_fd, privileged, {"uid": alice.uid})["perm"] == 0o755
    response = run_as(sender, chown_fd, directory, {"uid": alice.uid, "gid": alice.gid}, True)
    assert (response["uid"], response["gid"], response["perm"]) == (alice.uid, alice.gid, 0o775), response
    assert os.lstat(link).st_uid == sender.uid  # caches the attributes in the kernel
    response = run_as(sender, chown_fd, work, {"name": "link", "uid": alice.uid}, True)
    assert (response["uid"], response["original_owner"]) == (alice.uid, sender.uid), response
    assert os.lstat(link).st_uid == alice.uid
    stat = admin("stat", f"{work.name}/link")  # does not follow the link
    assert field(stat, "Type") == "Symlink" and field(stat, "Uid") == str(alice.uid), stat
    assert field(stat, "OriginalOwner") == str(sender.uid), stat
    # Unbound command-file chown (args.inode) is rejected for all inode types.
    for ino in (link_ino, os.stat(other).st_ino):
        with expect_errno(errno.EINVAL):
            run_as(sender, chown_inode, mount, ino, {"uid": alice.uid})

    # A blob directory transfers like any directory. Its portals keep their ACL until the regular revalidation
    # interval, so the test does not assert them here.
    print("### a blob directory transfers like any directory", flush=True)
    run_as(sender, chown_fd, blobs, {"uid": alice.uid}, True)
    assert os.stat(blobs).st_uid == alice.uid
    assert (blobs / "victim").read_bytes() == b"keep"

    print("### rejected targets, groups and callers", flush=True)
    for target in (0, admin_user.uid, sender2.uid, unregistered):
        with expect_errno(errno.EPERM):
            run_as(sender, chown_fd, other, {"uid": target})
    with expect_errno(errno.EPERM):
        run_as(sender, chown_fd, other, {"uid": alice.uid, "gid": foreign})
    with expect_errno(errno.EINVAL):
        run_as(sender, chown_fd, other, {})
    bobs = work / "bob"
    run_as(bob, bobs.write_text, "x")
    with expect_errno(errno.EPERM):
        run_as(bob, chown_fd, bobs, {"uid": alice.uid})
    assert field(admin("stat", f"{work.name}/other"), "Uid") == str(sender.uid)

    print("### the first transfer stays recorded", flush=True)
    os.chown(private, bob.uid, -1)
    stat = admin("stat", f"{work.name}/private")
    assert field(stat, "Uid") == str(bob.uid) and field(stat, "OriginalOwner") == str(sender.uid), stat
    assert "OriginalOwner" not in admin("stat", f"{work.name}/other")

    print("### admin_cli revokes and grants again", flush=True)
    admin("user-set", sender.uid, "--caps", "none", "--add-caps", "0x100", ok=False)
    admin("user-set", sender.uid, "--add-caps", "0x100", "--remove-caps", "chown-transfer", ok=False)
    admin("user-set", sender.uid, "--remove-caps", "chown-transfer,bogus", ok=False)
    assert field(admin("user-stat", sender.uid), "Capabilities") == "chown-transfer"
    both_caps = "chown-transfer,0x100"
    assert field(admin("user-set", sender.uid, "--add-caps", "0x100"), "Capabilities") == both_caps
    for _ in range(2):
        assert field(admin("user-set", sender.uid, "--remove-caps", "chown-transfer"), "Capabilities") == "0x100"
    drop_user_cache(admin, sender.uid)
    with expect_errno(errno.EPERM):
        run_as(sender, chown_fd, other, {"uid": alice.uid})
    for _ in range(2):
        assert field(admin("user-set", sender.uid, "--add-caps", "chown-transfer"), "Capabilities") == both_caps
    drop_user_cache(admin, sender.uid)
    assert run_as(sender, chown_fd, other, {"uid": alice.uid})["original_owner"] == sender.uid
    assert field(admin("user-set", sender.uid, "--caps", "chown-transfer"), "Capabilities") == "chown-transfer"
    assert field(admin("user-set", sender.uid, "--caps", "none"), "Capabilities") == "none"

    # The hf3fs_chown.py section below transfers as sender, so restore the capability revoked just above.
    assert field(admin("user-set", sender.uid, "--add-caps", "chown-transfer"), "Capabilities") == "chown-transfer"
    drop_user_cache(admin, sender.uid)
    print("### tools/fs/hf3fs_chown.py single, symlink, 0000 file, and recursive post-order", flush=True)
    tree = work / "tree"
    sub = tree / "sub"
    leaf = sub / "leaf.bin"
    secret = tree / "secret.bin"
    tlink = tree / "latest.lnk"
    tblob = tree / "blobs"

    def produce_tree():
        tree.mkdir(mode=0o700)
        os.chmod(tree, 0o700)
        sub.mkdir(mode=0o700)
        os.chmod(sub, 0o700)
        leaf.write_text("data")
        secret.write_text("hidden")
        os.chmod(secret, 0o000)
        os.symlink("sub/leaf.bin", tlink)
        create_blob_dir(tree, tblob.name, 0o700)
        put(tblob / "blob-item", b"blob-data")

    run_as(sender, produce_tree)
    # CLI recursive mode transfers 0700 dirs, 0000 file, symlink, and blob dir in parallel post-order.
    assert run_as(sender, hf3fs_chown.main, ["-R", "-j", "4", f"{alice.uid}:{shared}", str(tree)]) == 0
    for item in (tree, sub, leaf, secret, tlink, tblob):
        st = os.lstat(item)
        assert (st.st_uid, st.st_gid) == (alice.uid, shared), (item, st.st_uid, st.st_gid)
    # Clean up blob dir inside tree before final rmtree.
    tportal = os.open(tblob / DELETE_DIR, os.O_RDONLY | os.O_DIRECTORY)
    try:
        delete_blob(tportal, "blob-item")
    finally:
        os.close(tportal)
    os.rmdir(tblob)
    # Function API on a single 0000 file and symlink (--no-dereference / follow_symlinks=False).
    single_secret = work / "single-secret"
    single_link = work / "single-link"

    def produce_singles():
        single_secret.write_text("x")
        os.chmod(single_secret, 0o000)
        os.symlink("single-secret", single_link)

    run_as(sender, produce_singles)
    assert run_as(sender, lambda: hf3fs_chown.chown(single_secret, alice.uid, shared, follow_symlinks=True)) is None
    assert os.lstat(single_secret).st_uid == alice.uid
    assert run_as(sender, lambda: hf3fs_chown.chown(single_link, alice.uid, follow_symlinks=False)) is None
    assert os.lstat(single_link).st_uid == alice.uid

    portal = os.open(blobs / DELETE_DIR, os.O_RDONLY | os.O_DIRECTORY)
    try:
        delete_blob(portal, "victim")
    finally:
        os.close(portal)
    os.rmdir(blobs)
    shutil.rmtree(work)
    shutil.rmtree(admin.logdir)
    print("chown-transfer test passed", flush=True)


if __name__ == "__main__":
    main()
