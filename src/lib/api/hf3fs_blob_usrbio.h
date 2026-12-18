#pragma once

// Batched blob directory IO over USRBIO.
//
// Every blob directory has a hidden control file named HF3FS_BLOB_USRBIO_NAME. Open it
// (O_RDONLY for reads, O_WRONLY or O_RDWR for puts/deletes), register the fd with
// hf3fs_reg_fd(), and prepare one IO per blob operation with hf3fs_prep_io():
//
//   hf3fs_prep_io(ior, iov, read, record, control_fd, blob_off, record_len, userdata);
//
// `record` points into the iov. Its layout is fixed:
//
//   record                      struct hf3fs_blob_io (HF3FS_BLOB_IO_HDR_SIZE bytes, name inside)
//   record + data_off           the data area, up to record + record_len
//
// data_off 0 means HF3FS_BLOB_IO_HDR_SIZE; a larger data_off places (e.g. aligns) the
// data area further into the record. The data area's length is record_len - data_off:
// the blob length of a put, the capacity of a read. The file offset of the IO is the
// offset within the blob for READ and must be 0 otherwise.
// Records submitted together run concurrently and unordered: submit several operations on
// one name in separate batches.
// Read rings accept only HF3FS_BLOB_IO_READ, write rings only PUT, PUT_EXCL and DELETE.
// As with files, the ring owner must hold the control file of the record's directory open
// on the mount, for reading (read rings) or writing (write rings), else -EPERM.
// Every record is also authorized against the directory ACL as the ring owner, by uid and
// primary gid only: supplementary groups that let the control file open grant nothing
// here (-EPERM per record).
// Blobs are small objects: USRBIO addresses at most 4 GiB (UINT32_MAX bytes) of a blob, and
// larger puts, reads past it and reads of a larger blob fail with -EFBIG.
//
// Completion results (hf3fs_cqe::result), -errno on failure:
//   READ      bytes copied into the data area (short at the end of the blob, 0 when the
//             offset >= the blob length); blob_len is written back into the header.
//             -ESTALE when the blob is replaced or deleted during the read: retry.
//   PUT       the data length: the blob was published atomically, replacing any previous
//             blob of that name.
//   PUT_EXCL  the data length; -EEXIST when the name already exists.
//   DELETE    0; -ENOENT when the name does not exist. The data area is ignored.
// Puts are whole-blob only: a put either publishes the complete new blob or fails.
// A put that outlasts the daemon's blob_dir.max_put_duration fails with -ETIMEDOUT.
// Puts and deletes reach the kernel path of the same mount like changes made through
// another mount: names it has cached may show their old attributes until they time out.
// The daemon copies the header once, before any storage IO; the data area is owned by
// the daemon until the completion is reaped, as with any USRBIO buffer.

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HF3FS_BLOB_USRBIO_NAME ".hf3fs_usrbio"
#define HF3FS_BLOB_IO_NAME_MAX 255
#define HF3FS_BLOB_IO_HDR_SIZE 272

enum hf3fs_blob_io_op {
  HF3FS_BLOB_IO_READ = 1,
  HF3FS_BLOB_IO_PUT = 2,       // create or replace
  HF3FS_BLOB_IO_PUT_EXCL = 3,  // create only
  HF3FS_BLOB_IO_DELETE = 4,
};

struct hf3fs_blob_io {
  uint32_t op;                            // enum hf3fs_blob_io_op
  uint32_t name_len;                      // 1..HF3FS_BLOB_IO_NAME_MAX bytes of name
  uint32_t data_off;                      // data area offset from the record start; 0 = HF3FS_BLOB_IO_HDR_SIZE
  uint32_t blob_len;                      // READ output: length of the blob generation read
  char name[HF3FS_BLOB_IO_NAME_MAX + 1];  // the first name_len bytes; no terminator needed
};

#ifdef __cplusplus
}
static_assert(sizeof(hf3fs_blob_io) == HF3FS_BLOB_IO_HDR_SIZE, "hf3fs_blob_io is a fixed wire layout");
#endif
