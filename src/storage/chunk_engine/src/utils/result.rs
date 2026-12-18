#[derive(Debug, PartialEq, Clone)]
pub enum Error {
    IoError(String),
    RocksDBError(String),
    MetaError(String),
    InvalidArg(String),
    SerializationError(String),
    ChecksumMismatch(String),
    ChainVersionMismatch(String),
    ChunkETagMismatch(String),
    ChunkAlreadyExists,
    ChunkAccessTimestampMismatch(String),
    ChunkCommittedUpdate(String),
    ChunkMissingUpdate(String),
    Interrupted(String),
    NoSpace,
}

// Machine-readable origin for checksum mismatches returned by an update.  The
// numeric values are part of the internal Rust/CXX bridge contract; the public
// storage status remains ChecksumMismatch (4080) for both origins.
#[repr(u8)]
#[derive(Debug, Default, PartialEq, Eq, Clone, Copy)]
pub enum ChecksumMismatchSource {
    #[default]
    Unknown = 0,
    IncomingWrite = 1,
    StoredDataRead = 2,
}

// Origin of an I/O error raised while servicing an update.  Update operations
// are write-oriented by default; the read variant identifies failures while
// preserving old data for copy-on-write or truncate.
#[repr(u8)]
#[derive(Debug, Default, PartialEq, Eq, Clone, Copy)]
pub enum UpdateIoErrorSource {
    #[default]
    Unknown = 0,
    Write = 1,
    StoredDataRead = 2,
}

// Coarse error category exported through the Rust/CXX bridge for APIs whose
// legacy contract otherwise contains only a formatted error string.
#[repr(u8)]
#[derive(Debug, Default, PartialEq, Eq, Clone, Copy)]
pub enum ErrorKind {
    #[default]
    Other = 0,
    Io = 1,
    RocksDB = 2,
    ChecksumMismatch = 3,
}

pub type Result<T> = std::result::Result<T, Error>;

impl Error {
    pub fn kind(&self) -> ErrorKind {
        match self {
            Self::IoError(_) => ErrorKind::Io,
            Self::RocksDBError(_) => ErrorKind::RocksDB,
            Self::ChecksumMismatch(_) => ErrorKind::ChecksumMismatch,
            _ => ErrorKind::Other,
        }
    }

    pub fn with_errno(msg: &str) -> Self {
        Self::IoError(format!("{}: {:?}", msg, std::io::Error::last_os_error()))
    }

    pub fn chunk_io_error(chunk_id: &[u8], msg: &str, e: std::io::Error) -> Self {
        Self::IoError(format!(
            "chunk {} {}: {:?}",
            hex::encode_upper(chunk_id),
            msg,
            e.to_string()
        ))
    }

    pub fn deserialize_err(
        type_name: &str,
        context: &str,
        bytes: &[u8],
        err: derse::Error,
    ) -> Self {
        let bytes_display = if bytes.len() <= 64 {
            hex::encode_upper(bytes)
        } else {
            format!(
                "{}... ({} bytes total)",
                hex::encode_upper(&bytes[..64]),
                bytes.len()
            )
        };
        Self::SerializationError(format!(
            "failed to deserialize {} in {}: {}. bytes={}",
            type_name, context, err, bytes_display
        ))
    }

    pub fn serialize_err(type_name: &str, context: &str, err: derse::Error) -> Self {
        Self::SerializationError(format!(
            "failed to serialize {} in {}: {}",
            type_name, context, err
        ))
    }
}

impl std::error::Error for Error {}

impl std::fmt::Display for Error {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        std::fmt::Debug::fmt(self, f)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_error_kind() {
        assert_eq!(Error::IoError("io".into()).kind(), ErrorKind::Io);
        assert_eq!(
            Error::RocksDBError("rocksdb".into()).kind(),
            ErrorKind::RocksDB
        );
        assert_eq!(
            Error::ChecksumMismatch("checksum".into()).kind(),
            ErrorKind::ChecksumMismatch
        );
        assert_eq!(Error::InvalidArg("arg".into()).kind(), ErrorKind::Other);
    }

    #[test]
    fn test_error_display() {
        let error = Error::InvalidArg("invalid pos".into());
        assert_eq!(error.to_string(), r#"InvalidArg("invalid pos")"#);

        let _ = Error::with_errno("dummy error");
        let _ = Error::chunk_io_error(
            b"chunk1",
            "read failed",
            std::io::Error::other("disk error"),
        );
    }
}
