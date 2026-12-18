use chrono::{DateTime, FixedOffset, Timelike, Utc};
use nix::{
    dir::Dir,
    errno::Errno,
    fcntl::{AtFlags, OFlag, AT_FDCWD},
    ioctl_write_ptr,
    sys::stat::{self, Mode, SFlag},
    unistd::{
        getegid, geteuid, getgid, getuid, mkdir, setgid, setgroups, setuid, unlinkat, Gid, Uid,
        UnlinkatFlags,
    },
};
use serde::Serialize;
use std::{
    ffi::OsStr,
    fmt,
    os::fd::AsRawFd,
    path::{Path, PathBuf},
    process,
};
use structopt::StructOpt;

const UTC8: i32 = 8 * 3600;
const TIME_FORMAT: &str = "%Y%m%d_%H%M";
const NAME_MAX: usize = 255;
/// Extra seconds to prevent the cleaner from deleting a bucket before its retention period ends.
const TRASH_SLACK_SECONDS: i64 = 600;
const MIN_EXPIRE_SECONDS: u64 = 3600;
const MAX_EXPIRE_SECONDS: u64 = 30 * 24 * 3600;

// Error Handle
#[derive(Debug)]
struct Error {
    msg: String,
    errno: Option<i32>,
}

impl Error {
    pub fn new(msg: &str, errno: Option<i32>) -> Error {
        Error {
            msg: msg.to_owned(),
            errno,
        }
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        if let Some(errno) = self.errno {
            write!(
                f,
                "{}: {} (errno {})",
                self.msg,
                Errno::from_raw(errno).desc(),
                errno
            )
        } else {
            write!(f, "{}", self.msg)
        }
    }
}

type Result<T> = std::result::Result<T, Error>;

// hf3fs move ioctl
#[repr(C)]
struct Hf3fsIoctlMove {
    src_parent: u64,
    src_name: [libc::c_uchar; NAME_MAX + 1],
    dst_parent: u64,
    dst_name: [libc::c_uchar; NAME_MAX + 1],
    move_to_trash: bool,
}
ioctl_write_ptr!(hf3fs_ioctl_move, b'h', 14, Hf3fsIoctlMove);

impl Hf3fsIoctlMove {
    pub fn build(
        src_parent: u64,
        src_name: &str,
        dst_parent: u64,
        dst_name: &str,
    ) -> Result<Hf3fsIoctlMove> {
        Ok(Hf3fsIoctlMove {
            src_parent,
            src_name: convert_name(src_name)?,
            dst_parent,
            dst_name: convert_name(dst_name)?,
            move_to_trash: true,
        })
    }
}

fn convert_name(name: &str) -> Result<[libc::c_uchar; NAME_MAX + 1]> {
    if name.is_empty() || name.len() > NAME_MAX {
        return Err(Error::new(
            "Invalid file name",
            Some(Errno::ENAMETOOLONG as i32),
        ));
    }
    let mut buffer = [0; NAME_MAX + 1];
    buffer[..name.len()].copy_from_slice(name.as_bytes());
    Ok(buffer)
}

fn errno_desc(errno: Errno) -> String {
    format!(
        "{} (errno {})",
        Errno::from_raw(errno as i32).desc(),
        errno as i32
    )
}

/// Derive a readable label without hyphens, which trash_cleaner uses as field separators.
fn default_label(expire_seconds: u64) -> String {
    if expire_seconds % (24 * 3600) == 0 {
        format!("{}d", expire_seconds / (24 * 3600))
    } else if expire_seconds % 3600 == 0 {
        format!("{}h", expire_seconds / 3600)
    } else if expire_seconds % 60 == 0 {
        format!("{}m", expire_seconds / 60)
    } else {
        format!("{}s", expire_seconds)
    }
}

fn validate_user(user: &str) -> Result<()> {
    if user.is_empty()
        || user == "."
        || user == ".."
        || user.contains('/')
        || user.as_bytes().len() > NAME_MAX
    {
        return Err(Error::new("Invalid user name", None));
    }
    Ok(())
}

