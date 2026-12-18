use super::super::*;

/// One metadata batch: the RocksDB `WriteBatch` plus deferred per-namespace
/// used-size deltas.
///
/// Callers build the batch through this type, so `add_used_size` never has to be
/// paired with a manual flush. `finish()` is the only way to obtain the inner
/// `WriteBatch`, which makes a forgotten flush a compile error. `len()` and
/// `size_in_bytes()` flush the pending deltas before reading so the batch
/// metrics always describe the submitted batch.
pub(crate) struct MetaBatch {
    inner: WriteBatch,
    used_size: FastHashMap<Vec<u8>, i64>,
}

impl Default for MetaBatch {
    fn default() -> Self {
        Self {
            inner: RocksDB::new_write_batch(),
            used_size: FastHashMap::default(),
        }
    }
}

impl MetaBatch {
    pub(crate) fn new() -> Self {
        Self::default()
    }

    /// Folds one used-size delta into its namespace. A namespace emits at most
    /// one merge operand when the batch is finished; a namespace whose deltas
    /// cancel out writes no operand at all.
    pub(crate) fn add_used_size(&mut self, namespace: &[u8], diff: i64) {
        // Look up before allocating so repeated positions in one namespace do
        // not allocate a key per position on the write path.
        if let Some(delta) = self.used_size.get_mut(namespace) {
            *delta += diff;
            return;
        }
        self.used_size.insert(namespace.to_vec(), diff);
    }

    pub(crate) fn put<K: AsRef<[u8]>, V: AsRef<[u8]>>(&mut self, key: K, value: V) {
        self.inner.put(key, value);
    }

    pub(crate) fn delete<K: AsRef<[u8]>>(&mut self, key: K) {
        self.inner.delete(key);
    }

    pub(crate) fn merge<K: AsRef<[u8]>, V: AsRef<[u8]>>(&mut self, key: K, value: V) {
        self.inner.merge(key, value);
    }

    /// Escape hatch for raw operations that can never touch used size
    /// (writing-chunk WAL, access timestamps, dirty markers, persist prepare).
    pub(crate) fn as_write_batch_mut(&mut self) -> &mut WriteBatch {
        &mut self.inner
    }

    pub(crate) fn len(&mut self) -> usize {
        self.flush_used_size();
        self.inner.len()
    }

    pub(crate) fn size_in_bytes(&mut self) -> usize {
        self.flush_used_size();
        self.inner.size_in_bytes()
    }

    /// Flushes pending used-size deltas and returns the RocksDB batch. This is
    /// the only way to obtain the inner batch, so a batch cannot be written
    /// without its used-size operands.
    pub(crate) fn finish(mut self) -> WriteBatch {
        self.flush_used_size();
        self.inner
    }

    fn flush_used_size(&mut self) {
        for (namespace, diff) in self.used_size.drain() {
            if diff != 0 {
                self.inner
                    .merge(MetaKey::used_size_key(&namespace), diff.to_le_bytes());
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn coalesces_same_namespace_into_one_operand() {
        let mut batch = MetaBatch::new();
        batch.add_used_size(b"load", 64);
        batch.add_used_size(b"load", 64);
        batch.add_used_size(b"load", -64);
        assert_eq!(batch.len(), 1);
        // len() already flushed the deltas; finish() must not duplicate them.
        assert_eq!(batch.finish().len(), 1);
    }

    #[test]
    fn keeps_namespaces_separate_and_skips_zero_sums() {
        let mut batch = MetaBatch::new();
        batch.add_used_size(b"aaaa", 64);
        batch.add_used_size(b"bbbb", 64);
        batch.add_used_size(b"aaaa", -64);
        assert_eq!(batch.len(), 1);
        assert_eq!(batch.finish().len(), 1);
    }

    #[test]
    fn raw_operations_are_preserved() {
        let mut batch = MetaBatch::new();
        batch.put(MetaKey::used_size_key(b"x"), 0i64.to_le_bytes());
        batch.delete(MetaKey::used_size_key(b"y"));
        assert_eq!(batch.len(), 2);
    }
}
