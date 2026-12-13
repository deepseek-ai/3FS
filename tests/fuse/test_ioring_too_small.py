#!/usr/bin/env python3
"""Regression test: a shared-memory file too small for an io ring must be rejected.

`IoRing::ioRingEntries()` used to underflow for buffers smaller than the fixed
overhead (4096 page reserve + 4 head/tail markers + sem_t = 4144 bytes), report
2147483646 entries, and let `IovTable::addIov()` accept the registration.  The
IoRing constructor then aborted the fuse daemon.

The test registers a ring backed by a 100-byte /dev/shm file and expects the
daemon to reject it (EINVAL).  On an unfixed build the symlink fails with
ECONNABORTED because the daemon aborts.
"""

import argparse
import errno
import os
import shutil
import sys
import uuid

# Mirrors IoRing::ioRingFixedBytes()/ioRingEntryBytes() for x86-64/aarch64:
# 4096 + 4 * sizeof(int32_t) + sizeof(sem_t)
IO_RING_FIXED_BYTES = 4096 + 16 + 32
# sizeof(IoArgs) + sizeof(IoCqe) + sizeof(IoSqe)
IO_RING_ENTRY_BYTES = 56 + 24 + 16


def register_ring(mount_point, size):
    """Create a `size`-byte shm file and register it as a read ring of depth 1."""
    iov = str(uuid.uuid4())
    shm = f"/dev/shm/hf3fs-iov-{iov}"
    with open(shm, "wb") as f:
        f.truncate(size)
    link = os.path.join(mount_point, "3fs-virt", "iovs", f"{iov}.r1.t0")
    try:
        os.symlink(shm, link)
    except OSError:
        os.unlink(shm)
        raise
    return shm, link


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("mount_point", type=str)
    parser.add_argument("test_path", type=str)
    args = parser.parse_args()

    iovs = os.path.join(args.mount_point, "3fs-virt", "iovs")
    if not os.path.isdir(iovs):
        sys.exit(f"{iovs} not found, is {args.mount_point} a 3FS mount?")

    # A buffer that cannot hold the fixed overhead plus one entry is not a ring.
    try:
        shm, _ = register_ring(args.mount_point, 100)
    except OSError as ex:
        if ex.errno != errno.EINVAL:
            sys.exit(f"100-byte shm returned errno {ex.errno} ({ex.strerror}), expected EINVAL")
    else:
        sys.exit("100-byte shm was accepted as an io ring")

    # The daemon must still be alive after the rejection.
    os.listdir(args.mount_point)

    # A correctly sized ring must still be accepted.
    size = IO_RING_FIXED_BYTES + IO_RING_ENTRY_BYTES * 2
    shm, link = register_ring(args.mount_point, size)
    os.unlink(link)
    os.unlink(shm)

    print("test finish")


if __name__ == "__main__":
    main()