fn validate_label(label: &str) -> Result<()> {
    if label.is_empty()
        || label.len() > NAME_MAX - 40
        || label.contains('-')
        || !label.chars().all(|c| c.is_ascii_alphanumeric() || c == '_')
    {
        return Err(Error::new(
            "Bucket names must be 1 to 215 ASCII letters, digits or underscores",
            None,
        ));
    }
    Ok(())
}

/// Require an absolute UTF-8 path outside the trash with no `..` or oversized components.
fn validate_path(path: &Path, trash_root: &Path) -> Result<()> {
    if !path.is_absolute() {
        return Err(Error::new("Path must be absolute", None));
    }
    if path.to_str().is_none() {
        return Err(Error::new("Path must be valid UTF-8", None));
    }
    if path.file_name().is_none() || path.components().count() == 0 {
        return Err(Error::new("Invalid path", None));
    }
    let file_name = path.file_name().unwrap();
    if file_name == OsStr::new(".") || file_name == OsStr::new("..") {
        return Err(Error::new("Invalid path", None));
    }
    for comp in path.components() {
        let name = comp.as_os_str();
        if name == OsStr::new("..") {
            return Err(Error::new("Path must not contain '..'", None));
        }
        if name.len() > NAME_MAX {
            return Err(Error::new(
                "Path component is too long",
                Some(Errno::ENAMETOOLONG as i32),
            ));
        }
    }
    // This lexical check does not resolve intermediate symlinks. They can point back into
    // the trash and move an entry to another bucket under the same user permissions.
    // Restrict execution to the trusted cleanup service as described in the README.
    if path.starts_with(trash_root) {
        return Err(Error::new("Cannot move a path already in the trash", None));
    }
    Ok(())
}

/// Name buckets `<label>-<begin>-<end>` using UTC+8 timestamps with minute precision.
/// Add slack to the expiration time to allow for rounding.
fn bucket_name_at(now: &DateTime<FixedOffset>, label: &str, expire_seconds: u64) -> Result<String> {
    // Round down to a ten-minute boundary so every request in the window gets the same
    // name even when the retention period is not a whole number of minutes.
    let begin = now
        .with_minute(now.minute() / 10 * 10)
        .and_then(|t| t.with_second(0))
        .and_then(|t| t.with_nanosecond(0))
        .ok_or_else(|| Error::new("Failed to compute the trash retention window", None))?;
    let end = begin
        .checked_add_signed(chrono::TimeDelta::seconds(
            expire_seconds as i64 + TRASH_SLACK_SECONDS,
        ))
        .ok_or_else(|| Error::new("Failed to compute the trash retention window", None))?;
    let name = format!(
        "{}-{}-{}",
        label,
        begin.format(TIME_FORMAT),
        end.format(TIME_FORMAT)
    );
    if name.len() > NAME_MAX {
        return Err(Error::new("Trash directory name is too long", None));
    }
    Ok(name)
}

fn bucket_name(label: &str, expire_seconds: u64) -> Result<String> {
    let tz = FixedOffset::east_opt(UTC8).unwrap();
    let now = Utc::now().with_timezone(&tz);
    bucket_name_at(&now, label, expire_seconds)
}

/// Leave room for a timestamp on retry without splitting a UTF-8 character or exceeding NAME_MAX.
fn with_timestamp_suffix(name: &str) -> String {
    let ts = Utc::now().timestamp_micros().to_string();
    let suffix = format!(".{}", ts);
    let max_base = NAME_MAX.saturating_sub(suffix.len());
    let mut cut = name.len().min(max_base);
    while cut > 0 && !name.is_char_boundary(cut) {
        cut -= 1;
    }
    format!("{}{}", &name[..cut], suffix)
}

