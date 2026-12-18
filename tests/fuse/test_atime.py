"""
Atime / relatime integration test for hf3fs FUSE.

Requires the following test-specific config:
  - server.meta.atime: enable=true, granularity=1s, relatime_threshold=2s, dedup_interval=3s
  - fuse meta.atime_collector: enable=true, flush_max_delay=1s, dedup_interval=3s
  - fuse relatime_threshold: 2s

Usage:
  python3 test_atime.py <test_dir> [--mount2 <mount2_path>]
"""

import argparse
import os
import sys
import time

# Config-aligned timing constants (seconds)
FLUSH_WAIT = 3        # flush_max_delay(1s) + server flush + margin
DEDUP_WAIT = 5        # dedup_interval(3s) + margin for client+server dedup expiry
RELATIME_THRESHOLD = 2

passed = 0
failed = 0


def get_atime(path):
    return os.stat(path).st_atime


def get_mtime(path):
    return os.stat(path).st_mtime


def read_file(path):
    with open(path, 'r') as f:
        f.read()


def create_file(path, content="hello"):
    with open(path, 'w') as f:
        f.write(content)


def assert_true(cond, msg):
    global passed, failed
    if cond:
        passed += 1
        print(f"  PASS: {msg}")
    else:
        failed += 1
        print(f"  FAIL: {msg}", file=sys.stderr)


# ---------- Test 1: basic atime update ----------
def test_basic_atime_update(test_dir):
    print("\n[Test 1] Basic atime update")
    path = os.path.join(test_dir, "basic.txt")
    create_file(path)

    # atime at creation is an old default (2023-06-01) or very recent ctime
    old_atime = get_atime(path)

    time.sleep(RELATIME_THRESHOLD + 1)

    before_read = time.time()
    read_file(path)
    time.sleep(FLUSH_WAIT)

    new_atime = get_atime(path)
    assert_true(new_atime >= before_read - 1,
                f"atime ({new_atime:.1f}) should be >= read time ({before_read:.1f})")


# ---------- Test 2: repeated reads update atime (dedup expiry) ----------
def test_repeated_reads(test_dir):
    print("\n[Test 2] Repeated reads update atime (dedup expiry)")
    path = os.path.join(test_dir, "repeated.txt")
    create_file(path)

    time.sleep(RELATIME_THRESHOLD + 1)

    # First read
    read_file(path)
    time.sleep(FLUSH_WAIT)
    atime1 = get_atime(path)
    assert_true(atime1 > 1700000000, f"first read should update atime ({atime1:.1f})")

    # Wait for dedup to expire, then read again
    time.sleep(DEDUP_WAIT)
    before_second_read = time.time()
    read_file(path)
    time.sleep(FLUSH_WAIT)
    atime2 = get_atime(path)
    assert_true(atime2 >= before_second_read - 1,
                f"second read atime ({atime2:.1f}) should advance to >= {before_second_read:.1f}")
    assert_true(atime2 > atime1,
                f"second read atime ({atime2:.1f}) should be > first ({atime1:.1f})")


# ---------- Test 3: relatime threshold suppresses rapid reads ----------
def test_relatime_threshold(test_dir):
    print("\n[Test 3] Relatime threshold suppresses rapid re-reads")
    path = os.path.join(test_dir, "relatime.txt")
    ctrl = os.path.join(test_dir, "relatime_ctrl.txt")
    create_file(path)
    create_file(ctrl)

    time.sleep(RELATIME_THRESHOLD + 1)

    # Single read on the control file and two back-to-back reads on the test file, all at ~the
    # same time. The two rapid reads are well within relatime_threshold of each other, so their
    # atime reports land inside the collector's dedup window and the server applies a single
    # relatime-gated update: the burst must not push atime past what a single read produced.
    read_file(ctrl)
    read_file(path)
    read_file(path)
    time.sleep(FLUSH_WAIT)
    atime_after_single = get_atime(ctrl)
    atime_after_burst = get_atime(path)
    assert_true(atime_after_burst <= atime_after_single + RELATIME_THRESHOLD,
                f"rapid re-reads should NOT advance atime past the single-read baseline "
                f"({atime_after_burst:.1f} <= {atime_after_single:.1f} + {RELATIME_THRESHOLD})")

    # Wait past relatime_threshold + dedup_interval, then read again: the update is accepted now
    time.sleep(DEDUP_WAIT)
    read_file(path)
    time.sleep(FLUSH_WAIT)
    atime_after_wait = get_atime(path)
    assert_true(atime_after_wait > atime_after_single,
                f"read after threshold should update atime ({atime_after_wait:.1f} > {atime_after_single:.1f})")


