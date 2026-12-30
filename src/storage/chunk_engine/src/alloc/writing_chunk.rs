use crate::{Bytes, Chunk, ChunkArc, ChunkMeta, FastDashMap, FastHashMap};
use std::sync::Arc;

pub struct WritingHolder {
    pub chunk: Chunk,
    pub abort: bool,
    pub is_remove: bool,
}

/// Identity of the client request that prepared a write.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct PendingRequest {
    pub client_low: u64,
    pub client_high: u64,
    pub request_id: u64,
}

impl PendingRequest {
    pub fn is_identified(&self) -> bool {
        (self.client_low != 0 || self.client_high != 0) && self.request_id != 0
    }
}

impl From<&ChunkMeta> for PendingRequest {
    fn from(meta: &ChunkMeta) -> Self {
        Self {
            client_low: meta.last_client_low,
            client_high: meta.last_client_high,
            request_id: meta.last_request_id,
        }
    }
}

pub type WritingList = FastDashMap<Bytes, FastHashMap<Bytes, WritingHolder>>;

pub struct WritingChunk {
    pub chunk_id: Bytes,
    pub chunk: Chunk,
    pub list: Arc<WritingList>,
    pub prefix_len: u32,
    pub is_remove: bool,
    pub commit_succ: bool,
}

impl WritingChunk {
    pub(crate) fn validate_owner(&self) -> crate::Result<()> {
        if crate::ChunkOwner::from_chunk_id(&self.chunk_id) != self.chunk.owner() {
            return Err(crate::Error::MetaError(format!(
                "writing chunk owner mismatch at {:?}: key {}, owner {:?}",
                self.chunk.meta().pos,
                hex::encode_upper(&self.chunk_id),
                self.chunk.owner(),
            )));
        }
        Ok(())
    }

    pub fn meta(&self) -> &ChunkMeta {
        self.chunk.meta()
    }

    pub fn set_committed(&mut self) {
        self.chunk.set_committed();
    }

    pub fn commit_succ(&mut self) {
        self.commit_succ = true;
    }
}

impl Drop for WritingChunk {
    fn drop(&mut self) {
        let prefix = &self.chunk_id[..self.prefix_len as usize];
        if let Some(mut map) = self.list.get_mut(prefix) {
            if self.commit_succ {
                map.remove(&self.chunk_id);
            } else if let Some(holder) = map.get_mut(&self.chunk_id) {
                holder.abort = true;
            }
        }
    }
}

impl From<&WritingChunk> for ChunkArc {
    fn from(chunk: &WritingChunk) -> Self {
        Arc::new(chunk.chunk.clone())
    }
}

impl std::fmt::Debug for WritingChunk {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("WritingChunk")
            .field("chunk_id", &self.chunk_id)
            .field("chunk", &self.chunk)
            .field("is_remove", &self.is_remove)
            .finish()
    }
}
