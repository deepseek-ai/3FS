import hf3fs_py_usrbio as h3fio
from hf3fs_py_usrbio import (
    register_fd,
    deregister_fd,
    force_fsync,
    extract_mount_point,
    hardlink,
    punch_hole,
    gdr_probe,
)

import multiprocessing.shared_memory
import os
import os.path
from uuid import uuid4

IOV_REG_ALLOW_RELAXED_ORDERING = getattr(h3fio, "IOV_REG_ALLOW_RELAXED_ORDERING", 1)


class iovec:
    def __init__(self, iov, link=None, owner=None):
        self.iov = iov
        self.link = link
        self._owner = owner
        self._closed = False

    def close(self):
        if self._closed:
            return
        self._closed = True
        try:
            if self.iov is not None and getattr(self.iov, "is_device", False):
                self.iov.unregister()
            elif self.link is not None:
                try:
                    os.unlink(self.link)
                except FileNotFoundError:
                    pass
        finally:
            # Drop C++ iovec and underlying tensor reference only AFTER unregister completes.
            self.iov = None
            self._owner = None

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc_val, exc_tb):
        self.close()
        return False

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass

    @property
    def is_device(self):
        return bool(self.iov is not None and getattr(self.iov, "is_device", False))

    @property
    def data_ptr(self):
        return self.iov.data_ptr if self.iov is not None else 0

    def __getitem__(self, slice):
        if self.iov is None:
            raise ValueError("cannot slice a closed iovec")
        return self.iov[slice]

    def __setitem__(self, slice, val):
        if self.iov is None:
            raise ValueError("cannot write to a closed iovec")
        self.iov[slice] = val


class ioring:
    def __init__(self, ior):
        self.ior = ior

    @staticmethod
    def size_for_entries(entries):
        return h3fio.ioring.size_for_entries(entries)

    def prepare(self, iov, *args, **kwargs):
        if isinstance(iov, iovec):
            if iov.iov is None:
                raise ValueError("cannot prepare I/O on a closed iovec")
            return self.ior.prepare(iov.iov, *args, **kwargs)
        else:
            return self.ior.prepare(iov, *args, **kwargs)

    def submit(self):
        return self.ior.submit()

    def wait(self, *args, **kwargs):
        return self.ior.wait(*args, **kwargs)


class IorPriority(object):
    HIGH = -1
    NORMAL = 0
    LOW = 1


def make_iovec(shm, hf3fs_mount_point, block_size=0, numa=-1):
    '''
    创建 iovec 对象

    Args:
        shm: Python multiprocessing.shared_memory.SharedMemory 对象
        hf3fs_mount_point: hf3fs 挂载点
        block_size: 默认为 0，代表整体视为一个 block，系统会按照 block_size 按块分配内存，防止触发 IB 注册驱动问题
        numa: 默认为 -1，代表不进行 numa 绑定，指定此参数可以指定内存绑定到固定 numa
    '''
    id = str(uuid4())
    target = os.path.normpath(f'/dev/shm/{shm.name}')
    link = f'{hf3fs_mount_point}/3fs-virt/iovs/{id}{f".b{block_size}" if block_size > 0 else ""}'

    os.symlink(target, link)

    return iovec(h3fio.iovec(shm.buf, id, hf3fs_mount_point, block_size, numa), link)


def _extract_cuda_array_ptr_and_size(obj):
    cai = obj.__cuda_array_interface__
    data = cai.get("data")
    if not data or len(data) < 1:
        raise ValueError("invalid __cuda_array_interface__: missing data")
    ptr = int(data[0])

    typestr = cai.get("typestr")
    if not isinstance(typestr, str) or len(typestr) < 3:
        raise ValueError(f"invalid __cuda_array_interface__ typestr: {typestr!r}")
    itemsize = int(typestr[2:])
    if itemsize <= 0:
        raise ValueError(f"invalid __cuda_array_interface__ itemsize: {itemsize}")

    shape = cai.get("shape")
    if shape is None:
        raise ValueError("invalid __cuda_array_interface__: missing shape")
    nelems = 1
    for dim in shape:
        if dim < 0:
            raise ValueError(f"negative dimension in __cuda_array_interface__ shape: {shape!r}")
        nelems *= int(dim)

    strides = cai.get("strides")
    if strides is not None and nelems > 0:
        if len(strides) != len(shape):
            raise ValueError("__cuda_array_interface__ strides length does not match shape")
        expected_stride = itemsize
        for dim, stride in zip(reversed(shape), reversed(strides)):
            if dim > 1 and stride != expected_stride:
                raise ValueError("CUDA array must be C-contiguous")
            expected_stride *= int(dim)

    return ptr, nelems * itemsize


