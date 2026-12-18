"""Real FUSE regression: run after assigning Q=2, G=2, C=64KiB, W=3 to the directory."""
import argparse
import concurrent.futures
import os
import time
from pathlib import Path

CHUNK = 64 * 1024


def run(first, second):
    name = "progressive.bin"
    a, b = Path(first) / name, Path(second) / name
    # Boundaries at 2, 4 and 6 chunks, then full-width rotation.
    expected = bytearray(b"".join(bytes([i + 1]) * CHUNK for i in range(12)))
    with open(a, "wb", buffering=0) as stream:
        for chunk in range(12):
            stream.write(expected[chunk * CHUNK:(chunk + 1) * CHUNK])
            os.fsync(stream.fileno())
    assert b.read_bytes() == expected

    # The second mount disables dynStripe. Opening for write must preserve the mapping.
    with open(b, "r+b", buffering=0) as stream:
        for boundary in (2, 4, 6):
            offset = boundary * CHUNK - 127
            data = bytes([100 + boundary]) * 4096
            stream.seek(offset)
            stream.write(data)
            expected[offset:offset + len(data)] = data
        os.fsync(stream.fileno())
    assert a.read_bytes() == expected

    # Concurrent clients write disjoint chunks in early and full-width stages.
    def write(path, chunk):
        data = bytes([150 + chunk]) * CHUNK
        with open(path, "r+b", buffering=0) as stream:
            stream.seek(chunk * CHUNK)
            stream.write(data)
            os.fsync(stream.fileno())
        return chunk, data

    with concurrent.futures.ThreadPoolExecutor(max_workers=2) as pool:
        futures = [pool.submit(write, path, chunk) for path, chunk in ((a, 0), (b, 10))]
        for future in futures:
            chunk, data = future.result()
            expected[chunk * CHUNK:(chunk + 1) * CHUNK] = data
    assert a.read_bytes() == expected
    assert b.read_bytes() == expected

    # Jump from an empty file directly to a full-width stage. Read only the
    # bytes actually written: raw hole reads are an independent FUSE policy.
    sparse_a, sparse_b = Path(first) / "sparse.bin", Path(second) / "sparse.bin"
    sparse_offset = 31 * CHUNK + 17
    tail = b"sparse-tail"
    with open(sparse_a, "wb", buffering=0) as stream:
        stream.seek(sparse_offset)
        stream.write(tail)
        os.fsync(stream.fileno())
    with open(sparse_b, "rb", buffering=0) as stream:
        assert os.fstat(stream.fileno()).st_size == sparse_offset + len(tail)
        stream.seek(sparse_offset)
        assert stream.read(len(tail)) == tail
        assert stream.read(1) == b""
    sparse_b.unlink()

    # Shrink a dense file across stage boundaries, then rewrite the entire
    # extension explicitly so the regression does not depend on hole zero-fill.
    shrink = 3 * CHUNK + 23
    with open(b, "r+b", buffering=0) as stream:
        stream.truncate(shrink)
        os.fsync(stream.fileno())
    expected = expected[:shrink]
    assert a.read_bytes() == expected
    grow = 9 * CHUNK + 7
    with open(a, "r+b", buffering=0) as stream:
        stream.truncate(grow)
        stream.seek(shrink)
        stream.write(b"z" * (grow - shrink))
        os.fsync(stream.fileno())
    expected.extend(b"z" * (grow - shrink))
    assert b.read_bytes() == expected
    b.unlink()
    # The other mount may retain the old positive dentry (2s in the CI config),
    # so the kernel can issue OPEN for the removed inode instead of CREATE.
    # Retry only that ENOENT until the entry expires; never retry data I/O.
    deadline = time.monotonic() + 5
    while True:
        try:
            recreated = open(a, "wb", buffering=0)
            break
        except FileNotFoundError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.05)
    with recreated as stream:
        stream.write(b"recreated")
        os.fsync(stream.fileno())
    assert b.read_bytes() == b"recreated"
    print("progressive layout: dual-mount reads/writes, boundaries, sparse IO, truncate and recreate passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("mount1_dir")
    parser.add_argument("mount2_dir")
    args = parser.parse_args()
    run(args.mount1_dir, args.mount2_dir)
