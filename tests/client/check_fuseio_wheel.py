"""Check a final fuseio wheel with host copies of bundled libraries blocked."""

import ctypes
import importlib
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


MODULES = ("hf3fs_py_fuse_io", "hf3fs_py_high_level")
# Mangled names that name Boost, glog or gflags (src/lib/api/hf3fs_api_shared.map), and flags defined with gflags
# (namespaces fLB, fLI, fLS, ...).
STATIC_SYMBOL = re.compile(r"_Z.*(5boost|6google|[0-9]+fL[A-Z0-9]+[0-9]+FLAGS_)")

# Runs in a fresh interpreter. A C++ library loaded earlier, like any other C++ extension, binds libstdc++ to the
# unwinder of libgcc_s. hf3fs_iovcreate2() then throws inside libhf3fs_api_shared.so for a directory that does not
# exist, unwinds through a cleanup, catches and returns an error: the library must use the same unwinder.
UNWIND_AFTER_LIBSTDCXX = """
import ctypes, sys
ctypes.CDLL("libstdc++.so.6")
sys.path.insert(0, sys.argv[1])
import hf3fs_py_fuse_io
create = ctypes.CDLL(sys.argv[1] + "/libhf3fs_api_shared.so").hf3fs_iovcreate2
create.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_size_t, ctypes.c_int, ctypes.c_char_p]
create.restype = ctypes.c_int
result = create(ctypes.create_string_buffer(1 << 16), b"/", 1 << 20, 0, -1, b"/nonexistent-hf3fs-wheel-check")
assert result < 0, result
print("returned", result)
"""


def exported_symbols(library):
    output = subprocess.run(
        ["nm", "-D", "--defined-only", str(library)], capture_output=True, text=True, check=True,
    ).stdout
    return [line.split()[-1] for line in output.splitlines() if line.strip()]


def check_installed(root):
    if str(root) != os.environ["HF3FS_WHEEL_ROOT"]:
        raise RuntimeError("wheel root does not match loader guard")
    try:
        ctypes.CDLL("libisal.so.2")
    except OSError:
        pass
    else:
        raise RuntimeError("loader guard did not block host ISA-L")
    sys.path.insert(0, str(root))
    for name in MODULES:
        module = importlib.import_module(name)
        if Path(module.__file__).resolve().parent != root:
            raise RuntimeError("imported an extension outside the wheel: " + name)
    import hf3fs_fuse.io as io
    assert io.extract_mount_point("/") is None
    assert io.ioring.size_for_entries(8) > 0

    try:
        ctypes.CDLL("libisal.so.2")
    except OSError:
        pass
    else:
        raise RuntimeError("shared ISA-L unexpectedly resolves after import")
    libraries = root / "hf3fs_py_fuse_io.libs"
    assert not list(root.rglob("libisal*")), "ISA-L must be linked statically"
    assert not [path for name in ("libglog*", "libgflags*", "libboost*") for path in root.rglob(name)], \
        "glog, gflags and Boost must be linked statically"
    assert not list(root.rglob("libunwind*")), "libunwind must not unwind the exceptions of the wheel"
    assert not any(re.search(r"-[0-9a-f]{8}\.", path.name) for path in libraries.iterdir()), \
        "fuseio libraries must retain their original names without auditwheel hashes"
    bundled = set(os.environ["HF3FS_WHEEL_LIBRARIES"].split(":"))
    loaded = {
        Path(line.split()[-1]).resolve()
        for line in Path("/proc/self/maps").read_text().splitlines()
        if line.split()[-1].startswith("/")
    }
    for path in loaded:
        if path.name in bundled and root not in path.parents:
            raise RuntimeError("loaded a bundled library from the host: " + str(path))
    assert not any(
        path.name.startswith(("libisal", "libglog", "libgflags", "libboost", "libunwind")) for path in loaded
    )
    bundled_loaded = sorted(path for path in loaded if path.parent == libraries)
    assert bundled_loaded, "no bundled library is loaded"
    assert root / "libhf3fs_api_shared.so" in loaded
    print("PASS: all fuseio bindings load bundled libraries with shared ISA-L blocked")

    library = bundled_loaded[0]
    hidden = library.with_name(library.name + ".disabled")
    library.rename(hidden)
    try:
        result = subprocess.run(
            [sys.executable, "-I", "-c",
             "import sys; sys.path.insert(0, sys.argv[1]); import hf3fs_py_fuse_io", str(root)],
            capture_output=True, text=True, timeout=30,
        )
        if result.returncode == 0 or library.name not in result.stderr:
            raise RuntimeError("missing " + library.name + " did not fail import: " + result.stderr)
    finally:
        hidden.rename(library)
    print("PASS: missing " + library.name + " cannot fall back to the host")

    result = subprocess.run(
        [sys.executable, "-I", "-c", UNWIND_AFTER_LIBSTDCXX, str(root)], capture_output=True, text=True, timeout=30,
    )
    if result.returncode != 0 or "returned" not in result.stdout:
        raise RuntimeError(
            "exception inside the library after loading libstdc++ first: exit %d\n%s"
            % (result.returncode, result.stderr[-2000:])
        )
    print("PASS: exceptions unwind inside the library after another C++ library is loaded")


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--installed":
        check_installed(Path(sys.argv[2]).resolve())
        return
    if len(sys.argv) != 2:
        raise SystemExit("Usage: check_fuseio_wheel.py FINAL_WHEEL")
    wheel = Path(sys.argv[1]).resolve()
    project = Path(__file__).resolve().parents[2]
    with tempfile.TemporaryDirectory(prefix="fuseio-wheel-") as temporary:
        base = Path(temporary)
        root = base / "site"
        subprocess.run(
            [sys.executable, "-m", "pip", "--disable-pip-version-check", "install",
             "--no-index", "--no-user", "--no-deps", "--target", str(root), str(wheel)], check=True,
        )
        # Boost, glog and gflags are linked statically; exporting them would share them with the process.
        leaked = [name for name in exported_symbols(root / "libhf3fs_api_shared.so") if STATIC_SYMBOL.match(name)]
        assert not leaked, "libhf3fs_api_shared.so exports Boost, glog or gflags: " + " ".join(leaked[:5])
        # Copies drop file capabilities, which otherwise make glibc ignore LD_AUDIT.
        subprocess.run([sys.executable, "-m", "venv", "--without-pip", "--copies", str(base / "venv")], check=True)
        guard = base / "loader-guard.so"
        subprocess.run(
            [os.environ.get("CC", "cc"), "-shared", "-fPIC", "-o", str(guard),
             str(project / "tests/client/wheel_loader_guard.c")], check=True,
        )
        env = dict(os.environ)
        for key in ("LD_LIBRARY_PATH", "LD_PRELOAD", "LD_AUDIT", "PYTHONPATH"):
            env.pop(key, None)
        env.update(
            LD_AUDIT=str(guard), HF3FS_WHEEL_ROOT=str(root),
            HF3FS_WHEEL_LIBRARIES=":".join(
                path.name for path in root.rglob("*.so*") if path.is_file()
            ),
        )
        subprocess.run(
            [str(base / "venv/bin/python"), "-I", str(Path(__file__).resolve()), "--installed", str(root)],
            env=env, cwd=base, check=True, timeout=120,
        )


if __name__ == "__main__":
    main()
