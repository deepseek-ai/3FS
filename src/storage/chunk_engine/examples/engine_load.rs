use chunk_engine::*;
use clap::Parser;
use std::path::PathBuf;

/// Load an existing chunk engine and print detailed status or error.
#[derive(Parser, Debug, Clone)]
#[command(version, about, long_about = None)]
pub struct Args {
    /// Path to the chunk engine data directory.
    pub path: PathBuf,
}

fn main() {
    let args = Args::parse();

    let config = EngineConfig {
        path: args.path,
        create: false,
        prefix_len: 4,
        use_direct_io_for_wal: false,
        use_direct_reads: false,
        max_background_jobs: 8,
        block_cache_size: 0,
        meta_cache_max_size: 0,
        ..Default::default()
    };

    match Engine::open(&config) {
        Ok(engine) => {
            println!("Engine loaded successfully.");

            let chunk_sizes = engine.count_chunk_sizes();
            let mut total_allocated: u64 = 0;
            let mut total_reserved: u64 = 0;
            let mut total_full: u64 = 0;
            let mut total_active: u64 = 0;
            let mut total_empty: u64 = 0;
            for (_, used) in &chunk_sizes {
                total_allocated += u64::from(used.allocated_size);
                total_reserved += u64::from(used.reserved_size);
                total_full += used.full_groups;
                total_active += used.active_groups;
                total_empty += used.empty_groups;
            }

            let used_bytes = total_allocated - total_reserved;
            println!(
                "  used_bytes = {} ({:.2} GiB)",
                used_bytes,
                used_bytes as f64 / (1u64 << 30) as f64
            );
            println!(
                "  allocated_bytes = {} ({:.2} GiB)",
                total_allocated,
                total_allocated as f64 / (1u64 << 30) as f64
            );
            println!(
                "  full_groups = {total_full}, active_groups = {total_active}, empty_groups = {total_empty}"
            );
            println!("  meta_cache_len = {}", engine.meta_cache_len());

            println!();
            println!("Per-size-class breakdown:");
            for (size, used) in &chunk_sizes {
                let used_bytes = u64::from(used.allocated_size) - u64::from(used.reserved_size);
                println!(
                    "  {size}: used={used_bytes} allocated={} reserved={} full={} active={} empty={}",
                    u64::from(used.allocated_size),
                    u64::from(used.reserved_size),
                    used.full_groups,
                    used.active_groups,
                    used.empty_groups,
                );
            }
        }
        Err(e) => {
            eprintln!("Failed to load engine: {e}");
            eprintln!("Error detail: {e:#?}");
            std::process::exit(1);
        }
    }
}
