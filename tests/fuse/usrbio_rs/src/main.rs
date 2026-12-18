// Rust port of tests/fuse/fuse_io.py, built on the `usrbio` crate
// (the `usrbio` crate, published on crates.io).
//
// Usage: usrbio_test_rs <test_dir_on_3fs_mount>

use std::fs;
use std::io::Write as _;
use std::os::unix::io::AsRawFd;
use std::path::{Path, PathBuf};
use std::time::Duration;

use std::fs::OpenOptions;
use usrbio::{Error, File, Open3fsFile, Ring, RingConfig};

// _IOR('h', 11, uint32_t), see src/lib/api/fuse.h
const HF3FS_IOC_FSYNC: u64 = 0x8004680b;

extern "C" {
    fn ioctl(fd: i32, request: u64, ...) -> i32;
}

fn force_fsync(file: &File) {
    let ret = unsafe { ioctl(file.as_raw_fd(), HF3FS_IOC_FSYNC) };
    assert_eq!(
        ret,
        0,
        "HF3FS_IOC_FSYNC failed: {}",
        std::io::Error::last_os_error()
    );
}

fn gen_pattern(len: usize, seed: u64) -> Vec<u8> {
    let mut buf = vec![0u8; len];
    let mut x = seed;
    for b in buf.iter_mut() {
        x = x
            .wrapping_mul(6364136223846793005)
            .wrapping_add(1442695040888963407);
        *b = (x >> 33) as u8;
    }
    buf
}

fn ring_config() -> RingConfig {
    RingConfig {
        entries: 100,
        buf_size: 10 << 20,
        ..Default::default()
    }
}

// fuse_io.py test_read: write a large file via posix, read it back via usrbio and compare.
fn test_read(test_dir: &Path, mount_point: &Path) {
    let path = test_dir.join("usrbio_rs.read.bin");
    let data = gen_pattern(200 << 20, 0x3f5f5eed);
    {
        let mut f = fs::File::create(&path).unwrap();
        f.write_all(&data).unwrap();
    }

    let file = File::open(&path).unwrap();
    let mut ring = Ring::create(&ring_config(), mount_point).unwrap();

    let chunk = 10 << 20;
    let mut off = 0usize;
    while off < data.len() {
        let len = chunk.min(data.len() - off);
        let got = ring.read(&file, off as u64, len).unwrap();
        assert_eq!(got.len(), len, "short read at offset {}", off);
        assert!(
            got == &data[off..off + len],
            "data mismatch at offset {}",
            off
        );
        off += len;
    }

    // read at EOF returns 0 bytes
    let got = ring.read(&file, data.len() as u64, chunk).unwrap();
    assert!(got.is_empty(), "expected EOF, got {} bytes", got.len());

    drop(file);
    fs::remove_file(&path).unwrap();
    println!("test_read ok");
}

// fuse_io.py test_write: usrbio writes and file length visibility (sync window + forced fsync).
fn test_write(test_dir: &Path, mount_point: &Path) {
    let path = test_dir.join("usrbio_rs.write.bin");
    let file = OpenOptions::new()
        .write(true)
        .create_new(true)
        .open_3fs_file(&path)
        .unwrap();
    let mut ring = Ring::create(&ring_config(), mount_point).unwrap();

    let len = 10 << 20;
    let data1 = gen_pattern(len, 0x11111111);
    let n = ring.write(&file, &data1, 0).unwrap();
    assert_eq!(n, len);

    // fuse syncs the length within its sync window (as in fuse_io.py)
    std::thread::sleep(Duration::from_secs(6));
    assert_eq!(fs::metadata(&path).unwrap().len(), len as u64);

    let data2 = gen_pattern(len, 0x22222222);
    let n = ring.write(&file, &data2, len as u64).unwrap();
    assert_eq!(n, len);

    // force fsync makes the new length visible immediately
    force_fsync(&file);
    assert_eq!(fs::metadata(&path).unwrap().len(), 2 * len as u64);

    // read back both halves and compare
    let rfile = File::open(&path).unwrap();
    let got = ring.read(&rfile, 0, len).unwrap();
    assert!(got == &data1[..], "first write data mismatch");
    let got = ring.read(&rfile, len as u64, len).unwrap();
    assert!(got == &data2[..], "second write data mismatch");

    drop(rfile);
    drop(file);
    fs::remove_file(&path).unwrap();
    println!("test_write ok");
}

// fuse_io.py test_io_error: preparing a write on an O_RDONLY fd fails with EACCES.
fn test_io_error(test_dir: &Path, mount_point: &Path) {
    let path = test_dir.join("usrbio_rs.rdonly.bin");
    fs::write(&path, b"hello").unwrap();

    let file = File::open(&path).unwrap(); // registered read-only
    let mut ring = Ring::create(&ring_config(), mount_point).unwrap();
    match ring.write(&file, b"world", 0) {
        Err(Error::PrepareIOFailed(errno)) => assert_eq!(errno, 13, "expected EACCES"),
        other => panic!("expected PrepareIOFailed(EACCES), got {:?}", other),
    }

    drop(file);
    fs::remove_file(&path).unwrap();
    println!("test_io_error ok");
}

// fuse_io.py test_userdata exercises Python GC keeping iov/ior userdata alive;
// not applicable in Rust where lifetimes are enforced at compile time.

fn main() {
    let test_dir = PathBuf::from(
        std::env::args()
            .nth(1)
            .expect("usage: usrbio_test_rs <test_dir>"),
    );
    let mount_point = File::extract_mount_point(&test_dir).unwrap();
    println!("test dir: {:?}, mount point: {:?}", test_dir, mount_point);

    test_read(&test_dir, &mount_point);
    test_write(&test_dir, &mount_point);
    test_io_error(&test_dir, &mount_point);
    println!("all rust usrbio tests passed");
}
