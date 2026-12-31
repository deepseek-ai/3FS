import hf3fs_fuse.io as h3io

import gc
import numpy as np
import os
import sys
import multiprocessing as mp
import multiprocessing.shared_memory
import time
import weakref

fn = sys.argv[1] + '/file'
fd = os.open(fn, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)

data = np.random.randn(200 << 20).tobytes()
os.write(fd, data)
os.close(fd)

h3mp = h3io.extract_mount_point(sys.argv[1])
# a path that cannot be resolved has no mount point
assert h3io.extract_mount_point(sys.argv[1] + '/missing') is None
try:
    h3io.read_file(sys.argv[1] + '/missing')
    assert False, 'read_file() of a missing file did not fail'
except FileNotFoundError:
    pass

bs = h3io.read_file(fn, hf3fs_mount_point=h3mp)
assert data == bs, f'{fn} read out data not equal to those written in'

shm = mp.shared_memory.SharedMemory(size=10<<20, create=True)
iov = h3io.make_iovec(shm, h3mp, 0, -1)
shm.unlink()
ior = h3io.make_ioring(h3mp, 100, False, 0)

def open_fds():
    return len(os.listdir('/proc/self/fd'))

fn = sys.argv[1] + '/file2'
fd = os.open(fn, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)
nfds = open_fds()
DUPFD = h3io.h3fio.HF3FS_REG_FD_DUPFD
NO_DUPFD = h3io.h3fio.HF3FS_REG_FD_NO_DUPFD
# the library keeps no duplicate of fd: by default in Python, with flags=0 (the default of the
# C API), and with HF3FS_REG_FD_NO_DUPFD even next to HF3FS_REG_FD_DUPFD
for flags in (None, 0, NO_DUPFD, NO_DUPFD | DUPFD):
    h3io.register_fd(fd) if flags is None else h3io.register_fd(fd, flags)
    assert open_fds() == nfds, f'register_fd() duplicated the fd with flags={flags}'
    h3io.deregister_fd(fd)
# HF3FS_REG_FD_DUPFD selects the legacy dup mode, and deregistering closes the duplicate
h3io.register_fd(fd, DUPFD)
assert open_fds() == nfds + 1, 'register_fd(fd, HF3FS_REG_FD_DUPFD) did not duplicate the fd'
h3io.deregister_fd(fd)
assert open_fds() == nfds, 'deregister_fd() left the duplicate open'
h3io.register_fd(fd)

shm.buf[:] = bytes(len(shm.buf))
ior.prepare(iov[:], False, fd, 0)
write_len = ior.submit().wait(min_results=1)[0].result
assert write_len == len(shm.buf)

time.sleep(6) # After linux inode cache invalidated
assert os.path.getsize(fn) == len(shm.buf)

ior.prepare(iov[:], False, fd, len(shm.buf))
write_len = ior.submit().wait(min_results=1)[0].result
assert write_len == len(shm.buf)

h3io.force_fsync(fd) # Force update length
assert os.path.getsize(fn) == 2 * len(shm.buf)

h3io.deregister_fd(fd)
os.close(fd)

print('fuse io read test succeeded', len(shm.buf))

fn = sys.argv[1] + '/file3'
fd = os.open(fn, os.O_RDONLY | os.O_CREAT | os.O_EXCL, 0o666)
os.close(fd)
fd = os.open(fn, os.O_RDONLY) # No write permission
h3io.register_fd(fd)
erred = False
try:
    ior.prepare(iov[:], False, fd, 0)
except OSError as e:
    erred = True
    assert e.errno == 13, "Errno not correct" # Should raise EPERM
assert erred, "Didn't raise EPERM"
h3io.deregister_fd(fd)
os.close(fd)
print('fuse io permission test succeeded')

# userdata must stay alive without any caller-side reference: the ioring holds a
# reference from prepare() and hands it back with the result from wait()
class UserData:
    def __init__(self, i):
        self.i = i

fn = sys.argv[1] + '/file4'
fd = os.open(fn, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644)
h3io.register_fd(fd)

n = 64
chunk = len(shm.buf) // n
first = UserData(0)
wr = weakref.ref(first)
ior.prepare(iov[:chunk], False, fd, 0, userdata=first)
del first
for i in range(1, n):
    # temporary tuple, dropped right after prepare returns
    ior.prepare(iov[i * chunk:(i + 1) * chunk], False, fd, i * chunk, userdata=(i, fn, chunk, i * chunk))

# churn the allocator so freed userdata would get reused if the binding didn't hold a reference
gc.collect()
junk = [(j, 'junk', j, j) for j in range(100000)]
del junk
gc.collect()
assert wr() is not None, 'ioring dropped userdata reference after prepare'

res = ior.submit().wait(min_results=n)
assert len(res) == n
seen = set()
for r in res:
    assert r.result == chunk
    ud = r.userdata
    if isinstance(ud, UserData):
        seen.add(ud.i)
    else:
        assert isinstance(ud, tuple) and len(ud) == 4 and ud[1] == fn and ud[2] == chunk and ud[3] == ud[0] * chunk, \
            f'corrupted userdata: {ud!r}'
        seen.add(ud[0])
assert seen == set(range(n)), f'userdata set mismatch: {sorted(seen)}'

# results own the reference now; releasing them must free the userdata (no leak)
del res, r, ud
gc.collect()
assert wr() is None, 'userdata leaked after results are released'

h3io.deregister_fd(fd)
os.close(fd)
print('fuse io userdata lifetime test succeeded')
