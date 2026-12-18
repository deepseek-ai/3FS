"""End-to-end test for the high level fuse io API (hf3fs_fuse.high_level).

Usage: python3 high_level_io.py <work_dir_on_hf3fs>

Uses a small iov_size/ior_entries on purpose so a single read()/write()
batch spans multiple sub-batch flushes, and IOs larger than iov_size
exercise the pread/pwrite fallback path.
"""

import os
import sys
import threading

import numpy as np

import hf3fs_fuse.io as h3io
import hf3fs_fuse.high_level as hl

KiB = 1 << 10
MiB = 1 << 20

IOV_SIZE = 1 * MiB
IOR_ENTRIES = 16
NUM_THREADS = 4
CHUNK = 128 * KiB
FILE_SIZE = 8 * MiB


def make_read_iocb(fd, offset, nbytes):
    buf = np.zeros(nbytes, dtype=np.uint8)
    iocb = hl.Iocb()
    iocb.fd = fd
    iocb.offset = offset
    iocb.set_buffer(buf)
    return iocb, buf


def make_write_iocb(fd, offset, buf):
    iocb = hl.Iocb()
    iocb.fd = fd
    iocb.offset = offset
    iocb.set_buffer(buf)
    return iocb


def random_array(nbytes):
    return np.frombuffer(os.urandom(nbytes), dtype=np.uint8).copy()


