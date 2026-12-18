#!/usr/bin/env python3
"""Meta JSON APIs: server-registered operations (capabilities, chown).

Use the command file for large unbound requests (up to 16 MiB), or --ioctl for
inline requests on an opened file/directory (required for chown) or on
3fs-virt/meta-json directly.
"""

import argparse
import fcntl
import os
import sys

MAX_REQUEST = 16 * 1024 * 1024
MAX_RESPONSE = 16 * 1024 * 1024
IO_CHUNK = 1024 * 1024
MAX_IOCTL_CAPACITY = (1 << 14) - 1
IOCTL_COMMAND = (3 << 30) | (ord("h") << 8) | 18


def meta_json_ioctl_command(capacity):
    """Encode total in/out capacity, including NUL; zero submits a staged request."""
    if not isinstance(capacity, int) or not 0 <= capacity <= MAX_IOCTL_CAPACITY:
        raise ValueError(f"ioctl capacity must be 0..{MAX_IOCTL_CAPACITY} bytes")
    return IOCTL_COMMAND | (capacity << 16)


def meta_json(mountpoint, payload):
    """Command-file API for unbound server-registered JSON operations (e.g. capabilities).

    Note: `chown` requires a bound file/directory fd via `meta_json_ioctl`.

    Return one response without automatic RPC retries.

    Each open is an independent session. FUSE forces direct I/O; callers do not
    need O_DIRECT or aligned buffers. A zero-capacity JSON ioctl submits once and pread reads the
    response from offset zero. A submit failure can mean an unknown outcome;
    reopening and resubmitting a mutating operation is not automatically safe.
    """
    if not isinstance(payload, str):
        raise TypeError("payload must be a JSON string")
    request = payload.encode("utf-8")
    if not 1 <= len(request) <= MAX_REQUEST:
        raise ValueError(f"JSON request must be 1..{MAX_REQUEST} bytes")
    fd = os.open(os.path.join(mountpoint, "3fs-virt", "meta-json"), os.O_RDWR | os.O_CLOEXEC)
    try:
        offset = 0
        while offset < len(request):
            count = os.pwrite(fd, memoryview(request)[offset:offset + IO_CHUNK], offset)
            if count <= 0:
                raise OSError("short JSON command write")
            offset += count
        fcntl.ioctl(fd, meta_json_ioctl_command(0))
        response = bytearray()
        while True:
            chunk = os.pread(fd, min(IO_CHUNK, MAX_RESPONSE + 1 - len(response)), len(response))
            if not chunk:
                return response.decode("utf-8")
            response.extend(chunk)
            if len(response) > MAX_RESPONSE:
                raise RuntimeError("JSON response exceeds 16 MiB")
    finally:
        os.close(fd)


def meta_json_ioctl(fd, payload, *, capacity=MAX_IOCTL_CAPACITY):
    """fd-bound API for the server-registered JSON operations.

    FUSE supplies the file/directory inode separately from this JSON payload.
    capacity is the total input/output buffer size, including NUL, and may be
    2..16383 bytes on the supported FUSE ioctl ABI. This is a transport limit,
    not a fixed JSON schema limit. No retries or automatic response resizing.
    """
    if not isinstance(payload, str):
        raise TypeError("payload must be a JSON string")
    request = payload.encode("utf-8")
    command = meta_json_ioctl_command(capacity)
    if capacity < 2 or not request or len(request) >= capacity or b"\0" in request:
        raise ValueError("ioctl capacity must fit nonempty JSON plus its NUL terminator")
    buffer = bytearray(capacity)
    buffer[:len(request)] = request
    fcntl.ioctl(fd, command, buffer, True)
    end = buffer.find(b"\0")
    if end < 0:
        raise RuntimeError("ioctl JSON response is not NUL-terminated")
    return buffer[:end].decode("utf-8")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("path", help="mountpoint, or opened-object path with --ioctl")
    parser.add_argument("payload", help="JSON string, or - to read stdin")
    parser.add_argument("--ioctl", action="store_true", help="bind the request to this file or directory")
    parser.add_argument("--capacity", type=int, default=None, help="--ioctl buffer bytes, including NUL; default FUSE maximum")
    args = parser.parse_args()
    if args.capacity is not None and not args.ioctl:
        parser.error("--capacity is only valid with --ioctl")
    payload = sys.stdin.read() if args.payload == "-" else args.payload
    if args.ioctl:
        fd = os.open(args.path, os.O_RDONLY | os.O_CLOEXEC | os.O_NONBLOCK)
        try:
            capacity = MAX_IOCTL_CAPACITY if args.capacity is None else args.capacity
            print(meta_json_ioctl(fd, payload, capacity=capacity))
        finally:
            os.close(fd)
    else:
        print(meta_json(args.path, payload))


if __name__ == "__main__":
    main()