def make_gpu_iovec(tensor_or_ptr, hf3fs_mount_point, size=None, flags=0):
    '''
    Register externally owned CUDA device memory (PyTorch Tensor, __cuda_array_interface__
    object, or raw device pointer) for GPU Direct RDMA via DMA-BUF.

    Use as a context manager (`with make_gpu_iovec(tensor, mp) as iov:`) or call
    `iov.close()` explicitly before freeing the underlying CUDA memory. The wrapper
    retains a reference to the tensor/array object until unregister completes.

    Args:
        tensor_or_ptr: PyTorch CUDA Tensor, object implementing __cuda_array_interface__,
            or integer device pointer.
        hf3fs_mount_point: 3FS mount point path.
        size: Byte size (required when tensor_or_ptr is an integer pointer; optional
            override <= object byte size otherwise).
        flags: Optional registration flags (e.g. IOV_REG_ALLOW_RELAXED_ORDERING).
    '''
    owner = None
    if hasattr(tensor_or_ptr, "data_ptr") and callable(tensor_or_ptr.data_ptr) and hasattr(tensor_or_ptr, "nbytes"):
        if hasattr(tensor_or_ptr, "is_cuda") and not tensor_or_ptr.is_cuda:
            raise ValueError("tensor must reside on a CUDA device")
        if hasattr(tensor_or_ptr, "is_contiguous") and callable(tensor_or_ptr.is_contiguous) and not tensor_or_ptr.is_contiguous():
            raise ValueError("CUDA tensor must be contiguous")
        ptr, owner = int(tensor_or_ptr.data_ptr()), tensor_or_ptr
        total_nbytes = int(tensor_or_ptr.nbytes)
    elif hasattr(tensor_or_ptr, "__cuda_array_interface__"):
        (ptr, total_nbytes), owner = _extract_cuda_array_ptr_and_size(tensor_or_ptr), tensor_or_ptr
    elif isinstance(tensor_or_ptr, int) and not isinstance(tensor_or_ptr, bool):
        if size is None or not isinstance(size, int) or isinstance(size, bool) or size <= 0:
            raise ValueError("size must be a positive integer when passing a raw device pointer")
        ptr = tensor_or_ptr
    else:
        raise TypeError(
            "tensor_or_ptr must be a CUDA tensor, an object implementing __cuda_array_interface__, "
            "or an integer device pointer"
        )

    if owner is not None:
        if size is None:
            size = total_nbytes
        else:
            size = int(size)
            if size <= 0 or size > total_nbytes:
                raise ValueError(f"size ({size}) must be within (0, {total_nbytes}]")

    if ptr <= 0 or size <= 0:
        raise ValueError("CUDA device pointer and size must be non-zero")

    raw_iov = h3fio.iovec.from_device_ptr(ptr, size, hf3fs_mount_point, flags)
    return iovec(raw_iov, link=None, owner=owner)


def make_ioring(hf3fs_mount_point, entries, for_read=True, io_depth=0, priority=None, timeout=None, numa=-1, flags=0):
    '''
    创建 ioring 对象
    可以用 io_depth 参数来控制读取策略，有以下三种情况：
    io_depth = 0 时，ioring 每次后台扫描任务或被通知有后台任务时，提交全部 io
    io_depth > 0 时，ioring 每次提交 io_depth 个 io，用户需保证最终有足量任务，否则 ioring 在 wait 时会卡住
    io_depth < 0 时，ioring 每次后台扫描任务或被通知有后台任务时，提交最多 -io_depth 个 io

    Args:
        hf3fs_mount_point: hf3fs 挂载点
        entries: ioring 最大存放 io 操作的个数
        for_read: 指定该 ioring 执行的操作，读为 True，写为 False
        io_depth: 指定读取策略
        numa: 默认为 -1，代表不进行 numa 绑定，指定此参数可以指定将 ioring 通信使用的内存绑定到固定 numa
        flags: 读写操作的一些额外选项，现在有用取值的主要是2可以在读到洞的时候报错而不是填0
    '''
    return ioring(h3fio.ioring(hf3fs_mount_point, entries, for_read, io_depth, priority, timeout, numa, flags))


# @param cb if set, will callback with read data and current offset, will return None
# suggested use is to use cb
def read_file(fn, hf3fs_mount_point=None, block_size=1 << 30, off=0, priority=None, cb=None):
    if hf3fs_mount_point is None:
        hf3fs_mount_point = extract_mount_point(fn)

    bufs = []

    try:
        fd = os.open(fn, os.O_RDONLY)
        register_fd(fd)
        shm = multiprocessing.shared_memory.SharedMemory(size=block_size, create=True)
        iov = make_iovec(shm, hf3fs_mount_point)
        ior = make_ioring(hf3fs_mount_point, 1, priority=priority)

        i = 0
        roff = off
        while True:
            ior.prepare(iov[:], True, fd, roff)
            done = ior.submit().wait(min_results=1)[0]
            if done.result < 0:
                raise OSError(-done.result)

            if done.result == 0:
                break

            if cb is None:
                bufs.append(bytes(shm.buf[:done.result]))
            else:
                res = cb(shm.buf[:done.result], roff)
                if type(res) == int:
                    roff = res
                    continue
                elif res:
                    return

            if done.result < block_size:
                break

            i += 1
            roff += block_size

        if cb is not None:
            return

        if len(bufs) == 1:
            return bufs[0]
        else:
            return b''.join(bufs)
    finally:
        deregister_fd(fd)
        os.close(fd)
        del ior
        del iov
        shm.close()
        shm.unlink()
