"""Bundle 3FS wheel dependencies and verify that ISA-L is linked statically."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

from auditwheel.wheeltools import InWheelCtx
from auditwheel.lddtree import lddtree
from auditwheel.policy import WheelPolicies
from elftools.elf.elffile import ELFFile


EXTENSIONS = {
    "hf3fs_py_fuse_io": ("hf3fs_py_fuse_io", "hf3fs_py_high_level"),
}
HOST_LIBRARIES = ("libibverbs.so.1", "librdmacm.so.1", "libnl-3.so.200", "libnl-route-3.so.200")


def dynamic_tags(path):
    with path.open("rb") as stream:
        if stream.read(4) != b"\x7fELF":
            return {}
        stream.seek(0)
        dynamic = ELFFile(stream).get_section_by_name(".dynamic")
        result = {}
        if dynamic is not None:
            for tag in dynamic.iter_tags():
                kind = tag.entry.d_tag
                if kind in ("DT_NEEDED", "DT_SONAME", "DT_RPATH", "DT_RUNPATH"):
                    result.setdefault(kind, []).append(getattr(tag, kind[3:].lower()))
        return result


def add_internal_rpaths(root, preserve_external=True):
    """Resolve libraries already in the wheel before consulting the build host."""
    elfs = {path: dynamic_tags(path) for path in root.rglob("*") if path.is_file()}
    libraries = {}
    for path, tags in elfs.items():
        if not tags:
            continue
        for name in [path.name] + tags.get("DT_SONAME", []):
            if name in libraries and libraries[name] != path:
                raise RuntimeError("Ambiguous bundled library: " + name)
            libraries[name] = path
    for path, tags in elfs.items():
        search = []
        for name in tags.get("DT_NEEDED", []):
            if name in libraries:
                relative = os.path.relpath(libraries[name].parent, path.parent)
                search.append("$ORIGIN" if relative == "." else "$ORIGIN/" + relative)
        if search:
            if preserve_external:
                for value in tags.get("DT_RPATH", []) + tags.get("DT_RUNPATH", []):
                    search.extend(value.split(":"))
            rpath = ":".join(dict.fromkeys(search))
            subprocess.run(["patchelf", "--force-rpath", "--set-rpath", rpath, str(path)], check=True)
        elif not preserve_external and (tags.get("DT_RPATH") or tags.get("DT_RUNPATH")):
            subprocess.run(["patchelf", "--remove-rpath", str(path)], check=True)


def bundle_original_libraries(root, platform):
    """Pre-bundle the policy's dependency closure under its original SONAMEs."""
    policies = WheelPolicies()
    policy = policies.get_policy_by_name(platform)
    if policy is None or not platform.startswith("manylinux_"):
        raise RuntimeError("Unsupported fuseio wheel platform: " + platform)
    sources = {}
    for path in sorted(root.rglob("*")):
        if not path.is_file() or not dynamic_tags(path):
            continue
        tree = lddtree(str(path), exclude=frozenset(HOST_LIBRARIES))
        references = policies.lddtree_external_references(tree, str(root))[policy["name"]]
        for soname, source in references["libs"].items():
            if source is None:
                raise RuntimeError("Cannot locate required library: " + soname)
            if Path(soname).name != soname:
                raise RuntimeError("Expected a library basename: " + soname)
            source = Path(source).resolve()
            if soname in sources and sources[soname] != source:
                raise RuntimeError("Conflicting sources for SONAME: " + soname)
            if dynamic_tags(source).get("DT_SONAME") != [soname]:
                raise RuntimeError("Source library SONAME does not match dependency: " + soname)
            sources[soname] = source
    destination = root / "hf3fs_py_fuse_io.libs"
    destination.mkdir(exist_ok=True)
    for soname, source in sorted(sources.items()):
        target = destination / soname
        if target.exists():
            raise RuntimeError("Bundled library already exists: " + soname)
        shutil.copyfile(source, target)
    add_internal_rpaths(root, preserve_external=False)
    return {path.name for path in destination.iterdir()}


def validate_static_isal(root, distribution):
    for name in EXTENSIONS[distribution]:
        matches = list(root.glob(name + ".*.so")) + list(root.glob(name + ".so"))
        if len(matches) != 1:
            raise RuntimeError("Expected exactly one extension: " + name)
    for path in sorted(root.rglob("*")):
        if not path.is_file():
            continue
        if path.name.startswith("libisal"):
            raise RuntimeError("Unexpected shared ISA-L library: " + str(path))
        needed = dynamic_tags(path).get("DT_NEEDED", [])
        if any(Path(name).name.startswith("libisal") for name in needed):
            raise RuntimeError("Unexpected shared ISA-L dependency in " + str(path))


def finalize_wheel(repaired, destination, expected_libraries=None):
    distribution = repaired.name.split("-")[0]
    if distribution not in EXTENSIONS:
        raise RuntimeError("Unsupported wheel distribution: " + distribution)
    destination = destination.resolve()
    destination.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".3fs-wheel-", dir=destination) as temporary:
        output = Path(temporary) / repaired.name
        with InWheelCtx(str(repaired.resolve())) as context:
            # auditwheel 6 drops $ORIGIN when it refers to the wheel root itself.
            add_internal_rpaths(Path(context.path))
            validate_static_isal(Path(context.path), distribution)
            if expected_libraries is not None:
                libraries = list((Path(context.path) / (distribution + ".libs")).glob("*"))
                actual = {path.name for path in libraries}
                if actual != expected_libraries:
                    raise RuntimeError("auditwheel changed the original library names")
                if any(dynamic_tags(path).get("DT_SONAME") != [path.name] for path in libraries):
                    raise RuntimeError("Bundled library SONAME does not match its original name")
            # Set only after validation: a failed transformation must not publish a wheel.
            context.out_wheel = str(output)
        final = destination / output.name
        os.replace(output, final)
    return final


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("wheel", type=Path)
    parser.add_argument("--wheel-dir", required=True, type=Path)
    parser.add_argument("--plat", default="manylinux_2_31_x86_64")
    args = parser.parse_args()
    if args.wheel.name.split("-")[0] not in EXTENSIONS:
        parser.error("Unsupported wheel distribution")
    fuseio = args.wheel.name.startswith("hf3fs_py_fuse_io-")
    expected_libraries = None
    with tempfile.TemporaryDirectory(prefix="3fs-auditwheel-") as temporary:
        prepared = Path(temporary) / "input" / args.wheel.name
        prepared.parent.mkdir()
        with InWheelCtx(str(args.wheel.resolve())) as context:
            add_internal_rpaths(Path(context.path))
            if fuseio:
                expected_libraries = bundle_original_libraries(Path(context.path), args.plat)
            context.out_wheel = str(prepared)
        command = [sys.executable, "-m", "auditwheel", "repair", "--plat", args.plat]
        for library in HOST_LIBRARIES:
            command.extend(("--exclude", library))
        command.extend(("--wheel-dir", temporary, str(prepared)))
        subprocess.run(command, check=True)
        repaired = list(Path(temporary).glob("*.whl"))
        if len(repaired) != 1:
            raise RuntimeError("Expected exactly one repaired wheel")
        print("Final wheel:", finalize_wheel(repaired[0], args.wheel_dir, expected_libraries))


if __name__ == "__main__":
    main()