/// Read the UID and GID from `<trash_root>/<user>` before dropping privileges.
/// The container may lack an NSS entry for this user.
fn resolve_user(trash_root: &Path, user: &str) -> Result<(u32, u32)> {
    let user_path = trash_root.join(user);
    let st = stat::stat(&user_path).map_err(|e| {
        Error::new(
            &format!(
                "Failed to inspect user trash directory {}",
                user_path.display()
            ),
            Some(e as i32),
        )
    })?;
    let file_type = SFlag::from_bits_truncate(st.st_mode & SFlag::S_IFMT.bits());
    if file_type != SFlag::S_IFDIR {
        return Err(Error::new(
            "User trash path is not a directory",
            Some(Errno::ENOTDIR as i32),
        ));
    }
    if st.st_uid == 0 || st.st_gid == 0 {
        return Err(Error::new(
            "The root user cannot use the trash",
            Some(Errno::EPERM as i32),
        ));
    }
    Ok((st.st_uid, st.st_gid))
}

/// Drop privileges permanently. Clear supplementary groups before changing GID and UID
/// so the kernel cannot use inherited root groups during FUSE permission checks.
/// A privileged setuid to a nonzero UID changes the real, effective and saved IDs.
fn drop_privileges(uid: u32, gid: u32) -> Result<()> {
    if geteuid().as_raw() == 0 {
        // An unprivileged caller moving its own files cannot clear supplementary groups.
        setgroups(&[Gid::from_raw(gid)])
            .map_err(|_| Error::new("setgroups failed. Requires root or CAP_SETGID", None))?;
    }
    setgid(Gid::from_raw(gid))
        .map_err(|_| Error::new("setgid failed. Requires root or CAP_SETGID", None))?;
    setuid(Uid::from_raw(uid))
        .map_err(|_| Error::new("setuid failed. Requires root or CAP_SETUID", None))?;

    if uid == 0
        || gid == 0
        || getuid().as_raw() != uid
        || geteuid().as_raw() != uid
        || getgid().as_raw() != gid
        || getegid().as_raw() != gid
    {
        return Err(Error::new(
            "Failed to switch users. Refusing to move data as root",
            None,
        ));
    }
    Ok(())
}

#[derive(StructOpt, Debug)]
#[structopt(
    name = "trash_cli",
    about = "Move paths to a 3FS user's trash as that user"
)]
struct Cli {
    #[structopt(long, help = "Trash root directory, e.g. /hf3fs-example/prod/trash")]
    trash_root: PathBuf,

    #[structopt(
        long,
        help = "User name. The owner and group of <trash-root>/<user> determine the UID and GID"
    )]
    user: String,

    #[structopt(long, help = "Retention period in seconds (3600 to 2592000 inclusive)")]
    expire_seconds: u64,

    #[structopt(
        long,
        help = "Optional bucket prefix using ASCII letters, digits and underscores. Defaults to the retention period"
    )]
    name: Option<String>,

    #[structopt(
        long = "path",
        parse(from_os_str),
        help = "Absolute path to move to the trash. Repeat for multiple paths"
    )]
    paths: Vec<PathBuf>,

    #[structopt(long, help = "Preview destination paths without moving any entries")]
    debug: bool,
}

#[derive(Serialize)]
struct ItemResult {
    path: String,
    status: String,
    trash: Option<PathBuf>,
}

impl ItemResult {
    fn ok(path: &Path, trash: PathBuf) -> ItemResult {
        ItemResult {
            path: path.display().to_string(),
            status: "ok".to_string(),
            trash: Some(trash),
        }
    }

    fn fail(path: &Path, error: &Error) -> ItemResult {
        ItemResult {
            path: path.display().to_string(),
            status: error.to_string(),
            trash: None,
        }
    }
}

#[derive(Serialize)]
struct JobResult {
    status: String,
    trash_root: PathBuf,
    user: String,
    bucket: Option<String>,
    items: Vec<ItemResult>,
}

/// Split the path into a parent and a leaf. Ignoring trailing slashes lets the move
/// operate on the directory entry itself without following a final symlink.
fn parent_and_name(src: &Path) -> Result<(&Path, &str)> {
    let parent = src
        .parent()
        .ok_or_else(|| Error::new("Invalid path", None))?;
    let filename = src
        .file_name()
        .and_then(|n| n.to_str())
        .ok_or_else(|| Error::new("Invalid path", None))?;
    Ok((parent, filename))
}

