#!/usr/bin/env python3
"""Read hf3fs FUSE build metadata from an ELF file without executing it."""

import argparse
import json
import struct
import sys

SECTION_NAME = ".hf3fs.build"
SECTION_MAGIC = "HF3FS_FUSE_BUILD_V1"


def _section_header(f, offset, elf_class, endian):
    f.seek(offset)
    if elf_class == 2:
        raw = f.read(struct.calcsize(endian + "IIQQQQIIQQ"))
        if len(raw) != 64:
            raise ValueError("truncated ELF64 section header")
        return dict(zip(
            ("name", "type", "flags", "addr", "offset", "size", "link", "info", "addralign", "entsize"),
            struct.unpack(endian + "IIQQQQIIQQ", raw),
        ))
    raw = f.read(struct.calcsize(endian + "IIIIIIIIII"))
    if len(raw) != 40:
        raise ValueError("truncated ELF32 section header")
    return dict(zip(
        ("name", "type", "flags", "addr", "offset", "size", "link", "info", "addralign", "entsize"),
        struct.unpack(endian + "IIIIIIIIII", raw),
    ))


def read_build_metadata(path):
    with open(path, "rb") as f:
        ident = f.read(16)
        if len(ident) != 16 or ident[:4] != b"\x7fELF":
            raise ValueError(f"{path}: not an ELF file")
        elf_class = ident[4]
        data_encoding = ident[5]
        if elf_class not in (1, 2):
            raise ValueError(f"{path}: unsupported ELF class {elf_class}")
        if data_encoding not in (1, 2):
            raise ValueError(f"{path}: unsupported ELF byte order {data_encoding}")
        endian = "<" if data_encoding == 1 else ">"

        if elf_class == 2:
            header = f.read(struct.calcsize(endian + "HHIQQQIHHHHHH"))
            if len(header) != 48:
                raise ValueError(f"{path}: truncated ELF64 header")
            (_, _, _, _, _, shoff, _, _, _, _, shentsize, shnum,
             shstrndx) = struct.unpack(endian + "HHIQQQIHHHHHH", header)
        else:
            header = f.read(struct.calcsize(endian + "HHIIIIIHHHHHH"))
            if len(header) != 36:
                raise ValueError(f"{path}: truncated ELF32 header")
            (_, _, _, _, _, shoff, _, _, _, _, shentsize, shnum,
             shstrndx) = struct.unpack(endian + "HHIIIIIHHHHHH", header)

        if not shoff or not shentsize:
            raise ValueError(f"{path}: ELF has no section table")
        minimum_entsize = 64 if elf_class == 2 else 40
        if shentsize < minimum_entsize:
            raise ValueError(f"{path}: invalid section header size {shentsize}")

        first = _section_header(f, shoff, elf_class, endian)
        if shnum == 0:
            shnum = first["size"]
        if shstrndx == 0xFFFF:
            shstrndx = first["link"]
        if shstrndx >= shnum:
            raise ValueError(f"{path}: invalid section-name table index {shstrndx}")

        headers = [_section_header(f, shoff + i * shentsize, elf_class, endian) for i in range(shnum)]
        strings_header = headers[shstrndx]
        f.seek(strings_header["offset"])
        strings = f.read(strings_header["size"])
        if len(strings) != strings_header["size"]:
            raise ValueError(f"{path}: truncated section-name table")

        matches = []
        for header in headers:
            name_offset = header["name"]
            if name_offset >= len(strings):
                raise ValueError(f"{path}: invalid section name offset {name_offset}")
            end = strings.find(b"\0", name_offset)
            if end < 0:
                raise ValueError(f"{path}: unterminated section name")
            if strings[name_offset:end].decode("ascii") == SECTION_NAME:
                f.seek(header["offset"])
                payload = f.read(header["size"])
                if len(payload) != header["size"]:
                    raise ValueError(f"{path}: truncated {SECTION_NAME} section")
                matches.append(payload)

        if len(matches) != 1:
            raise ValueError(f"{path}: expected one {SECTION_NAME} section, found {len(matches)}")

    text = matches[0].rstrip(b"\0").decode("utf-8")
    lines = text.splitlines()
    if not lines or lines[0] != SECTION_MAGIC:
        raise ValueError(f"{path}: invalid build metadata magic")

    fields = {}
    for line in lines[1:]:
        if not line:
            continue
        key, separator, value = line.partition("=")
        if not separator or not key or not value:
            raise ValueError(f"{path}: malformed build metadata line {line!r}")
        fields[key] = value

    if fields.get("kind") != "fuse":
        raise ValueError(f"{path}: metadata kind is not fuse")
    if fields.get("mode") not in ("readonly", "readwrite"):
        raise ValueError(f"{path}: invalid FUSE build mode {fields.get('mode')!r}")
    return fields


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary")
    parser.add_argument("--expect", choices=("readonly", "readwrite"))
    parser.add_argument("--json", action="store_true", help="emit machine-readable output")
    args = parser.parse_args()

    try:
        metadata = read_build_metadata(args.binary)
    except (OSError, UnicodeError, ValueError) as error:
        print(f"fuse-build-info: {error}", file=sys.stderr)
        return 2

    if args.expect and metadata["mode"] != args.expect:
        print(
            f"fuse-build-info: {args.binary}: expected mode {args.expect}, found {metadata['mode']}",
            file=sys.stderr,
        )
        return 1

    if args.json:
        print(json.dumps({"path": args.binary, **metadata}, sort_keys=True))
    else:
        print(f"{args.binary}: kind={metadata['kind']} mode={metadata['mode']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
