use chunk_engine::*;
use clap::Parser;
use std::{
    os::unix::fs::{FileExt, OpenOptionsExt},
    path::PathBuf,
};

#[derive(Parser, Debug, Clone)]
#[command(version, about, long_about = None)]
pub struct Args {
    /// Path to RocksDB on HDD.
    #[arg(long, value_name = "HDD PATH")]
    pub hdd_path: PathBuf,

    /// Path to SSD log file.
    #[arg(long, value_name = "SSD PATH")]
    pub ssd_path: PathBuf,

    #[arg(long, default_value_t = 1<<15, value_parser = clap::value_parser!(u64).range(1..))]
    pub key_range: u64,

    #[arg(long, default_value_t = 42)]
    pub value_len: usize,

    #[arg(long, default_value_t = false)]
    pub check: bool,

    #[arg(long, default_value_t = false)]
    pub recovery: bool,
}

fn generate_value(key: u64, epoch: u64, value_len: usize) -> Vec<u8> {
    let mut value = Vec::with_capacity(value_len);
    value.extend(&epoch.to_be_bytes());
    value.extend(&key.to_be_bytes());
    value.resize(value_len, (key + epoch) as u8);
    value
}

fn main() -> anyhow::Result<()> {
    tracing_subscriber::fmt()
        .with_max_level(tracing::Level::INFO)
        .init();

    let args = Args::parse();

    let config = EngineConfig {
        path: args.hdd_path.clone(),
        create: !args.check,
        prefix_len: 0,
        use_direct_io_for_wal: true,
        max_background_jobs: 8,
        ..Default::default()
    };

    let engine = Engine::open(&config)?;
    engine.start_allocate_workers(4);

    if args.recovery {
        engine.check_dirty_chunks_on_load(false)?;
    }

    let log_file = std::fs::OpenOptions::new()
        .create(!args.check)
        .read(true)
        .write(!args.check)
        .custom_flags(libc::O_SYNC)
        .open(&args.ssd_path)?;

    let mut buffer = create_aligned_vec(Size::from(64 << 20));
    if args.check {
        let mut buf = [0u8; std::mem::size_of::<u64>()];
        log_file.read_exact_at(&mut buf, 0)?;
        let idx = u64::from_be_bytes(buf);
        println!(
            "Log index: {}, last key: {}, last epoch: {}",
            idx,
            idx % args.key_range,
            idx / args.key_range
        );

        let start = if idx >= args.key_range {
            idx - args.key_range + 1
        } else {
            0
        };
        for i in start..=idx {
            let key = i % args.key_range;
            let epoch = i / args.key_range;
            let expected_value = generate_value(key, epoch, args.value_len);
            let chunk = engine.get(&key.to_be_bytes())?.expect("Key not found");
            let length = chunk.meta().len as usize;
            let aligned_length = length.next_multiple_of(ALIGN_SIZE.into());
            chunk.pread(&mut buffer[..aligned_length], 0, false)?;
            let value = &buffer[..length];

            if i == start {
                let another_expected_value = generate_value(key, epoch + 1, args.value_len);
                if value == another_expected_value.as_slice() {
                    continue;
                }
            }
            assert_eq!(
                value,
                expected_value.as_slice(),
                "Value mismatch for key {}",
                key
            );
        }
    } else {
        let mut opt = sfzhou_rocksdb::WriteOptions::default();
        opt.set_sync(true);

        for i in 0..u64::MAX {
            let key = i % args.key_range;
            let epoch = i / args.key_range;
            let value = generate_value(key, epoch, args.value_len);
            let checksum = crc32c::crc32c(&value);
            engine.write(&key.to_be_bytes(), &value, 0, checksum)?;

            log_file.write_all_at(&i.to_be_bytes(), 0)?;

            if i % 100000 == 0 {
                println!("Inserted {} entries.", i + 1);
            }
        }
    }

    Ok(())
}
