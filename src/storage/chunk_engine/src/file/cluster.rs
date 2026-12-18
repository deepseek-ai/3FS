use std::fs::File;
use std::io::IoSlice;
use std::os::fd::AsRawFd;
use std::os::unix::fs::FileExt;
use std::path::Path;
use std::{fs::OpenOptions, os::unix::fs::OpenOptionsExt};

use super::super::*;

const PUNCH_HOLE_FLAGS: i32 = libc::FALLOC_FL_PUNCH_HOLE | libc::FALLOC_FL_KEEP_SIZE;

pub struct Cluster {
    pub normal_fd: File,
    pub direct_fd: File,
}

impl Cluster {
    pub fn open(path: &Path, create: bool, support_direct_io: bool) -> Result<Self> {
        let normal_fd = OpenOptions::new()
            .read(true)
            .write(true)
            .create(create)
            .custom_flags(libc::O_SYNC)
            .open(path)
            .map_err(|err| Error::IoError(format!("open {path:?} failed: {err:?}")))?;

        let direct_fd = OpenOptions::new()
            .read(true)
            .write(true)
            .custom_flags(if support_direct_io {
                libc::O_DIRECT
            } else {
                libc::O_SYNC
            })
            .open(path)
            .map_err(|err| Error::IoError(format!("open {path:?} failed: {err:?}")))?;

        Ok(Self {
            normal_fd,
            direct_fd,
        })
    }

    /// Allocate or deallocate space for a group using fallocate.
    ///
    /// Uses normal_fd (with O_SYNC) to ensure metadata is persisted to disk.
    /// Since both normal_fd and direct_fd refer to the same inode, space allocation
    /// affects both file descriptors equally.
    pub fn fallocate(&self, group_id: GroupId, punch_hole: bool) -> Result<()> {
        let res = unsafe {
            libc::fallocate(
                self.normal_fd.as_raw_fd(),
                if punch_hole { PUNCH_HOLE_FLAGS } else { 0 },
                group_id.offset().into(),
                group_id.size().into(),
            )
        };
        if res == -1 {
            Err(Error::IoError(format!(
                "fallocate {} error: {:?}",
                self.normal_fd.as_raw_fd(),
                std::io::Error::last_os_error()
            )))
        } else {
            Ok(())
        }
    }

    pub fn pread(
        &self,
        pos: Position,
        mut buf: &mut [u8],
        offset: u32,
        use_normal_fd: bool,
    ) -> Result<()> {
        let aligned = is_aligned_io(buf, offset);
        let mut offset = pos.offset() + offset;
        while !buf.is_empty() {
            let fd = if !use_normal_fd && aligned && is_aligned_len(buf.len() as u32) {
                &self.direct_fd
            } else {
                &self.normal_fd
            };

            match fd.read_at(buf, offset.into()) {
                Ok(0) => return Err(Error::IoError(format!("read {fd:?} return 0"))),
                Ok(n) => {
                    buf = &mut buf[n..];
                    offset += n;
                }
                Err(e) => Self::handle_error(e)?,
            }
        }
        Ok(())
    }

    pub fn pwrite(
        &self,
        pos: Position,
        mut buf: &[u8],
        offset: u32,
        use_normal_fd: bool,
    ) -> Result<()> {
        let aligned = is_aligned_io(buf, offset);
        let mut offset = pos.offset() + offset;
        while !buf.is_empty() {
            let fd = if !use_normal_fd && aligned && is_aligned_len(buf.len() as u32) {
                &self.direct_fd
            } else {
                &self.normal_fd
            };

            match fd.write_at(buf, offset.into()) {
                Ok(0) => return Err(Error::IoError(format!("write {fd:?} return 0"))),
                Ok(n) => {
                    buf = &buf[n..];
                    offset += n as u64;
                }
                Err(e) => Self::handle_error(e)?,
            }
        }
        Ok(())
    }

