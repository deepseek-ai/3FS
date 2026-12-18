# fio engine for 3FS USRBIO

This external [fio](https://github.com/axboe/fio) engine submits reads and writes
through USRBIO on a mounted 3FS filesystem.

## Build

Use the **same configured fio source tree and binary**. The plugin depends on
fio's internal headers and generated `config-host.h`. The example uses fio 3.42.
From the 3FS repository root, after [configuring 3FS](../../README.md#build-3fs),
run the following commands.

```bash
export FIO_SRC_DIR=/absolute/path/to/fio
make -C "$FIO_SRC_DIR" -j "$(nproc)" fio
cmake --build build --target hf3fs_api_shared -j "$(nproc)"
make -C benchmarks/fio_usrbio
plugin="$PWD/benchmarks/fio_usrbio/hf3fs_usrbio.so"
"$FIO_SRC_DIR/fio" --enghelp="$plugin"
```

The Makefile uses `src/lib/api` for headers and `build/src/lib/api` for
`libhf3fs_api_shared.so`. Override `HF3FS_INCLUDE_DIR` or `HF3FS_LIB_DIR` with
absolute paths for other layouts. For example, set
`HF3FS_LIB_DIR="$PWD/build/release/src/lib/api"` for the release preset.
The plugin records this library directory in its runtime search path.
Run `make -C benchmarks/fio_usrbio clean` before changing fio builds.

## Run a read benchmark

Set `mountpoint` to the 3FS FUSE mount and `filename` to an existing file of
at least 64 MiB on that mount. Use the same shell as above.

```bash
mountpoint=/mnt/3fs
filename="$mountpoint/testfile"
"$FIO_SRC_DIR/fio" --readonly --name=usrbio-read \
    --ioengine="external:$plugin" --mountpoint="$mountpoint" --filename="$filename" \
    --rw=randread --bs=4k --size=64m --ior_batch=1 \
    --iodepth=32 --iodepth_batch_submit=32 \
    --iodepth_batch_complete_min=32 --iodepth_batch_complete_max=32 \
    --lat_percentiles=1 --clat_percentiles=0
```

- Set `ior_batch=1` for strict batches or `ior_batch=0` (default) for continuous
  rings. In continuous mode, `ior_depth` sets the ring processing depth
  (default 0) and `ior_timeout` sets the read ring timeout in milliseconds (default 1).
- For batched small I/O, set all four `iodepth` options above to the batch size.
  The engine waits for the entire batch during submission, so use total latency
  (`lat`) for percentiles.
- The engine checks completion IDs and byte counts. A short read, including one
  at the end of a file, fails the job.
