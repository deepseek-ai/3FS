use std::{
    path::PathBuf,
    sync::{
        atomic::{AtomicU64, Ordering},
        Arc,
    },
};

use chunk_engine::*;
use clap::Parser;
use human_units::{Duration, Size};
use tokio::sync::{mpsc, RwLock};

/// Stress tool for chunk engine.
#[derive(Parser, Debug, Clone)]
#[command(version, about, long_about = None)]
pub struct Args {
    /// Path to engine.
    #[arg(value_name = "PATH")]
    pub path: PathBuf,

    /// Total number of threads.
    #[arg(long, default_value_t = 32)]
    pub threads: usize,

    /// Concurrency of writes.
    #[arg(long, default_value_t = 1)]
    pub concurrency: usize,

    /// Duration.
    #[arg(long, value_parser=clap::value_parser!(Duration), default_value = "60s")]
    pub duration: Duration,

    /// Batch size for each write.
    #[arg(short, long, default_value_t = 1)]
    pub batch_size: usize,

    /// Block size.
    #[arg(long, value_parser=clap::value_parser!(Size), default_value = "2m")]
    pub bs: Size,

    /// Whether to sync on commit.
    #[arg(long, default_value_t = false)]
    pub sync: bool,

    /// Whether to commit with lock.
    #[arg(long, default_value_t = false)]
    pub commit_with_lock: bool,

    /// Use exact size-class allocation (4KiB-aligned) instead of power-of-two rounding.
    #[arg(long, default_value_t = false)]
    pub exact: bool,
}

fn print_throughput(bytes: &Arc<AtomicU64>) {
    let bytes = bytes.clone();
    tokio::spawn(async move {
        let mut interval = tokio::time::interval(std::time::Duration::from_secs(1));
        loop {
            interval.tick().await;
            let bytes = bytes.swap(0, Ordering::AcqRel);
            if bytes >= 512 << 20 {
                println!("Throughput: {:.1}GiB/s", bytes as f64 / f64::from(1 << 30));
            } else if bytes >= 512 << 10 {
                println!("Throughput: {:.1}MiB/s", bytes as f64 / f64::from(1 << 20));
            } else if bytes >= 512 {
                println!("Throughput: {:.1}KiB/s", bytes as f64 / f64::from(1 << 10));
            } else {
                println!("Throughput: {}B/s", bytes);
            }
        }
    });
}

async fn run(args: Args) -> Result<()> {
    let engine_config = EngineConfig {
        path: args.path.clone(),
        create: true,
        prefix_len: 4,
        use_direct_io_for_wal: true,
        max_background_jobs: 16,
        ..Default::default()
    };
    let engine = Engine::open(&engine_config)?;
    engine.start_allocate_workers(2);

    let start_time = std::time::Instant::now();
    let write_bytes = Arc::new(AtomicU64::new(0));
    print_throughput(&write_bytes);

    let (chunk_sender, mut chunk_receiver) = mpsc::channel::<WritingChunk>(args.batch_size);
    let rwlock = Arc::new(RwLock::new(()));

    tokio::spawn({
        let engine = engine.clone();
        let write_bytes = write_bytes.clone();
        let rwlock = rwlock.clone();
        async move {
            while let Some(chunk) = chunk_receiver.recv().await {
                let mut chunks = vec![chunk];
                while chunks.len() < args.batch_size {
                    if let Some(chunk) = chunk_receiver.recv().await {
                        chunks.push(chunk);
                    } else {
                        break;
                    }
                }

                let mut metrics = RocksDBMetrics::default();
                let count = chunks.len();
                let _lock = if args.commit_with_lock {
                    Some(rwlock.write().await)
                } else {
                    None
                };
                engine
                    .commit_chunks(chunks, args.sync, &mut metrics)
                    .unwrap();
                write_bytes.fetch_add(args.bs.0 * count as u64, Ordering::AcqRel);
            }
        }
    });

    let mut tasks = Vec::with_capacity(args.concurrency);
    for i in 0..args.concurrency {
        let chunk_sender = chunk_sender.clone();
        let engine = engine.clone();
        let args = args.clone();
        let rwlock = rwlock.clone();
        tasks.push(tokio::spawn(async move {
            let mut j = 0;
            while start_time.elapsed() < args.duration.0 {
                let chunk_id = i as u128 * 1024 + j % 1024;
                j += 1;
                let bytes = vec![chunk_id as u8; args.bs.0 as usize];
                let chunk_id = chunk_id.to_be_bytes();
                let _lock = rwlock.read().await;
                let new_chunk = engine
                    .update_chunk(
                        &chunk_id,
                        &mut UpdateReq {
                            length: bytes.len() as _,
                            data: bytes.as_ptr() as _,
                            without_checksum: true,
                            exact_chunk_size: args.exact,
                            ..Default::default()
                        },
                    )
                    .unwrap();
                drop(_lock);
                chunk_sender.send(new_chunk).await.unwrap();
            }
        }));
    }

    for task in tasks {
        task.await.unwrap();
    }

    engine.stop_and_join();
    engine.speed_up_quit();

    Ok(())
}

fn main() -> Result<()> {
    let args = Args::parse();
    let runtime = tokio::runtime::Builder::new_multi_thread()
        .worker_threads(args.threads)
        .max_blocking_threads(args.threads)
        .enable_time()
        .build()
        .unwrap();

    runtime.block_on(run(args))
}
