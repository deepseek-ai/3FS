#!/usr/bin/env python3
"""Bounded metadata workload spanning directory startup on existing FUSE mounts.

run.sh starts the directory only after the ready file appears. Lifecycle logs
are emitted after the FDB transitions commit; require successful operations
while WRITE_ONLY and after every logical shard becomes ACTIVE. The outer shell
also imposes a timeout, since a stuck filesystem syscall cannot check a deadline.
"""

import os
from pathlib import Path
import re
import stat
import sys
import time


SHARDS = set(range(128))
TRANSITION = re.compile(r"Cache shard (\d+) instance \S+: \w+ -> (\w+)")


def phases(log):
    states = {}
    if log.exists():
        for shard, phase in TRANSITION.findall(log.read_text(errors="replace")):
            states[int(shard)] = phase
    if any(phase in {"Drain", "Standby"} for phase in states.values()):
        raise AssertionError(f"directory retired during activation: {states}")
    return states


def check_active(log):
    states = phases(log)
    assert set(states) == SHARDS and all(p == "Active" for p in states.values()), states
    print("All 128 directory shards remain ACTIVE", flush=True)


def exercise(root, peer, iteration):
    # Revisit an inode created before startup so cache entries cross the fence.
    stable = root / "stable"
    mode = 0o600 if iteration % 2 else 0o640
    stable.chmod(mode)
    for _ in range(2):
        assert stat.S_IMODE(stable.stat().st_mode) == mode
    # Fresh names avoid the peer mount's kernel dentry/attribute TTLs. Listing
    # and the next mutation reuse the same directory, testing range invalidation.
    name = f"entry-{iteration}"
    path = root / name
    path.touch()
    assert stat.S_ISREG((peer / name).stat().st_mode)
    assert set(os.listdir(peer)) == {"stable", name}
    renamed = name + "-renamed"
    path.rename(root / renamed)
    assert set(os.listdir(peer)) == {"stable", renamed}
    (root / renamed).unlink()
    assert os.listdir(peer) == ["stable"]


def main():
    root, peer, log, ready = map(Path, sys.argv[1:])
    root.mkdir()
    (root / "stable").touch()
    assert not phases(log), "directory already started before BYPASS coverage"
    exercise(root, peer, 0)
    ready.touch()
    print("BYPASS metadata operations passed", flush=True)

    deadline = time.monotonic() + 100
    write_only_rounds = 0
    active_rounds = 0
    active_since = None
    iteration = 0
    while time.monotonic() < deadline:
        before = phases(log)
        iteration += 1
        exercise(root, peer, iteration)
        after = phases(log)
        # Count only rounds fully inside the write-only window, not one that
        # finished before the daemon started or crossed the ACTIVE transition.
        if "WriteOnly" in before.values() and "Active" not in after.values():
            write_only_rounds += 1
        if set(before) == SHARDS and all(p == "Active" for p in before.values()):
            active_rounds += 1
            if active_since is None:
                active_since = time.monotonic()
            # Keep working through one full control-view TTL (5s), so existing
            # Meta clients refresh their pre-activation permits before returning.
            if time.monotonic() - active_since >= 5:
                assert write_only_rounds, "no successful metadata round during WRITE_ONLY"
                print(f"WRITE_ONLY rounds={write_only_rounds}, ACTIVE rounds={active_rounds}, "
                      f"active shards={len(before)}", flush=True)
                (root / "stable").unlink()
                root.rmdir()
                return
        time.sleep(0.02)
    raise AssertionError(f"directory activation timed out: {phases(log)}")


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--check-active":
        check_active(Path(sys.argv[2]))
    else:
        main()
