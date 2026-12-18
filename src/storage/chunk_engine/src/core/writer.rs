use std::sync::mpsc::{sync_channel, Receiver, SyncSender};
use std::sync::{Arc, Mutex};

use crate::{MetaStore, WriteBatch, WriteBatchIterator};

struct WriteBatchMerger<'a> {
    target: &'a mut WriteBatch,
}

impl WriteBatchIterator for WriteBatchMerger<'_> {
    fn put(&mut self, key: Box<[u8]>, value: Box<[u8]>) {
        self.target.put(&*key, &*value);
    }

    fn delete(&mut self, key: Box<[u8]>) {
        self.target.delete(&*key);
    }
}

/// Asynchronous RocksDB write batch writer backed by a single background thread.
///
/// `submit()` sends batches through a bounded channel; the background thread
/// drains and merges pending batches into a single RocksDB write for throughput.
///
/// Call `stop_and_join()` to signal the thread to flush remaining batches and exit.
/// Sending `None` through the channel is the stop signal.
pub struct BackgroundWriter {
    tx: SyncSender<Option<WriteBatch>>,
    handle: Mutex<Option<std::thread::JoinHandle<()>>>,
}

impl BackgroundWriter {
    pub fn new(meta_store: Arc<MetaStore>, capacity: usize) -> Self {
        let (tx, rx) = sync_channel::<Option<WriteBatch>>(capacity);
        let handle = std::thread::Builder::new()
            .name("bg-writer".into())
            .stack_size(8 << 20)
            .spawn(move || {
                Self::run(meta_store, rx);
            })
            .unwrap();
        Self {
            tx,
            handle: Mutex::new(Some(handle)),
        }
    }

    fn run(meta_store: Arc<MetaStore>, rx: Receiver<Option<WriteBatch>>) {
        while let Ok(msg) = rx.recv() {
            let Some(mut batch) = msg else {
                return;
            };
            let mut stopped = false;
            let mut merger = WriteBatchMerger { target: &mut batch };
            while let Ok(msg) = rx.try_recv() {
                if let Some(wb) = msg {
                    wb.iterate(&mut merger);
                } else {
                    stopped = true;
                }
            }
            if let Err(e) = meta_store.write(batch, false) {
                tracing::error!("BackgroundWriter flush error: {:?}", e);
            }
            if stopped {
                return;
            }
        }
    }

    /// Submit a write batch to the background writer.
    ///
    /// Returns `true` if the batch was enqueued without blocking,
    /// `false` if the channel was full and the caller had to wait.
    pub fn submit(&self, write_batch: WriteBatch) -> bool {
        match self.tx.try_send(Some(write_batch)) {
            Ok(()) => true,
            Err(e) => {
                let batch = match e {
                    std::sync::mpsc::TrySendError::Full(b) => b,
                    std::sync::mpsc::TrySendError::Disconnected(b) => b,
                };
                if let Err(e) = self.tx.send(batch) {
                    tracing::error!("BackgroundWriter submit error: {e}");
                }
                false
            }
        }
    }

    /// Signal the background thread to flush remaining batches and exit,
    /// then wait for it to finish.
    pub fn stop_and_join(&self) {
        let _ = self.tx.send(None);
        if let Some(handle) = self.handle.lock().unwrap().take() {
            handle.join().unwrap();
        }
    }
}

impl Drop for BackgroundWriter {
    fn drop(&mut self) {
        self.stop_and_join();
    }
}
