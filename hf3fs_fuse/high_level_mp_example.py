import os
from multiprocessing import Process
from hf3fs_fuse import high_level

fd = os.open('/hf3fs-example/prod/data/testread.0', os.O_RDONLY)

cfg = high_level.Config()
cfg.hf3fs_mount_point = '/hf3fs-example/prod'
cfg.num_threads = 1

cli = high_level.Client()
cli.reg_fd(fd)

def worker(i, fd):
    cli.init(cfg)

    buf = memoryview(bytearray(4096 * 10))
    iocbs = []
    for k in range(10):
        iocb = high_level.Iocb()
        iocb.offset = k * 4096
        iocb.fd = fd
        iocb.set_buffer(buf[k * 4096:(k + 1) * 4096])
        iocbs.append(iocb)
    res = cli.read(iocbs)
    print(res)
    print(bytes(buf[:100]))

procs = []
for i in range(10):
    procs.append(Process(target=worker, args=(i, fd)))
    procs[-1].start()
for proc in procs:
    proc.join()

cli.dereg_fd(fd)
os.close(fd)

