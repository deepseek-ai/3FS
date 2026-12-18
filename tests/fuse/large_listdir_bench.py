#!/usr/bin/env python3
"""Compare incremental vs eager directory listing on large directories.

Key probes:
  first_getdents_ms  - time of ONE getdents64 on a fresh handle. Eager must pull
                       the whole directory before replying; incremental returns
                       after a page, so this is where the two differ most.
  concurrent         - many threads listing many large dirs at once.
"""
import argparse, ctypes, errno, os, platform, sys, time, threading, shutil

try:
    libc = ctypes.CDLL(None, use_errno=True)
except OSError:
    libc = ctypes.CDLL("libc.so.6", use_errno=True)

# getdents64 is not exported by every libc, and the syscall number is per-arch:
# 217 is x86_64 only (aarch64 is 61), so never hardcode a single value.
SYS_GETDENTS64 = {
    "x86_64": 217,
    "i686": 220,
    "aarch64": 61,
    "riscv64": 61,
    "armv7l": 217,
    "ppc64le": 202,
    "s390x": 220,
}
GETDENTS_BUF = 32768          # one getdents64 call, ~1 block
DIRENT_BUF = 32768

def getdents64(fd, size=GETDENTS_BUF):
    buf = ctypes.create_string_buffer(size)
    direct = getattr(libc, "getdents64", None)
    if direct is not None:
        direct.argtypes = [ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t]
        direct.restype = ctypes.c_long
        n = direct(fd, buf, size)
    else:
        nr = SYS_GETDENTS64.get(platform.machine())
        if nr is None:
            raise OSError(errno.ENOSYS, f"getdents64 unavailable on {platform.machine()}")
        libc.syscall.argtypes = [ctypes.c_long, ctypes.c_int, ctypes.c_void_p, ctypes.c_size_t]
        libc.syscall.restype = ctypes.c_long
        n = libc.syscall(nr, fd, buf, size)
    if n < 0:
        e = ctypes.get_errno(); raise OSError(e, os.strerror(e))
    return n

def make_dir(path, count):
    os.makedirs(path, exist_ok=True)
    for i in range(count):
        open(os.path.join(path, f"f{i:08d}"), "wb").close()

def first_getdents_ms(path):
    """open + a single getdents64; returns ms and bytes read"""
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        t0 = time.perf_counter()
        n = getdents64(fd)
        return (time.perf_counter() - t0) * 1000.0, n
    finally:
        os.close(fd)

def full_list_ms(path):
    t0 = time.perf_counter()
    n = len(os.listdir(path))
    return (time.perf_counter() - t0) * 1000.0, n

def concurrent_probe(dirs, threads, mode):
    """mode=first: one getdents64 per dir; mode=full: listdir each dir.
    Each worker takes dirs round-robin so several are in flight at once."""
    results = [None] * len(dirs)
    errors = []
    barrier = threading.Barrier(threads)
    def worker(wid):
        try:
            barrier.wait(timeout=60)
        except Exception:
            return
        for i, d in enumerate(dirs):
            if i % threads != wid:
                continue
            try:
                if mode == "first":
                    ms, n = first_getdents_ms(d); results[i] = (ms, n)
                else:
                    ms, n = full_list_ms(d); results[i] = (ms, n)
            except Exception as ex:
                errors.append(f"{d}: {type(ex).__name__} {ex}")
    ts = [threading.Thread(target=worker, args=(w,)) for w in range(threads)]
    t0 = time.perf_counter()
    for t in ts: t.start()
    for t in ts: t.join()
    return (time.perf_counter() - t0) * 1000.0, results, errors