/// Move one entry and return its trash path. Check the open bucket directory first
/// to avoid replacing an existing symlink or empty directory.
fn move_one_to_trash(
    bucket_path: &Path,
    bucket_dev: u64,
    bucket_ino: u64,
    bucket_dir: &Dir,
    src: &Path,
) -> Result<PathBuf> {
    let (parent, filename) = parent_and_name(src)?;

    let parent_dir = Dir::open(parent, OFlag::O_DIRECTORY | OFlag::O_RDONLY, Mode::empty())
        .map_err(|e| {
            Error::new(
                &format!("Failed to open parent directory {}", parent.display()),
                Some(e as i32),
            )
        })?;
    let parent_st = stat::fstat(&parent_dir)
        .map_err(|e| Error::new("Failed to stat parent directory", Some(e as i32)))?;
    if parent_st.st_dev != bucket_dev {
        return Err(Error::new(
            "Source and trash must be on the same filesystem",
            Some(Errno::EXDEV as i32),
        ));
    }

    // Check existence without following a final symlink. The ioctl moves the name in
    // the parent directory, even if the original path ended in a slash.
    let _ = stat::fstatat(&parent_dir, filename, AtFlags::AT_SYMLINK_NOFOLLOW)
        .map_err(|e| Error::new(&format!("Cannot access {}", src.display()), Some(e as i32)))?;

    let mut i = 0u32;
    loop {
        let dst_name = if i == 0 {
            filename.to_string()
        } else {
            with_timestamp_suffix(filename)
        };
        // Retry with a new name on any collision. Rename can silently replace a directory
        // or symlink instead of reporting EEXIST.
        if stat::fstatat(bucket_dir, dst_name.as_str(), AtFlags::AT_SYMLINK_NOFOLLOW).is_ok() {
            if i >= 10 {
                return Err(Error::new(
                    "Too many entries with the same name in the trash",
                    None,
                ));
            }
            i += 1;
            continue;
        }
        let arg = Hf3fsIoctlMove::build(parent_st.st_ino, filename, bucket_ino, &dst_name)?;
        match unsafe { hf3fs_ioctl_move(parent_dir.as_raw_fd(), &arg) } {
            Ok(_) => return Ok(bucket_path.join(&dst_name)),
            Err(errno) => {
                let retryable = [Errno::EEXIST, Errno::ENOTEMPTY, Errno::ENOTDIR];
                if !retryable.contains(&errno) || i >= 10 {
                    return Err(Error::new("Move failed", Some(errno as i32)));
                }
            }
        }
        i += 1;
    }
}

fn job_error(trash_root: &Path, user: &str, msg: String) -> JobResult {
    JobResult {
        status: msg,
        trash_root: trash_root.to_path_buf(),
        user: user.to_owned(),
        bucket: None,
        items: vec![],
    }
}