    /// Write all buffers consecutively, advancing across vectors on short writes.
    pub(crate) fn pwritev(
        &self,
        pos: Position,
        bufs: &mut [IoSlice<'_>],
        offset: u32,
        use_normal_fd: bool,
    ) -> Result<()> {
        self.pwritev_with(pos, bufs, offset, use_normal_fd, |fd, bufs, offset| {
            // SAFETY: IoSlice is ABI-compatible with libc::iovec on Unix. Its
            // borrowed buffers remain live for the duration of this call, and
            // pwritev only reads them. The write loop bounds the vector count.
            let written = unsafe {
                libc::pwritev(
                    fd.as_raw_fd(),
                    bufs.as_ptr().cast(),
                    bufs.len() as libc::c_int,
                    offset as libc::off_t,
                )
            };
            if written < 0 {
                Err(std::io::Error::last_os_error())
            } else {
                Ok(written as usize)
            }
        })
    }

    fn pwritev_with(
        &self,
        pos: Position,
        bufs: &mut [IoSlice<'_>],
        offset: u32,
        use_normal_fd: bool,
        mut write: impl FnMut(&File, &[IoSlice<'_>], u64) -> std::io::Result<usize>,
    ) -> Result<()> {
        // POSIX guarantees at least 16 vectors per call. Current callers use at
        // most three, so they fit in one call without any temporary allocation.
        const MAX_VECTORS: usize = 16;
        // Empty slices need not have aligned pointers. Some Direct I/O paths
        // check even zero-length vectors, so remove all empty segments while
        // preserving the order of the data, without allocating another array.
        let mut nonempty = 0;
        for index in 0..bufs.len() {
            if !bufs[index].is_empty() {
                bufs.swap(nonempty, index);
                nonempty += 1;
            }
        }
        let mut bufs = &mut bufs[..nonempty];
        let mut offset = u64::from(pos.offset()) + u64::from(offset);
        while !bufs.is_empty() {
            let batch = &bufs[..bufs.len().min(MAX_VECTORS)];
            // A short write may leave an unaligned pointer, length or offset.
            // Check all remaining buffers again before choosing Direct I/O.
            let aligned = offset % ALIGN_SIZE.0 == 0 && batch.iter().all(|buf| is_aligned_buf(buf));
            let fd = if !use_normal_fd && aligned {
                &self.direct_fd
            } else {
                &self.normal_fd
            };

            match write(fd, batch, offset) {
                Ok(0) => return Err(Error::IoError(format!("writev {fd:?} return 0"))),
                Ok(n) => {
                    IoSlice::advance_slices(&mut bufs, n);
                    offset += n as u64;
                }
                Err(e) => Self::handle_error(e)?,
            }
        }
        Ok(())
    }

    fn handle_error(e: std::io::Error) -> Result<()> {
        if e.kind() == std::io::ErrorKind::Interrupted {
            Ok(())
        } else {
            Err(Error::IoError(format!("io error: {e:?}")))
        }
    }

    /// Call syncfs to sync all filesystem data and metadata.
    ///
    /// Uses normal_fd since syncfs operates on the filesystem level, not on
    /// the specific file descriptor. Any file descriptor from the same filesystem
    /// would work, but normal_fd is chosen for consistency with fallocate.
    pub fn syncfs(&self) -> Result<()> {
        let res = unsafe { libc::syncfs(self.normal_fd.as_raw_fd()) };
        if res == -1 {
            Err(Error::with_errno("syncfs error"))
        } else {
            Ok(())
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn vectored_test_cluster() -> (tempfile::TempDir, Cluster) {
        let dir = tempfile::tempdir().unwrap();
        let support_direct_io = FsType::check(&dir).support_direct_io();
        let cluster = Cluster::open(&dir.path().join("vectored"), true, support_direct_io).unwrap();
        (dir, cluster)
    }

    #[test]
    fn test_cluster_pwritev_data_and_offsets() {
        let (_dir, cluster) = vectored_test_cluster();
        let pos = Position::new(GroupId::new(CHUNK_SIZE_SMALL, 0, 1), 2);
        let mut data = create_aligned_vec(ALIGN_SIZE);
        data.fill(0x5a);
        let mut zeros = create_aligned_vec(ALIGN_SIZE);
        zeros.fill(0);

        for use_normal_fd in [false, true] {
            let mut bufs = [
                IoSlice::new(&[]),
                IoSlice::new(&data),
                IoSlice::new(&[]),
                IoSlice::new(&zeros),
                IoSlice::new(&[]),
            ];
            cluster
                .pwritev(pos, &mut bufs, 4096, use_normal_fd)
                .unwrap();
            let mut actual = vec![0; 8192];
            cluster
                .normal_fd
                .read_exact_at(&mut actual, u64::from(pos.offset()) + 4096)
                .unwrap();
            assert_eq!(&actual[..4096], &data[..]);
            assert_eq!(&actual[4096..], &zeros[..]);

            let mut bufs = [IoSlice::new(b"abc"), IoSlice::new(b"defgh")];
            cluster.pwritev(pos, &mut bufs, 3, use_normal_fd).unwrap();
            let mut actual = [0; 8];
            cluster
                .normal_fd
                .read_exact_at(&mut actual, u64::from(pos.offset()) + 3)
                .unwrap();
            assert_eq!(&actual, b"abcdefgh");
        }
    }

    #[test]
    fn test_cluster_pwritev_omits_unaligned_empty_vectors() {
        let (_dir, cluster) = vectored_test_cluster();
        let mut data = create_aligned_vec(ALIGN_SIZE * 2);
        data.fill(1);
        let empty = &data[1..1];
        assert!(!is_aligned_buf(empty));

        for use_normal_fd in [false, true] {
            let mut bufs = [
                IoSlice::new(empty),
                IoSlice::new(&data[..4096]),
                IoSlice::new(empty),
                IoSlice::new(empty),
                IoSlice::new(&data[4096..]),
                IoSlice::new(empty),
            ];
            let mut calls = 0;
            cluster
                .pwritev_with(
                    Position::from(0),
                    &mut bufs,
                    0,
                    use_normal_fd,
                    |fd, bufs, offset| {
                        let expected_fd = if use_normal_fd {
                            &cluster.normal_fd
                        } else {
                            &cluster.direct_fd
                        };
                        assert_eq!(fd.as_raw_fd(), expected_fd.as_raw_fd());
                        assert_eq!(offset, 0);
                        assert_eq!(bufs.len(), 2);
                        assert!(bufs
                            .iter()
                            .all(|buf| !buf.is_empty() && is_aligned_buf(buf)));
                        assert_eq!(bufs[0].as_ptr(), data.as_ptr());
                        assert_eq!(bufs[1].as_ptr(), data[4096..].as_ptr());
                        calls += 1;
                        Ok(8192)
                    },
                )
                .unwrap();
            assert_eq!(calls, 1);
        }
    }

    #[test]
    fn test_cluster_pwritev_short_writes_and_interrupts() {
        let (_dir, cluster) = vectored_test_cluster();
        let mut bufs = [
            IoSlice::new(&[]),
            IoSlice::new(b"abc"),
            IoSlice::new(&[]),
            IoSlice::new(b"defg"),
            IoSlice::new(b"hi"),
            IoSlice::new(&[]),
        ];
        let pos = Position::new(GroupId::new(CHUNK_SIZE_SMALL, 0, 1), 2);
        let start = u64::from(pos.offset()) + 31;
        let mut calls = 0;
        let mut written = Vec::new();
        cluster
            .pwritev_with(pos, &mut bufs, 31, false, |fd, bufs, offset| {
                assert!(bufs.iter().all(|buf| !buf.is_empty()));
                assert_eq!(fd.as_raw_fd(), cluster.normal_fd.as_raw_fd());
                assert_eq!(offset, start + written.len() as u64);
                calls += 1;
                let n = match calls {
                    1 => return Err(std::io::Error::from_raw_os_error(libc::EINTR)),
                    2 => 2,
                    3 => 4,
                    4 => 3,
                    _ => panic!("unexpected write"),
                };
                written.extend(bufs.iter().flat_map(|buf| buf.iter().copied()).take(n));
                Ok(n)
            })
            .unwrap();
        assert_eq!(calls, 4);
        assert_eq!(written, b"abcdefghi");
    }

    #[test]
    fn test_cluster_pwritev_rechecks_alignment_after_short_write() {
        let (_dir, cluster) = vectored_test_cluster();
        let mut data = create_aligned_vec(ALIGN_SIZE * 3);
        data.fill(1);
        let mut bufs = [IoSlice::new(&data[..4096]), IoSlice::new(&data[4096..])];
        let mut calls = 0;
        cluster
            .pwritev_with(
                Position::from(0),
                &mut bufs,
                0,
                false,
                |fd, bufs, offset| {
                    calls += 1;
                    let (expected_fd, expected_offset, n) = match calls {
                        1 => (&cluster.direct_fd, 0, 4097),
                        2 => (&cluster.normal_fd, 4097, 4095),
                        3 => (&cluster.direct_fd, 8192, 4096),
                        _ => panic!("unexpected write"),
                    };
                    assert_eq!(fd.as_raw_fd(), expected_fd.as_raw_fd());
                    assert_eq!(offset, expected_offset);
                    assert_eq!(
                        bufs.iter().map(|buf| buf.len()).sum::<usize>(),
                        12288 - offset as usize
                    );
                    Ok(n)
                },
            )
            .unwrap();
        assert_eq!(calls, 3);
    }

    #[test]
    fn test_cluster_pwritev_checks_each_vector_and_forced_normal_fd() {
        let (_dir, cluster) = vectored_test_cluster();
        let mut data = create_aligned_vec(ALIGN_SIZE * 2);
        data.fill(1);
        // The first two cases have an aligned total length but an unaligned
        // second buffer address or individual buffer lengths.
        for (first, second, offset, use_normal_fd) in [
            (&data[..4096], &data[1..4097], 0, false),
            (&data[..4095], &data[4095..4096], 0, false),
            (&data[..4096], &data[4096..], 1, false),
            (&data[..4096], &data[4096..], 0, true),
        ] {
            let mut bufs = [IoSlice::new(first), IoSlice::new(second)];
            cluster
                .pwritev_with(
                    Position::from(0),
                    &mut bufs,
                    offset,
                    use_normal_fd,
                    |fd, bufs, _| {
                        assert_eq!(fd.as_raw_fd(), cluster.normal_fd.as_raw_fd());
                        Ok(bufs.iter().map(|buf| buf.len()).sum())
                    },
                )
                .unwrap();
        }
    }

    #[test]
    fn test_cluster_pwritev_empty_and_failed_writes() {
        let (_dir, cluster) = vectored_test_cluster();
        let mut empty = [IoSlice::new(&[]), IoSlice::new(&[])];
        cluster
            .pwritev_with(Position::from(0), &mut empty, 0, false, |_, _, _| {
                panic!("empty write must not issue a syscall")
            })
            .unwrap();

        for result in [Ok(0), Err(std::io::Error::from_raw_os_error(libc::EIO))] {
            let mut result = Some(result);
            let mut bufs = [IoSlice::new(b"abc")];
            let error = cluster
                .pwritev_with(Position::from(0), &mut bufs, 0, false, |_, _, _| {
                    result.take().expect("failed write must not be retried")
                })
                .unwrap_err();
            assert!(matches!(error, Error::IoError(_)));
        }
    }

    #[test]
    fn test_cluster_pwritev_batches_many_vectors() {
        let (_dir, cluster) = vectored_test_cluster();
        let mut bufs = [IoSlice::new(b"x"); 19];
        let mut calls = 0;
        cluster
            .pwritev_with(Position::from(0), &mut bufs, 0, false, |_, bufs, offset| {
                let (expected_offset, expected_len) = if calls == 0 { (0, 16) } else { (16, 3) };
                assert_eq!(offset, expected_offset);
                assert_eq!(bufs.len(), expected_len);
                calls += 1;
                Ok(bufs.len())
            })
            .unwrap();
        assert_eq!(calls, 2);
    }

    #[test]
    fn test_cluster_open() {
        let dir = tempfile::tempdir().unwrap();
        let support_direct_io = FsType::check(&dir).support_direct_io();

        for chunk_size in [CHUNK_SIZE_NORMAL, CHUNK_SIZE_SMALL, CHUNK_SIZE_LARGE] {
            let file_path = dir.path().join(format!("test.cluster.{}", chunk_size));
            assert!(Cluster::open(&file_path, false, support_direct_io).is_err());

            let cluster = Cluster::open(&file_path, true, support_direct_io).unwrap();
            let meta = cluster.normal_fd.metadata().unwrap();
            assert_eq!(meta.len(), 0);

            let cluster = Cluster::open(&file_path, false, support_direct_io).unwrap();
            let group_id = GroupId::new(chunk_size, 0, 0);

            let mut buf = [0u8; 5];
            let pos = Position::new(group_id, 0);
            assert!(cluster.pread(pos, &mut buf, 0, false).is_err());

            cluster.fallocate(group_id, false).unwrap();
            let meta = cluster.normal_fd.metadata().unwrap();
            assert_eq!(meta.len(), group_id.size());

            let bytes = "hello world!".as_bytes();
            assert!(cluster.pwrite(pos, bytes, 0, false).is_ok());

            assert!(cluster.pread(pos, &mut buf, 0, false).is_ok());
            assert_eq!(&buf, &bytes[0..buf.len()]);

            cluster.fallocate(group_id, true).unwrap();
            let meta = cluster.normal_fd.metadata().unwrap();
            assert_eq!(meta.len(), group_id.size());
        }

        assert!(Cluster::open(Path::new("/dev/null"), false, support_direct_io).is_err());

        let cluster = Cluster {
            normal_fd: File::open("/dev/null").unwrap(),
            direct_fd: File::open("/dev/null").unwrap(),
        };
        assert!(cluster.fallocate(GroupId::default(), false).is_err());
        assert!(cluster.fallocate(GroupId::default(), true).is_err());
        assert!(cluster.pwrite(Position::from(0), &[1], 0, false).is_err());

        // O_PATH owns a valid descriptor but rejects both syncfs and pread.
        let path_fd = OpenOptions::new()
            .read(true)
            .custom_flags(libc::O_PATH)
            .open(dir.path())
            .unwrap();
        let cluster = Cluster {
            normal_fd: path_fd.try_clone().unwrap(),
            direct_fd: path_fd,
        };
        assert!(cluster.syncfs().is_err());
        let mut buf = [0u8; 32];
        assert!(cluster
            .pread(Position::from(0), &mut buf, 0, false)
            .is_err());

        assert!(Cluster::handle_error(std::io::Error::from_raw_os_error(libc::EINTR)).is_ok());
    }
}
