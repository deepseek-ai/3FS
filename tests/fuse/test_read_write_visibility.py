"""Check read-after-write visibility across processes on a FUSE mount.

Run with read caching disabled, with daemon write buffering both off and on.
O_DIRECT initialization leaves each file's first buffered write to the test.
Alternate ordinary writes and ordinary writes overwritten through O_DIRECT.
Test files are retained under the caller-supplied new directory.
"""

import argparse
import json
import mmap
import multiprocessing as mp
import os
from pathlib import Path
import time
import traceback


def receive(connection):
    if not connection.poll(20):
        raise TimeoutError("peer did not respond")
    message = connection.recv()
    if isinstance(message, dict) and "error" in message:
        raise RuntimeError(message["error"])
    return message


def reader(connection):
    fd = None
    try:
        while True:
            command = receive(connection)
            if command[0] == "stop":
                break
            if command[0] == "open":
                fd = os.open(command[1], os.O_RDONLY)
                assert os.pread(fd, 4096, 0) == bytes(4096)
                connection.send("ready")
            elif command[0] == "check":
                expected = bytes([command[1]]) * 4096
                actual = os.pread(fd, 4096, command[2])
                assert actual == expected, ("visibility mismatch", command, actual[:16].hex())
                connection.send("ok")
            elif command[0] == "close":
                os.close(fd)
                fd = None
                connection.send("closed")
    except BaseException:
        connection.send({"error": traceback.format_exc()})
    finally:
        if fd is not None:
            os.close(fd)
        connection.close()


def worker(index, root, files, results):
    parent, child = mp.Pipe()
    process = mp.Process(target=reader, args=(child,))
    process.start()
    child.close()
    records = []
    buffer = mmap.mmap(-1, 65536)
    try:
        for number in range(files):
            path = root / f"{index:02d}-{number:03d}.bin"
            fd = os.open(path, os.O_RDWR | os.O_CREAT | os.O_EXCL | os.O_DIRECT, 0o600)
            try:
                buffer[:] = bytes(65536)
                assert os.pwrite(fd, buffer, 0) == 65536
                os.fsync(fd)
            finally:
                os.close(fd)

            writer = os.open(path, os.O_RDWR)
            direct_writer = None
            try:
                direct_writer = os.open(path, os.O_RDWR | os.O_DIRECT)
                parent.send(("open", str(path)))
                assert receive(parent) == "ready"
                for iteration in range(1, 9):
                    value = (number * 8 + iteration) % 250 + 1
                    offset = ((iteration - 1) % 4) * 4096
                    assert os.pwrite(writer, bytes([value]) * 4096, offset) == 4096
                    if iteration % 2 == 0:
                        value = value % 250 + 1
                        buffer[:4096] = bytes([value]) * 4096
                        assert os.pwrite(direct_writer, memoryview(buffer)[:4096], offset) == 4096
                    # The reader was already open; no fsync intervenes before the check.
                    parent.send(("check", value, offset))
                    assert receive(parent) == "ok"
                os.fsync(writer)
                parent.send(("close",))
                assert receive(parent) == "closed"
                records.append({"path": str(path), "inode": path.stat().st_ino,
                                "reads_after_write": 8})
            finally:
                if direct_writer is not None:
                    os.close(direct_writer)
                os.close(writer)
        parent.send(("stop",))
        process.join(20)
        assert process.exitcode == 0
        results.put({"worker": index, "passed": True, "records": records})
    except BaseException:
        results.put({"worker": index, "passed": False, "error": traceback.format_exc(),
                     "records": records})
    finally:
        parent.close()
        buffer.close()
        if process.is_alive():
            process.terminate()
            process.join(10)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, help="New directory on the FUSE mount")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--workers", type=int, default=8)
    parser.add_argument("--files-per-worker", type=int, default=64)
    args = parser.parse_args()
    if not 1 <= args.workers <= 32 or not 1 <= args.files_per_worker <= 1024:
        parser.error("invalid test size")
    root = args.directory.resolve()
    root.mkdir(exist_ok=False)
    start = time.time_ns()
    results = mp.Queue()
    workers = [mp.Process(target=worker, args=(index, root, args.files_per_worker, results))
               for index in range(args.workers)]
    for process in workers:
        process.start()
    try:
        outcomes = [results.get(timeout=240) for _ in workers]
        for process in workers:
            process.join(20)
        report = {
            "directory": str(root), "start_ns": start, "end_ns": time.time_ns(),
            "workers": outcomes,
            "passed": all(result["passed"] for result in outcomes)
                      and all(process.exitcode == 0 for process in workers),
            "files_checked": sum(len(result["records"]) for result in outcomes),
            "read_after_write_checks": sum(sum(record["reads_after_write"]
                                                for record in result["records"])
                                            for result in outcomes),
        }
        args.output.write_text(json.dumps(report, indent=2))
        print(json.dumps({key: value for key, value in report.items() if key != "workers"}),
              flush=True)
        assert report["passed"], [result for result in outcomes if not result["passed"]]
    finally:
        for process in workers:
            if process.is_alive():
                process.terminate()
                process.join(10)


if __name__ == "__main__":
    main()