fn execute(cli: &Cli) -> JobResult {
    let trash_root = cli.trash_root.clone();
    let user = cli.user.clone();

    if !trash_root.is_absolute() {
        return job_error(
            &trash_root,
            &user,
            "--trash-root must be an absolute path".to_string(),
        );
    }
    if let Err(e) = validate_user(&user) {
        return job_error(&trash_root, &user, e.to_string());
    }
    if !(MIN_EXPIRE_SECONDS..=MAX_EXPIRE_SECONDS).contains(&cli.expire_seconds) {
        return job_error(
            &trash_root,
            &user,
            format!(
                "--expire-seconds must be between {} and {} inclusive",
                MIN_EXPIRE_SECONDS, MAX_EXPIRE_SECONDS
            ),
        );
    }
    let label = match &cli.name {
        Some(name) => {
            if let Err(e) = validate_label(name) {
                return job_error(&trash_root, &user, e.to_string());
            }
            name.clone()
        }
        None => default_label(cli.expire_seconds),
    };
    if cli.paths.is_empty() {
        return job_error(
            &trash_root,
            &user,
            "Specify at least one --path".to_string(),
        );
    }
    for path in &cli.paths {
        if let Err(e) = validate_path(path, &trash_root) {
            return job_error(&trash_root, &user, e.to_string());
        }
    }

    let bucket = match bucket_name(&label, cli.expire_seconds) {
        Ok(b) => b,
        Err(e) => return job_error(&trash_root, &user, e.to_string()),
    };
    let (uid, gid) = match resolve_user(&trash_root, &user) {
        Ok(v) => v,
        Err(e) => return job_error(&trash_root, &user, e.to_string()),
    };
    let bucket_path = trash_root.join(&user).join(&bucket);

    if cli.debug {
        let items = cli
            .paths
            .iter()
            .map(|p| ItemResult {
                path: p.display().to_string(),
                status: "ok".to_string(),
                trash: p.file_name().map(|f| bucket_path.join(f)),
            })
            .collect();
        return JobResult {
            status: "ok".to_owned(),
            trash_root,
            user,
            bucket: Some(bucket),
            items,
        };
    }

    if let Err(e) = drop_privileges(uid, gid) {
        return job_error(&trash_root, &user, e.to_string());
    }

    // Create or open the bucket as the target user.
    let created = match mkdir(&bucket_path, Mode::from_bits_truncate(0o755)) {
        Ok(()) => true,
        Err(Errno::EEXIST) => false,
        Err(e) => {
            return job_error(
                &trash_root,
                &user,
                format!(
                    "Failed to create trash bucket {}: {}",
                    bucket_path.display(),
                    errno_desc(e)
                ),
            );
        }
    };
    let bucket_dir = match Dir::open(
        &bucket_path,
        OFlag::O_DIRECTORY | OFlag::O_RDONLY,
        Mode::empty(),
    ) {
        Ok(d) => d,
        Err(e) => {
            return job_error(
                &trash_root,
                &user,
                format!(
                    "Failed to open trash bucket {}: {}",
                    bucket_path.display(),
                    errno_desc(e)
                ),
            );
        }
    };
    let bucket_st = match stat::fstat(&bucket_dir) {
        Ok(st) => st,
        Err(e) => {
            return job_error(
                &trash_root,
                &user,
                format!(
                    "Failed to stat trash bucket {}: {}",
                    bucket_path.display(),
                    errno_desc(e)
                ),
            );
        }
    };

    let mut items = Vec::with_capacity(cli.paths.len());
    for path in &cli.paths {
        let result = move_one_to_trash(
            &bucket_path,
            bucket_st.st_dev,
            bucket_st.st_ino,
            &bucket_dir,
            path,
        );
        match result {
            Ok(trash) => items.push(ItemResult::ok(path, trash)),
            Err(e) => items.push(ItemResult::fail(path, &e)),
        }
    }
    drop(bucket_dir);

    // Only remove an empty bucket created by this process. Concurrent callers may share
    // the same bucket. Ignore rmdir failures if it is in use. If removal wins the race,
    // the other caller can retry its failed move without data loss.
    if created {
        let _ = unlinkat(AT_FDCWD, &bucket_path, UnlinkatFlags::RemoveDir);
    }

    JobResult {
        status: "ok".to_owned(),
        trash_root,
        user,
        bucket: Some(bucket),
        items,
    }
}

