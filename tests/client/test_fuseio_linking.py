"""Check fuseio's CMake link rules with real ELF libraries and a static ISA-L backend."""

import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest


class FuseIoLinkingTest(unittest.TestCase):
    def test_unused_dependencies_and_static_backend(self):
        project = Path(__file__).resolve().parents[2]
        with tempfile.TemporaryDirectory(prefix="fuseio-linking-") as temporary:
            root = Path(temporary)
            for directory in ("src/lib/api", "src/lib/py", "src/erasure_coding", "cmake"):
                (root / directory).mkdir(parents=True)
            for filename in (
                "cmake/Target.cmake", "cmake/ClientSdk.cmake", "src/lib/api/CMakeLists.txt",
                "src/lib/api/hf3fs_api_shared.map", "src/lib/py/CMakeLists.txt",
                "src/erasure_coding/CMakeLists.txt",
            ):
                shutil.copyfile(project / filename, root / filename)
            (root / "CMakeLists.txt").write_text('''
cmake_minimum_required(VERSION 3.16)
project(FuseIoLinkingTest LANGUAGES CXX)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_BUILD_TYPE_UC DEBUG)
include(cmake/Target.cmake)
include(cmake/ClientSdk.cmake)
# Make the test independent of the compiler driver's default as-needed policy.
add_link_options("LINKER:--no-as-needed")
add_library(unused SHARED unused.cc)
add_library(isal STATIC isal.cc)
target_link_options(isal INTERFACE "LINKER:--exclude-libs=libisal.a")
foreach(name common liberasurecode client-lib-common storage-client numa rt)
    add_library(${name} INTERFACE)
endforeach()
add_library(hf3fs::numa ALIAS numa)
target_link_libraries(common INTERFACE unused)
add_subdirectory(src/erasure_coding)
target_link_libraries(storage-client INTERFACE erasure-coding)
add_subdirectory(src/lib/api)
target_link_libraries(hf3fs_api_shared PRIVATE ${CMAKE_DL_LIBS})
macro(pybind11_add_module name)
    add_library(${name} MODULE ${ARGN})
endmacro()
add_subdirectory(src/lib/py)
''')
            (root / "unused.cc").write_text('extern "C" int unused() { return 0; }\n')
            (root / "isal.cc").write_text('extern "C" int fuseio_backend_probe() { return 42; }\n')
            (root / "src/erasure_coding/empty.cc").write_text("// Link-interface fixture.\n")
            (root / "src/lib/api/api.cc").write_text('''
extern "C" int fuseio_backend_probe();
extern "C" int api_probe() {
    return fuseio_backend_probe();
}
''')
            for filename in ("fuse_io_binding.cc", "high_level_binding.cc"):
                (root / "src/lib/py" / filename).write_text(
                    'extern "C" int api_probe();\nextern "C" int check() { return api_probe(); }\n'
                )
            build = root / "build"
            subprocess.run(["cmake", "-S", str(root), "-B", str(build)], check=True)
            subprocess.run(["cmake", "--build", str(build), "-j", "48"], check=True)
            libraries = [build / "src/lib/api/libhf3fs_api_shared.so"]
            libraries.extend(build / "src/lib/py" / ("lib" + name + ".so") for name in (
                "hf3fs_py_fuse_io", "hf3fs_py_high_level",
            ))
            for library in libraries:
                tags = subprocess.check_output(["readelf", "-d", str(library)], text=True)
                needed = re.findall(r"\(NEEDED\).*?\[(.*?)\]", tags)
                self.assertNotIn("libunused.so", needed, str(library))
                self.assertFalse(any(name.startswith("libisal") for name in needed), str(library))
                symbols = subprocess.check_output(["nm", "-D", "--defined-only", str(library)], text=True)
                self.assertNotIn("fuseio_backend_probe", symbols)
            (build / "libunused.so").unlink()
            env = dict(os.environ)
            for key in ("LD_LIBRARY_PATH", "LD_PRELOAD", "LD_AUDIT", "PYTHONPATH"):
                env.pop(key, None)
            for library in libraries:
                function = "api_probe" if library == libraries[0] else "check"
                subprocess.run(
                    [sys.executable, "-I", "-c",
                     "import ctypes,sys; "
                     "assert getattr(ctypes.CDLL(sys.argv[1]), sys.argv[2])() == 42",
                     str(library), function],
                    env=env, check=True, timeout=30,
                )


if __name__ == "__main__":
    unittest.main()
