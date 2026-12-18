#include "StatVersionCache.h"

#include <cstring>

#include "common/serde/Serde.h"

namespace hf3fs::meta::client {

namespace {
ValueCache::Metrics metrics("meta_client.stat_cache");
}  // namespace

StatVersionCache::StatVersionCache(size_t capacityBytes, size_t shards, ValueCache::Eviction eviction)
    : enabled_(capacityBytes > 0),
      values_(capacityBytes, shards, &metrics, eviction) {}

ValueCache::Handle StatVersionCache::inode(InodeId id) {
  if (!enabled_) return {};
  return values_.get(ValueCache::Key::inode(id));
}

Result<Inode> StatVersionCache::decode(InodeId id, const ValueCache::Entry &copy) {
  const auto value = copy.value();
  if (!value) return makeError(StatusCode::kDataCorruption, "inode copy without a value");
  Inode inode{id};
  RETURN_ON_ERROR(serde::deserialize(static_cast<InodeData &>(inode), *value));
  return inode;
}

void StatVersionCache::putInode(const Inode &inode, uint64_t version) {
  if (!enabled_) return;
  const auto key = ValueCache::Key::inode(inode.id);
  if (!version) return values_.erase(key);
  values_.put(key, version, serde::serialize(static_cast<const InodeData &>(inode)));
}

void StatVersionCache::eraseInode(InodeId id) {
  if (enabled_) values_.erase(ValueCache::Key::inode(id));
}

std::optional<StatVersionCache::Entry> StatVersionCache::entry(InodeId parent, std::string_view name) {
  if (!enabled_) return std::nullopt;
  auto copy = values_.get(ValueCache::Key::entry(parent, name));
  const auto value = copy ? copy->value() : std::nullopt;
  if (!value || value->size() != sizeof(uint64_t)) return std::nullopt;
  uint64_t id;
  std::memcpy(&id, value->data(), sizeof(id));
  return Entry{InodeId(id), copy->readVersion()};
}

void StatVersionCache::putEntry(InodeId parent, std::string_view name, InodeId id, uint64_t version) {
  if (!enabled_) return;
  const auto key = ValueCache::Key::entry(parent, name);
  if (!version) return values_.erase(key);
  const auto raw = id.u64();
  values_.put(key, version, std::string_view(reinterpret_cast<const char *>(&raw), sizeof(raw)));
}

void StatVersionCache::eraseEntry(InodeId parent, std::string_view name) {
  if (enabled_) values_.erase(ValueCache::Key::entry(parent, name));
}

}  // namespace hf3fs::meta::client
