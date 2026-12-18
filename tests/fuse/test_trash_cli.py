#!/usr/bin/env python3
"""Integration tests for trash_cli in the TEST_FUSE_SUDO stage of FUSE CI.

trash_cli moves data to the target user's trash as that user. Meta checks
ownership so users can trash their own files but cannot trash another user's files.

Assign synthetic UIDs via chown independently of the runner's OS UID.
  A = 60001 (--user cli-user-a), B = 60002 (--user cli-user-b).
"""
import argparse
import json
import os
import pwd
import subprocess
import sys

UID_A = 60001
UID_B = 60002
USER_A = "cli-user-a"
USER_B = "cli-user-b"


def sh(cmd):
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True)


def run_json(cmd):
    print("+", " ".join(cmd), flush=True)
    proc = subprocess.run(cmd, capture_output=True, text=True)
    try:
        out = json.loads(proc.stdout)
    except ValueError:
        print("stdout:\n" + proc.stdout, file=sys.stderr)
        print("stderr:\n" + proc.stderr, file=sys.stderr)
        raise
    return proc.returncode, out


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("bin_dir", help="Directory containing the trash_cli binary")
    parser.add_argument("mount", help="FUSE mount point, e.g. tests/fuse/.../mnt1")
    args = parser.parse_args()

    binary = os.path.join(args.bin_dir, "trash_cli")
    assert os.path.isfile(binary) and os.access(binary, os.X_OK), binary

    mount = args.mount.rstrip("/")
    trash_root = os.path.join(mount, "trash")
    area = os.path.join(mount, "cli-test-area")
    me = os.geteuid()

    # ---- Setup (requires sudo) ----
    sh(["sudo", "rm", "-rf", area])
    sh(["sudo", "rm", "-rf",
        os.path.join(trash_root, USER_A),
        os.path.join(trash_root, USER_B)])
    if not os.path.isdir(trash_root):
        sh(["sudo", "mkdir", trash_root])
    sh(["sudo", "chmod", "0755", trash_root])
    sh(["sudo", "mkdir", "-p",
        area,
        os.path.join(area, "adir-a"),
        os.path.join(area, "adir-b")])
    sh(["sudo", "chmod", "0777", area])
    sh(["sudo", "chown", "-R", f"{UID_A}:{UID_A}", os.path.join(area, "adir-a")])
    sh(["sudo", "chown", "-R", f"{UID_B}:{UID_B}", os.path.join(area, "adir-b")])
    for uid, uname in ((UID_A, USER_A), (UID_B, USER_B)):
        user_trash = os.path.join(trash_root, uname)
        sh(["sudo", "mkdir", "-p", user_trash])
        sh(["sudo", "chown", f"{uid}:{uid}", user_trash])

    adir_a = os.path.join(area, "adir-a")
    adir_b = os.path.join(area, "adir-b")

    try:
        # ---- 1) A moves a directory owned by A to A's trash. ----
        rc, out = run_json(["sudo", binary,
                            "--trash-root", trash_root, "--user", USER_A,
                            "--expire-seconds", "7200", "--path", adir_a])
        assert rc == 0 and out["status"] == "ok", out
        assert len(out["items"]) == 1 and out["items"][0]["status"] == "ok", out
        trash_path = out["items"][0]["trash"]
        assert trash_path and trash_path.startswith(os.path.join(trash_root, USER_A) + "/"), out
        # trash_cleaner expects a three-part bucket name with a retention prefix (7200s -> 2h).
        bucket = out["bucket"]
        assert len(bucket.split("-")) == 3 and bucket.split("-")[0] == "2h", out
        assert not os.path.lexists(adir_a), adir_a
        assert os.path.exists(trash_path), trash_path

        # ---- 2) A cannot trash B's directory even with a mode 0777 parent. ----
        rc, out = run_json(["sudo", binary,
                            "--trash-root", trash_root, "--user", USER_A,
                            "--expire-seconds", "7200", "--path", adir_b])
        assert out["status"] == "ok", out
        assert len(out["items"]) == 1 and out["items"][0]["status"] != "ok", out
        assert os.path.isdir(adir_b), adir_b  # The original directory must remain.

        # ---- 3) A debug dry run reports the destination and leaves the source in place. ----
        adir_a2 = os.path.join(area, "adir-a2")
        sh(["sudo", "mkdir", "-p", adir_a2])
        sh(["sudo", "chown", "-R", f"{UID_A}:{UID_A}", adir_a2])
        rc, out = run_json(["sudo", binary,
                            "--trash-root", trash_root, "--user", USER_A,
                            "--expire-seconds", "7200", "--debug", "--path", adir_a2])
        assert rc == 0 and out["status"] == "ok", out
        assert len(out["items"]) == 1 and out["items"][0]["status"] == "ok", out
        assert not os.path.exists(out["items"][0]["trash"]), out
        assert os.path.isdir(adir_a2), adir_a2  # The source must remain.

        # ---- 3b) Move only the symlink, preserving the target even with a trailing slash. ----
        realdir = os.path.join(area, "realdir")
        sh(["sudo", "mkdir", "-p", realdir])
        keep_file = os.path.join(realdir, "keep.txt")
        sh(["sudo", "touch", keep_file])
        sh(["sudo", "chown", "-R", f"{UID_A}:{UID_A}", realdir])
        link_a = os.path.join(area, "link-a")   # Points to realdir. Pass a trailing slash.
        link_b = os.path.join(area, "link-b")   # Points to realdir. Omit the trailing slash.
        for link in (link_a, link_b):
            sh(["sudo", "rm", "-f", link])
            sh(["sudo", "ln", "-s", "realdir", link])
        # (Command-line path, symlink path, original link target string)
        link_cases = [
            (link_a + "/", link_a, os.readlink(link_a)),  # Trailing slash
            (link_b, link_b, os.readlink(link_b)),         # No trailing slash
        ]
        for argv_link, base_link, orig_target in link_cases:
            rc, out = run_json(["sudo", binary,
                                "--trash-root", trash_root, "--user", USER_A,
                                "--expire-seconds", "7200", "--path", argv_link])
            assert rc == 0 and out["status"] == "ok", out
            assert len(out["items"]) == 1 and out["items"][0]["status"] == "ok", out
            trash_path = out["items"][0]["trash"]
            # The symlink should move into a trash bucket with its target string intact.
            # The target directory and its contents must remain unchanged.
            assert os.path.islink(trash_path), trash_path
            assert os.readlink(trash_path) == orig_target, (trash_path, orig_target)
            assert not os.path.lexists(base_link), base_link
            assert os.path.isfile(keep_file), keep_file
            assert os.path.isdir(realdir), realdir
            assert trash_path.startswith(os.path.join(trash_root, USER_A) + "/"), trash_path

        # ---- 4) Invalid arguments must cause a nonzero exit. ----
        for argv in [
            ["--user", "no-such-user-xyz", "--path", adir_a2],   # Unknown user
            ["--user", USER_A, "--path", os.path.join(trash_root, USER_A)],  # Already in the trash
            ["--user", USER_A, "--path", "some/relative"],        # Relative path
            ["--user", USER_A, "--path", os.path.join(mount, "cli-test-area", "..", "cli-test-area", "adir-a2")],  # Contains ..
        ]:
            rc, out = run_json(["sudo", binary, "--trash-root", trash_root,
                                "--expire-seconds", "7200"] + argv)
            assert out["status"] != "ok" and rc != 0, out

        # ---- 5) An unprivileged runner acts as itself without extra capabilities. ----
        if me != 0:
            try:
                uname = pwd.getpwuid(me).pw_name
            except KeyError:
                uname = str(me)
            cur_trash = os.path.join(trash_root, uname)
            sh(["sudo", "mkdir", "-p", cur_trash])
            sh(["sudo", "chown", f"{me}:{me}", cur_trash])
            self_dir = os.path.join(area, "self-dir")
            sh(["sudo", "mkdir", "-p", self_dir])
            sh(["sudo", "chown", f"{me}:{me}", self_dir])
            rc, out = run_json([binary, "--trash-root", trash_root, "--user", uname,
                                "--expire-seconds", "7200", "--path", self_dir])
            assert rc == 0 and out["status"] == "ok", out
            assert out["items"][0]["status"] == "ok", out
            assert os.path.exists(out["items"][0]["trash"]), out
    finally:
        sh(["sudo", "rm", "-rf", area])
        sh(["sudo", "rm", "-rf",
            os.path.join(trash_root, USER_A),
            os.path.join(trash_root, USER_B)])

    print("test trash_cli finish")


if __name__ == "__main__":
    main()