def main():
    work_dir = sys.argv[1]
    mount_point = h3io.extract_mount_point(work_dir)
    assert mount_point, 'not on hf3fs: {}'.format(work_dir)

    conf = hl.Config()
    conf.hf3fs_mount_point = mount_point
    conf.num_threads = NUM_THREADS
    conf.queue_capacity = 64
    conf.iov_size = IOV_SIZE
    conf.ior_entries = IOR_ENTRIES
    client = hl.Client()
    assert client.init(conf) == 0, 'client init failed'

    # source file with known content, written through the kernel
    data = random_array(FILE_SIZE)
    src = os.path.join(work_dir, 'src.dat')
    fd = os.open(src, os.O_RDWR | os.O_CREAT | os.O_EXCL, 0o644)
    os.write(fd, data.tobytes())
    assert client.reg_fd(fd) == 0, 'reg_fd failed'

    # 1. batched sequential read spanning many sub-batch flushes
    #    (64 iocbs; iov_size flushes every 8, ior_entries every 16)
    n = FILE_SIZE // CHUNK
    pairs = [make_read_iocb(fd, i * CHUNK, CHUNK) for i in range(n)]
    iocbs = [p[0] for p in pairs]
    bufs = [p[1] for p in pairs]
    results = client.read(iocbs)
    assert len(results) == n
    for i in range(n):
        assert results[i] == CHUNK, 'iocb {}: result {} != {}'.format(i, results[i], CHUNK)
        assert np.array_equal(bufs[i], data[i * CHUNK:(i + 1) * CHUNK]), \
            'iocb {}: data mismatch'.format(i)
    print('high level io: batched read passed')

    # 2. unaligned offset/length read
    off, ln = 12345, 54321
    iocb, buf = make_read_iocb(fd, off, ln)
    results = client.read([iocb])
    assert results[0] == ln, 'unaligned read result {} != {}'.format(results[0], ln)
    assert np.array_equal(buf, data[off:off + ln]), 'unaligned read data mismatch'
    print('high level io: unaligned read passed')

    # 3. reads crossing and entirely past EOF
    tail = 64 * KiB
    iocb1, buf1 = make_read_iocb(fd, FILE_SIZE - tail, CHUNK)
    iocb2, _ = make_read_iocb(fd, FILE_SIZE + MiB, 4 * KiB)
    results = client.read([iocb1, iocb2])
    assert results[0] == tail, 'short read result {} != {}'.format(results[0], tail)
    # only the first `result` bytes are defined for a short read
    assert np.array_equal(buf1[:tail], data[FILE_SIZE - tail:]), 'short read data mismatch'
    assert results[1] == 0, 'read past EOF result {} != 0'.format(results[1])
    print('high level io: eof read passed')

    # 4. IO larger than iov_size falls back to pread, mixed with a normal one
    big_off, big_len = 1 * MiB, 3 * MiB
    small_iocb, small_buf = make_read_iocb(fd, 0, 4 * KiB)
    big_iocb, big_buf = make_read_iocb(fd, big_off, big_len)
    results = client.read([small_iocb, big_iocb])
    assert results[0] == 4 * KiB and np.array_equal(small_buf, data[:4 * KiB])
    assert results[1] == big_len, 'large read result {} != {}'.format(results[1], big_len)
    assert np.array_equal(big_buf, data[big_off:big_off + big_len]), 'large read data mismatch'
    print('high level io: large io fallback passed')

    # 5. concurrent reads from many python threads (gil released inside read)
    def read_worker(tid, errors):
        try:
            rng = np.random.default_rng(tid)
            for _ in range(3):
                offs = [int(o) * 4 * KiB
                        for o in rng.integers(0, (FILE_SIZE - CHUNK) // (4 * KiB), size=16)]
                ps = [make_read_iocb(fd, o, CHUNK) for o in offs]
                res = client.read([p[0] for p in ps])
                for i, o in enumerate(offs):
                    assert res[i] == CHUNK
                    assert np.array_equal(ps[i][1], data[o:o + CHUNK])
        except Exception as e:
            errors.append((tid, repr(e)))

    errors = []
    threads = [threading.Thread(target=read_worker, args=(t, errors))
               for t in range(2 * NUM_THREADS)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    assert not errors, 'concurrent read errors: {}'.format(errors)
    print('high level io: concurrent read passed')

    # 6. batched write spanning sub-batch flushes, plus a >iov_size pwrite fallback
    dst = os.path.join(work_dir, 'dst.dat')
    wfd = os.open(dst, os.O_RDWR | os.O_CREAT | os.O_EXCL, 0o644)
    assert client.reg_fd(wfd) == 0, 'reg_fd failed'
    wsize = 4 * MiB
    wdata = random_array(wsize)
    iocbs = [make_write_iocb(wfd, i * CHUNK, wdata[i * CHUNK:(i + 1) * CHUNK])
             for i in range(wsize // CHUNK)]
    results = client.write(iocbs)
    assert all(r == CHUNK for r in results), 'write results: {}'.format(results)

    big_wdata = random_array(3 * MiB)
    results = client.write([make_write_iocb(wfd, wsize, big_wdata)])
    assert results[0] == len(big_wdata), 'large write result {}'.format(results[0])
    print('high level io: batched write passed')

    # 7. a failing iocb in a batch doesn't poison the others:
    #    write via a read-only fd must fail, write via a valid fd must land
    rofd = os.open(src, os.O_RDONLY)
    assert client.reg_fd(rofd) == 0, 'reg_fd failed'
    patch = random_array(4 * KiB)
    results = client.write([
        make_write_iocb(rofd, 0, random_array(4 * KiB)),
        make_write_iocb(wfd, 0, patch),
    ])
    assert results[0] < 0, 'write via read-only fd should fail, got {}'.format(results[0])
    assert results[1] == 4 * KiB, 'good write in mixed batch got {}'.format(results[1])
    print('high level io: error isolation passed (ro-fd write -> {})'.format(results[0]))

    # source file must be untouched by the failed write (verify server-side via usrbio)
    iocb, buf = make_read_iocb(fd, 0, 4 * KiB)
    results = client.read([iocb])
    assert results[0] == 4 * KiB and np.array_equal(buf, data[:4 * KiB]), \
        'src corrupted by failed write'

    # 8. written data is visible through the kernel: fsync to update length,
    #    then plain read (dst was never read via the kernel, so no stale cache)
    h3io.force_fsync(wfd)
    total = wsize + len(big_wdata)
    assert os.path.getsize(dst) == total, \
        'file size {} != {}'.format(os.path.getsize(dst), total)
    with open(dst, 'rb') as f:
        rb = np.frombuffer(f.read(), dtype=np.uint8)
    assert len(rb) == total
    assert np.array_equal(rb[:4 * KiB], patch), 'patch write not visible'
    assert np.array_equal(rb[4 * KiB:wsize], wdata[4 * KiB:]), 'batched write data mismatch'
    assert np.array_equal(rb[wsize:], big_wdata), 'large write data mismatch'
    print('high level io: kernel visibility passed')

    client.dereg_fd(rofd)
    os.close(rofd)
    client.dereg_fd(wfd)
    os.close(wfd)
    client.dereg_fd(fd)
    os.close(fd)
    del client

    print('high level io: all tests passed')


if __name__ == '__main__':
    main()
