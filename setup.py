import os
import re
import shlex
import shutil
import subprocess
import sys
import sysconfig

from setuptools import Extension, setup
from setuptools.command.build_ext import build_ext

# HF3FS_WHEEL_STABLE_ABI holds the minimum CPython tag ("cp312") to build the
# extensions against the stable ABI, so one wheel covers that version and every
# later one. Empty builds a wheel for the running interpreter only.
STABLE_ABI = os.environ.get("HF3FS_WHEEL_STABLE_ABI", "").strip()
if STABLE_ABI:
    if not re.fullmatch(r"cp3(\d\d+)", STABLE_ABI):
        raise SystemExit("HF3FS_WHEEL_STABLE_ABI must look like cp312, got " + STABLE_ABI)
    STABLE_ABI_INFO = (3, int(STABLE_ABI[3:]))
    if STABLE_ABI_INFO < (3, 12):
        raise SystemExit("pybind11 supports the stable ABI from CPython 3.12 on")
    # Build with the targeted version: an older interpreter cannot provide its
    # limited API, and a newer one names the module for its own version.
    if sys.version_info[:2] != STABLE_ABI_INFO:
        raise SystemExit(
            "HF3FS_WHEEL_STABLE_ABI=%s needs CPython %d.%d, running %d.%d"
            % ((STABLE_ABI,) + STABLE_ABI_INFO + sys.version_info[:2]))

try:
    rev = subprocess.check_output(
        ['git', 'rev-parse', '--short', 'HEAD'], stderr=subprocess.DEVNULL
    ).decode('ascii').rstrip()
    version = "1.2.10+" + rev
except (OSError, subprocess.CalledProcessError):
    version = "1.2.10"
print('package version', version)
        

# A CMakeExtension needs a sourcedir instead of a file list.
# The name must be the _single_ output extension from the CMake build.
# If you need multiple extensions, see scikit-build.
class CMakeExtension(Extension):
    def __init__(self, name, sourcedir="", py_limited_api=False):
        Extension.__init__(self, name, sources=[], py_limited_api=py_limited_api)
        self.sourcedir = os.path.abspath(sourcedir)


def stable_abi_cmake_args():
    # FindPython is required for the stable ABI and skips free-threaded builds by
    # default, so name the interpreter explicitly rather than let it search.
    return [
        "-DHF3FS_PYBIND11_STABLE_ABI=ON",
        f"-DPython_EXECUTABLE={sys.executable}",
        f"-DPYBIND11_STABLE_ABI_VERSION={STABLE_ABI_INFO[0]}.{STABLE_ABI_INFO[1]}",
    ]


