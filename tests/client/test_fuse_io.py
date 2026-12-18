from hf3fs_fuse.io import make_iovec, make_ioring, ioring, register_fd, extract_mount_point

from datetime import timedelta
import numpy as np
import os
from multiprocessing.shared_memory import SharedMemory

iod = 4
batches = 8

fps = [os.environ.get('HF3FS_TEST_FILE', '/hf3fs-example/test/data/testread.0')]

print('files', len(fps))

mp = extract_mount_point(fps[0])
print('mount point', mp)

iovshm = SharedMemory(size=(iod * batches) << 20, create=True)
iov = make_iovec(iovshm, mp, 0, -1)

ior = make_ioring(mp, 100 << 10, True, iod)

fds = [os.open(fp, os.O_RDONLY) for fp in fps]
for fd in fds:
    register_fd(fd)

offs = (np.random.randn(10 << 20) * (400 << 20)).astype(np.int64)

try:
    idx = 0
    for i in range(iod * batches):
        ior.prepare(iov[i << 20:(i + 1) << 20], True, fds[i % len(fds)], abs(offs[idx] % (100 << 20))) # >> 20 << 20)
        idx += 1

    while idx < len(offs):
        res = ior.submit().wait(min_results=iod, timeout=timedelta(seconds=100000))
        left = len(res)
        for r in res:
    #        print(r.base_off >> 20, r.result)
            ior.prepare(iov[r.base_off:r.base_off + (1 << 20)], True, fds[i % len(fds)], abs(offs[idx] % (100 << 20))) # >> 20 << 20)
            idx += 1

            if idx % 10000 == 0:
                print(idx)

    res = ior.submit().wait(min_results=left, timeout=timedelta(seconds=100000))
    # for r in res:
    #     print(r.base_off >> 20, r.result)
finally:
    del ior
    del iov

    iovshm.unlink()