def concurrent_same_dir(path, handles, mode):
    """N independent opens of the SAME directory, listing concurrently.

    Distinct dir handles, so this is what exercises per-handle listing state
    under contention (the reproducible 'concurrent list on a big dir' case).
    """
    results = [None] * handles
    errors = []
    barrier = threading.Barrier(handles)
    def worker(wid):
        try:
            barrier.wait(timeout=120)
        except Exception:
            return
        try:
            if mode == "first":
                ms, n = first_getdents_ms(path); results[wid] = (ms, n)
            else:
                ms, n = full_list_ms(path); results[wid] = (ms, n)
        except Exception as ex:
            errors.append(f"h{wid}: {type(ex).__name__} {ex}")
    ts = [threading.Thread(target=worker, args=(w,)) for w in range(handles)]
    t0 = time.perf_counter()
    for t in ts: t.start()
    for t in ts: t.join()
    return (time.perf_counter() - t0) * 1000.0, results, errors

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("root")
    ap.add_argument("--count", type=int, default=200000, help="entries per large dir")
    ap.add_argument("--dirs", type=int, default=4, help="how many large dirs")
    ap.add_argument("--threads", type=int, default=8)
    ap.add_argument("--label", default="run")
    ap.add_argument("--keep", action="store_true")
    a = ap.parse_args()

    dirs = [os.path.join(a.root, f"big{i}") for i in range(a.dirs)]
    print(f"[{a.label}] preparing {a.dirs} dirs x {a.count} entries ...", flush=True)
    t0 = time.perf_counter()
    for d in dirs:
        if not os.path.isdir(d) or len(os.listdir(d)) != a.count:
            shutil.rmtree(d, ignore_errors=True)
            make_dir(d, a.count)
    print(f"[{a.label}] prepare took {time.perf_counter()-t0:.1f}s", flush=True)

    ms, n = full_list_ms(dirs[0])
    print(f"[{a.label}] single full listdir: {ms:.1f} ms, {n} entries", flush=True)
    failures = []
    if n != a.count:
        failures.append(f"full listdir returned {n} entries, expected {a.count}")

    for i in range(3):
        ms, n = first_getdents_ms(dirs[0])
        print(f"[{a.label}] first getdents64 #{i+1}: {ms:.1f} ms, {n} bytes", flush=True)
        if n <= 0:
            failures.append(f"first getdents64 #{i+1} returned {n} bytes")

    # --- same directory, N distinct dir handles (the contended case) ---
    for mode in ("first", "full"):
        for handles in (1, 4, a.threads):
            try:
                total, res, errs = concurrent_same_dir(dirs[0], handles, mode)
            except Exception as ex:
                print(f"[{a.label}] same-dir {mode} handles={handles}: EXCEPTION {ex}", flush=True)
                failures.append(f"same-dir {mode} handles={handles}: {ex}")
                continue
            ok = [r for r in res if r]
            worst = max((r[0] for r in ok), default=0)
            print(f"[{a.label}] same-dir {mode} handles={handles}: total={total:.0f} ms, "
                  f"per-op max={worst:.0f} ms, ops={len(ok)}/{handles}, errors={len(errs)}", flush=True)
            for e in errs[:3]:
                print(f"    ERR {e}", flush=True)
            if errs or len(ok) != handles:
                failures.append(f"same-dir {mode} handles={handles}: {len(errs)} errors, {len(ok)}/{handles} ops")
            elif mode == "full" and any(r[1] != a.count for r in ok):
                failures.append(f"same-dir full handles={handles}: entry counts {sorted({r[1] for r in ok})}, "
                                f"expected {a.count}")
            elif mode == "first" and any(r[1] <= 0 for r in ok):
                failures.append(f"same-dir first handles={handles}: an empty first getdents64 reply")

    for mode in ("first", "full"):
        for threads in (1, a.threads):
            try:
                total, res, errs = concurrent_probe(dirs, threads, mode)
            except Exception as ex:
                print(f"[{a.label}] concurrent {mode} t={threads}: EXCEPTION {ex}", flush=True)
                failures.append(f"concurrent {mode} t={threads}: {ex}")
                continue
            ok = [r for r in res if r]
            worst = max((r[0] for r in ok), default=0)
            print(f"[{a.label}] concurrent {mode} threads={threads}: total={total:.0f} ms, "
                  f"per-op max={worst:.0f} ms, ops={len(ok)}/{len(dirs)}, errors={len(errs)}", flush=True)
            for e in errs[:3]:
                print(f"    ERR {e}", flush=True)
            if errs or len(ok) != len(dirs):
                failures.append(f"concurrent {mode} t={threads}: {len(errs)} errors, {len(ok)}/{len(dirs)} ops")
            elif mode == "full" and any(r[1] != a.count for r in ok):
                failures.append(f"concurrent full t={threads}: entry counts {sorted({r[1] for r in ok})}, "
                                f"expected {a.count}")
            elif mode == "first" and any(r[1] <= 0 for r in ok):
                failures.append(f"concurrent first t={threads}: an empty first getdents64 reply")

    if not a.keep:
        for d in dirs:
            shutil.rmtree(d, ignore_errors=True)
        print(f"[{a.label}] cleaned up", flush=True)

    if failures:
        print(f"[{a.label}] FAILED: {len(failures)} check(s)", flush=True)
        for f in failures:
            print(f"  - {f}", flush=True)
        sys.exit(1)
    print(f"[{a.label}] all checks passed", flush=True)

if __name__ == "__main__":
    main()