class CMakeBuild(build_ext):
    def build_extension(self, ext):
        extdir = os.path.abspath(os.path.dirname(self.get_ext_fullpath(ext.name)))

        # required for auto-detection & inclusion of auxiliary "native" libs
        if not extdir.endswith(os.path.sep):
            extdir += os.path.sep

        # Reuse CMAKE_BUILD_DIR when available. Rebuild the two Python targets
        # and copy their outputs and shared API library into the wheel staging
        # directory without redirecting the caller's CMake build.
        prebuilt_dir = os.environ.get("CMAKE_BUILD_DIR", "")
        cache_path = os.path.join(prebuilt_dir, "CMakeCache.txt")
        reuse_build = bool(prebuilt_dir) and os.path.isfile(cache_path)

        debug = int(os.environ.get("DEBUG", 0)) if self.debug is None else self.debug
        cfg = "Debug" if debug else "RelWithDebInfo"

        build_args = []
        # Set CMAKE_BUILD_PARALLEL_LEVEL to control the parallel build level
        # across all generators.
        if "CMAKE_BUILD_PARALLEL_LEVEL" not in os.environ:
            # self.parallel is a Python 3 only way to set parallel jobs by hand
            # using -j in the build_ext call, not supported by pip or PyPA-build.
            if hasattr(self, "parallel") and self.parallel:
                # CMake 3.12+ only.
                build_args += [f"-j{self.parallel}"]

        if reuse_build:
            abi_args = stable_abi_cmake_args() if STABLE_ABI else [
                "-DHF3FS_PYBIND11_STABLE_ABI=OFF",
                f"-DPYTHON_EXECUTABLE={sys.executable}",
            ]
            subprocess.check_call(["cmake", *abi_args, prebuilt_dir])
            subprocess.check_call(
                ["cmake", "--build", prebuilt_dir,
                 "--target", "hf3fs_py_fuse_io", "hf3fs_py_high_level"]
                + build_args)

            output_dir = ""
            with open(cache_path, encoding="utf-8") as cache:
                for line in cache:
                    if line.startswith("CMAKE_LIBRARY_OUTPUT_DIRECTORY:"):
                        output_dir = line.partition("=")[2].rstrip("\n")
                        break

            api_dir = output_dir or os.path.join(prebuilt_dir, "src", "lib", "api")
            py_dir = output_dir or os.path.join(prebuilt_dir, "src", "lib", "py")
            suffix = ".abi3.so" if STABLE_ABI else (sysconfig.get_config_var("EXT_SUFFIX") or ".so")
            os.makedirs(extdir, exist_ok=True)
            for source in (
                os.path.join(api_dir, "libhf3fs_api_shared.so"),
                os.path.join(py_dir, "hf3fs_py_fuse_io" + suffix),
                os.path.join(py_dir, "hf3fs_py_high_level" + suffix),
            ):
                if not os.path.isfile(source):
                    raise RuntimeError(f"Expected CMake build output is missing: {source}")
                if not os.path.samefile(os.path.dirname(source), extdir):
                    shutil.copy2(source, extdir)
        else:
            # Full build from scratch (standalone wheel build without prior cmake)
            c_compiler = os.environ.get("CC") or shutil.which("clang-18") or shutil.which("clang") or "clang"
            cxx_compiler = os.environ.get("CXX") or shutil.which("clang++-18") or shutil.which("clang++") or "clang++"
            cmake_args = [
                f"-DCMAKE_LIBRARY_OUTPUT_DIRECTORY={extdir}",
                f"-DPYTHON_EXECUTABLE={sys.executable}",
                f"-DCMAKE_BUILD_TYPE={cfg}",
                f"-DCMAKE_CXX_COMPILER={cxx_compiler}",
                f"-DCMAKE_C_COMPILER={c_compiler}",
                "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
                "-DBUILD_TESTING=OFF",
                "-DHF3FS_ALLOCATOR_MODE=DEFAULT",
                "-DCMAKE_POLICY_VERSION_MINIMUM=3.5",
            ]
            if STABLE_ABI:
                cmake_args += stable_abi_cmake_args()
            if "CMAKE_ARGS" in os.environ:
                cmake_args += shlex.split(os.environ["CMAKE_ARGS"])

            build_temp = self.build_temp
            if not os.path.exists(build_temp):
                os.makedirs(build_temp)

            subprocess.check_call(["cmake", "-S", ext.sourcedir] + cmake_args, cwd=build_temp)
            subprocess.check_call(
                ["cmake", "--build", ".", "--target", "hf3fs_py_fuse_io", "hf3fs_py_high_level"]
                + build_args, cwd=build_temp)


# The information here can also be placed in setup.cfg - better separation of
# logic and declaration, and simpler if you include description/version in a file.
setup(
    name="hf3fs_py_fuse_io",
    license="MIT",
    version=version,
    description="Python binding for hf3fs client library",
    long_description="",
    packages=['hf3fs_fuse'],
    ext_modules=[CMakeExtension("hf3fs_py_fuse_io", py_limited_api=bool(STABLE_ABI))],
    cmdclass={"build_ext": CMakeBuild},
    zip_safe=False,
    extras_require={"test": ["pytest>=6.0"]},
    python_requires=(f">={STABLE_ABI_INFO[0]}.{STABLE_ABI_INFO[1]}" if STABLE_ABI else ">=3.6"),
    # Tags the wheel cp3NN-abi3 instead of cp3NN-cp3NN.
    options=({"bdist_wheel": {"py_limited_api": STABLE_ABI}} if STABLE_ABI else {}),
)