fn main() {
    let cli = Cli::from_args();
    let result = execute(&cli);
    println!("{}", serde_json::to_string_pretty(&result).unwrap());
    if result.status != "ok" {
        process::exit(1);
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use chrono::TimeZone;

    fn utc8() -> FixedOffset {
        FixedOffset::east_opt(UTC8).unwrap()
    }

    fn now_fixed(h: u32, m: u32, s: u32) -> DateTime<FixedOffset> {
        let naive = chrono::NaiveDate::from_ymd_opt(2026, 9, 3)
            .unwrap()
            .and_hms_opt(h, m, s)
            .unwrap();
        utc8().from_local_datetime(&naive).single().unwrap()
    }

    #[test]
    fn test_default_label() {
        assert_eq!(default_label(3600), "1h");
        assert_eq!(default_label(7200), "2h");
        assert_eq!(default_label(86400), "1d");
        assert_eq!(default_label(30 * 24 * 3600), "30d");
        assert_eq!(default_label(3660), "61m");
        assert_eq!(default_label(3661), "3661s");
        for label in [
            default_label(3600),
            default_label(7200),
            default_label(3661),
        ] {
            assert!(!label.contains('-'));
        }
    }

    #[test]
    fn test_bucket_name_same_window_deterministic() {
        // Names must match for different seconds in the same ten-minute window.
        let a = bucket_name_at(&now_fixed(14, 37, 59), "x", 3661).unwrap();
        let b = bucket_name_at(&now_fixed(14, 38, 0), "x", 3661).unwrap();
        assert_eq!(a, b);
        let c = bucket_name_at(&now_fixed(14, 41, 0), "x", 3661).unwrap();
        assert_ne!(a, c); // Different windows produce different names.
    }

    #[test]
    fn test_bucket_name() {
        let name = bucket_name_at(&now_fixed(14, 37, 22), "2h", 7200).unwrap();
        // begin = 14:30, end = begin + 7200 + 600 = 16:40
        assert_eq!(name, "2h-20260903_1430-20260903_1640");
        assert_eq!(name.split('-').count(), 3);
        assert!(name.len() <= NAME_MAX);
    }

    #[test]
    fn test_validate_path() {
        let trash = PathBuf::from("/hf3fs-example/prod/trash");
        assert!(validate_path(Path::new("/hf3fs-example/prod/exp/data"), &trash).is_ok());
        assert!(validate_path(Path::new("relative/path"), &trash).is_err());
        assert!(validate_path(Path::new("/hf3fs-example/prod/trash/x"), &trash).is_err());
        assert!(validate_path(Path::new("/hf3fs-example/prod/trash"), &trash).is_err());
        assert!(validate_path(Path::new("/a/../b"), &trash).is_err());
        assert!(validate_path(Path::new("/"), &trash).is_err());
    }

    #[test]
    fn test_validate_user() {
        assert!(validate_user("alice").is_ok());
        assert!(validate_user("cli-user-a").is_ok());
        assert!(validate_user("a/b").is_err());
        assert!(validate_user("..").is_err());
        assert!(validate_user("").is_err());
    }

    #[test]
    fn test_trailing_slash_leaf_same() {
        // Trailing slashes must not change the parent or leaf used by the move.
        let cases = [
            ("/a/b/symlink", "/a/b", "symlink"),
            ("/a/b/symlink/", "/a/b", "symlink"),
            ("/a/b/realdir/", "/a/b", "realdir"),
            ("/a/b/", "/a", "b"),
        ];
        for (path, parent, name) in cases {
            let (p, n) = parent_and_name(Path::new(path)).unwrap();
            assert_eq!(p, Path::new(parent), "parent of {path}");
            assert_eq!(n, name, "leaf of {path}");
        }
        // The same rule applies to symlinks.
        let (p1, n1) = parent_and_name(Path::new("/a/b/symlink")).unwrap();
        let (p2, n2) = parent_and_name(Path::new("/a/b/symlink/")).unwrap();
        assert_eq!((p1, n1), (p2, n2));
    }

    #[test]
    fn test_validate_path_trailing_slash() {
        let trash = PathBuf::from("/trash");
        assert!(validate_path(Path::new("/a/b/symlink/"), &trash).is_ok());
        assert!(validate_path(Path::new("/a/b/realdir/"), &trash).is_ok());
        // Reject `.` and `..` as leaf names.
        assert!(validate_path(Path::new("/a/b/.."), &trash).is_err());
    }

    #[test]
    fn test_timestamp_suffix_len() {
        let name = "x".repeat(250);
        let suffixed = with_timestamp_suffix(&name);
        assert!(suffixed.len() <= NAME_MAX);
        assert!(!suffixed.starts_with('.'));
        assert!(suffixed.starts_with("x"));
    }
}
