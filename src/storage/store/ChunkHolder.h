#pragma once
#include <optional>

#include "chunk_engine/src/cxx.rs.h"

namespace hf3fs::storage {

class ChunkHolder {
 public:
  ChunkHolder() = default;
  ChunkHolder(const ChunkHolder &) = delete;
  ChunkHolder(ChunkHolder &&other)
      : engine_(std::exchange(other.engine_, nullptr)),
        chunk_(std::exchange(other.chunk_, nullptr)),
        writing_chunk_(std::exchange(other.writing_chunk_, nullptr)) {}

  ChunkHolder &operator=(ChunkHolder &&other) {
    if (this != std::addressof(other)) {
      reset();
      engine_ = std::exchange(other.engine_, nullptr);
      chunk_ = std::exchange(other.chunk_, nullptr);
      writing_chunk_ = std::exchange(other.writing_chunk_, nullptr);
    }
    return *this;
  }

  void set(chunk_engine::Engine *engine, const chunk_engine::Chunk *chunk) {
    reset();
    engine_ = engine;
    chunk_ = chunk;
  }

  void set(chunk_engine::Engine *engine, chunk_engine::WritingChunk *chunk) {
    reset();
    engine_ = engine;
    writing_chunk_ = chunk;
  }

  auto chunk() const {
    if (writing_chunk_) {
      return writing_chunk_->raw_chunk();
    } else {
      return chunk_;
    }
  }
  bool has_chunk() const { return chunk_ != nullptr || writing_chunk_ != nullptr; }

  // Only pointers returned by get_raw_chunk(s) own a Rust Arc. Forwarded reads
  // borrow their pointer, and WritingChunk stores its Chunk outside an Arc.
  const chunk_engine::Chunk *ownedReadChunk() const { return engine_ && !writing_chunk_ ? chunk_ : nullptr; }

  std::optional<rust::Box<chunk_engine::WeakChunk>> downgrade() const {
    if (auto *chunk = ownedReadChunk()) return engine_->downgrade_raw_chunk(chunk);
    return std::nullopt;
  }

  auto writing_chunk() { return writing_chunk_; }

  chunk_engine::WritingChunk *releaseWritingChunk() {
    if (writing_chunk_) {
      engine_ = nullptr;
    }
    return std::exchange(writing_chunk_, nullptr);
  }

  void reset() {
    if (engine_) {
      if (chunk_) {
        engine_->release_raw_chunk(chunk_);
      } else if (writing_chunk_) {
        engine_->release_writing_chunk(writing_chunk_);
      }
    }
    engine_ = nullptr;
    chunk_ = nullptr;
    writing_chunk_ = nullptr;
  }

  ~ChunkHolder() { reset(); }

 private:
  chunk_engine::Engine *engine_{};
  const chunk_engine::Chunk *chunk_{};
  chunk_engine::WritingChunk *writing_chunk_{};
};

}  // namespace hf3fs::storage