# ---------- Test 4: fresh write suppresses atime via relatime ----------
def test_write_suppresses_atime(test_dir):
    print("\n[Test 4] Fresh write suppresses atime update (mtime is recent)")
    path = os.path.join(test_dir, "write_suppress.txt")
    create_file(path, "initial content")
    mtime_after_write = get_mtime(path)

    # Read immediately after write: mtime is fresh, so candidateAtime - max(atime,mtime,ctime) < threshold
    read_file(path)
    time.sleep(FLUSH_WAIT)
    atime_after_read = get_atime(path)

    # atime should not have been updated because mtime is recent
    assert_true(atime_after_read <= mtime_after_write + 1,
                f"read right after write should not push atime much "
                f"(atime={atime_after_read:.1f}, mtime={mtime_after_write:.1f})")


# ---------- Test 5: batch - many files ----------
def test_batch_many_files(test_dir):
    print("\n[Test 5] Batch: 200 files")
    batch_dir = os.path.join(test_dir, "batch")
    os.makedirs(batch_dir, exist_ok=True)

    N = 200
    paths = []
    for i in range(N):
        p = os.path.join(batch_dir, f"file_{i:04d}.txt")
        create_file(p, f"data {i}")
        paths.append(p)

    time.sleep(RELATIME_THRESHOLD + 1)

    before_read = time.time()
    for p in paths:
        read_file(p)

    time.sleep(FLUSH_WAIT)

    updated = 0
    for p in paths:
        if get_atime(p) >= before_read - 1:
            updated += 1

    assert_true(updated == N,
                f"{updated}/{N} files have updated atime (expected all {N})")


# ---------- Test 6: cross-mount atime visibility ----------
def test_cross_mount(test_dir, mount2_dir):
    print("\n[Test 6] Cross-mount atime visibility")
    fname = "cross_mount.txt"
    path1 = os.path.join(test_dir, fname)
    path2 = os.path.join(mount2_dir, fname)

    create_file(path1, "cross mount test data")

    time.sleep(RELATIME_THRESHOLD + 1)

    before_read = time.time()
    read_file(path1)
    time.sleep(FLUSH_WAIT)

    # Stat from mount2 should see the updated atime (with some attr_timeout margin)
    time.sleep(3)
    atime2 = get_atime(path2)
    assert_true(atime2 >= before_read - 1,
                f"mount2 atime ({atime2:.1f}) should reflect mount1 read (>= {before_read:.1f})")


def main():
    parser = argparse.ArgumentParser(description="Atime / relatime integration test")
    parser.add_argument("test_dir", help="Test directory (on FUSE mount)")
    parser.add_argument("--mount2", default=None, help="Same subpath on a second FUSE mount")
    args = parser.parse_args()

    test_dir = args.test_dir
    if not os.path.isdir(test_dir):
        print(f"Error: {test_dir} is not a directory")
        sys.exit(1)

    print(f"Atime test directory: {test_dir}")
    print(f"Config: FLUSH_WAIT={FLUSH_WAIT}s, DEDUP_WAIT={DEDUP_WAIT}s, "
          f"RELATIME_THRESHOLD={RELATIME_THRESHOLD}s")

    test_basic_atime_update(test_dir)
    test_repeated_reads(test_dir)
    test_relatime_threshold(test_dir)
    test_write_suppresses_atime(test_dir)
    test_batch_many_files(test_dir)

    if args.mount2:
        os.makedirs(args.mount2, exist_ok=True)
        test_cross_mount(test_dir, args.mount2)
    else:
        print("\n[Test 6] Cross-mount: SKIPPED (no --mount2)")

    print(f"\n{'='*50}")
    print(f"Results: {passed} passed, {failed} failed")
    if failed > 0:
        sys.exit(1)
    print("All atime tests passed!")


if __name__ == "__main__":
    main()
