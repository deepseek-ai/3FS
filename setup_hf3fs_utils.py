from setuptools import setup, find_packages

setup(
    name="hf3fs_utils",
    license="MIT",
    version="1.0.11",
    description="Command-line tools for 3FS",
    packages=['hf3fs_utils'],
    install_requires=[
        "click"
    ],
    python_requires=">=3.6",
    scripts=["hf3fs_utils/hf3fs_cli"],
    # Keep setuptools' purelib staging out of CMake's build/lib directory.
    options={"build": {"build_base": "build/hf3fs_utils"}},
)
