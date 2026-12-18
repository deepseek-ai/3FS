import os

from hf3fs_py_fuse_io import extract_mount_point


def _existing_ancestor(p):
    cur = os.path.realpath(os.fspath(p))
    while not os.path.exists(cur):
        parent = os.path.dirname(cur)
        if parent == cur:
            break
        cur = parent
    return cur


def get_mount_point(p):
    """Return the 3FS mount point containing path p, or None if p is not on 3FS."""
    return extract_mount_point(_existing_ancestor(p))


def check_on_hf3fs(p):
    """Return True if path p resides under a mounted 3FS filesystem."""
    return get_mount_point(p) is not None

