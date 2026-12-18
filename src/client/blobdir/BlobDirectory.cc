#include "BlobDirectory.h"

#include <algorithm>
#include <array>
#include <folly/Math.h>
#include <folly/lang/Bits.h>

#include "client/blobdir/Internal.h"
#include "client/storage/StorageClientImpl.h"
#include "client/storage/blob/StorageClientBlobImpl.h"
#include "common/utils/MurmurHash3.h"
#include "fbs/storage/ChunkIdPrefix.h"

// The addressing side of BlobDirectory: construction, chunk id encoding/parsing and
// chain routing — pure protocol, no IO. The IO paths live in Read.cc (stat/read/list),
// Write.cc (the put path) and Remove.cc (deletion and the GC sweeps).

namespace hf3fs::blobdir {

namespace detail {

monitor::OperationRecorder &opRecorder() {
  static monitor::OperationRecorder recorder("blob_dir.op", std::nullopt, true /*recordErrorCode*/);
  return recorder;
}

}  // namespace detail

namespace {

// Full chunk id byte layout (every value below is a
// protocol constant baked into on-disk ids — never change any of them):
//
//   index : [0x04][0x01][8B dirInode BE][1B nameLen][name]      11 + nameLen
//   data i: [0x00][0x01][8B dirInode BE][16B putUuid][2B i BE]  28 fixed
//   marker: [0x04][0x01][8B dirInode BE][0x00][16B putUuid]   27 fixed
//
// Both namespaces share the isomorphic header [type][0x01][8B dirInode], so one codec
// covers them; the namespaces themselves are told apart by byte 0 alone. Within the
// index namespace, nameLen = 0 is reserved for receipts (user names cannot be empty).
// The data namespace's byte 0 must stay DataChunk (0x00): the blob
// backend derives sibling physical chunks by rewriting it. The index namespace's byte 0
// (0x04) is the first value outside StorageClientBlobImpl's ChunkType range 0x00~0x03 and
// is deliberately not a valid blob-backend id. Byte 1 = 0x01 marks the blob-dir
// sub-namespace under either type byte (files keep this byte 0x00 in their 16-byte
// layout — the reserved field of meta::ChunkId documents the reservation on its side).
//
// Prefix freedom: data ids are fixed length, so no two can be prefixes;
// the index namespace's nameLen byte pins its total id length, giving (a) no valid id is
// a prefix of another and (b) no valid id is a proper prefix or extension of an
// incrementedAsBigEndian() range endpoint: validateName() bans all-0xff names, so an
// endpoint's carry always stops inside the name field — it never rewrites nameLen or
// earlier structure bytes, the endpoint keeps the exact [header][nameLen][name] shape
// and length of the ids it bounds, and nameLen-pinned lengths leave no room for
// mutual-prefix ids around it. Receipts have the same properties: their UUID suffix
// has fixed length; incrementing an all-0xff UUID carries into nameLen = 1 with an
// all-zero suffix, below every valid one-byte name
// (NUL is forbidden), so no valid name is a prefix of that endpoint either.
// Both properties matter because byte-inverted metadata keys can change the relative
// order of an id and its extensions. A range scan can then skip keys, even for a
// range that should contain exactly one id.
// Consequently every point operation uses [id, id.incrementedAsBigEndian()) —
// never rangeEndForCurrentChunk(), which appends 0x00 and makes the id a prefix of its
// own endpoint.
constexpr char kDataChunkType = static_cast<char>(storage::ChunkIdPrefix::Data);
constexpr char kIndexChunkType = static_cast<char>(storage::ChunkIdPrefix::BlobDirIndex);
constexpr char kNamespaceByte = static_cast<char>(storage::DataChunkSubtype::BlobDir);
constexpr size_t kNsPrefixLength = 10;  // [type][namespace][8B dirInode]

// The dir inode sits at bytes [2, 10) big-endian — the same offset and byte order as the
// inode field of file chunk ids (meta::ChunkId, src/fbs/meta/Schema.h), so per-inode
// tooling can extract it with one set of offsets.
std::string nsPrefix(char type, meta::InodeId dirId) {
  std::string prefix;
  prefix.reserve(kNsPrefixLength + 1);
  prefix.push_back(type);
  prefix.push_back(kNamespaceByte);
  auto inode = folly::bit_cast<std::array<char, 8>>(folly::Endian::big64(dirId.u64()));
  prefix.append(inode.data(), inode.size());
  return prefix;
}

// All ids under `prefix` form the range [prefix, prefix + 1) in lexicographic order.
std::pair<storage::ChunkId, storage::ChunkId> prefixRange(std::string prefix) {
  storage::ChunkId begin(std::move(prefix));
  auto end = begin.incrementedAsBigEndian();
  return {std::move(begin), std::move(end)};
}

// Chain routing hash for index chunks. The function and its seed are protocol
// constants: readers recompute this hash to locate existing chunks, so changing either
// silently breaks addressing of every existing blob directory.
constexpr uint32_t kNameHashSeed = 0xB10BD1E5;

uint64_t hashName(std::string_view name) {
  uint64_t out[2];
  MurmurHash3_x64_128(name.data(), int(name.size()), kNameHashSeed, out);
  return out[0];
}

Result<flat::ChainRef> chainAt(const meta::Layout &layout, uint64_t hashValue) {
  auto chains = detail::layoutChains(layout);
  RETURN_ON_ERROR(chains);
  return flat::ChainRef(layout.tableId, layout.tableVersion, (*chains)[hashValue % chains->size()]);
}

}  // namespace

BlobDirectory::BlobDirectory(std::shared_ptr<StorageClient> storage,
                             std::shared_ptr<net::RDMABufPool> stagingPool,
                             uint32_t removeBatchSize,
                             uint32_t listBatchSize)
    : removeBatchSize_(std::max(1u, removeBatchSize)),
      listBatchSize_(std::max(1u, listBatchSize)),
      storage_(std::move(storage)),
      stagingPool_(std::move(stagingPool)),
      indexStorage_(nullptr) {
  // The blob backend can neither express InlineChunk writes nor address the 0x04 index
  // namespace (class comment): route the index namespace to its raw CR client, whose
  // lifetime storage_ covers. Data-namespace ops stay on the blob client — its logical
  // deletion and CR/EC handling must see every data chunk.
  blobStorage_ = dynamic_cast<storage::client::blob::StorageClientBlobImpl *>(storage_.get());
  if (blobStorage_ != nullptr) {
    indexStorage_ = dynamic_cast<storage::client::StorageClientImpl *>(&blobStorage_->getRawClient());
  } else {
    indexStorage_ = dynamic_cast<storage::client::StorageClientImpl *>(storage_.get());
  }
  XLOGF_IF(FATAL, indexStorage_ == nullptr, "blob directory requires a CR or blob storage client");
}

void BlobDirectory::setBatchSizes(uint32_t removeBatchSize, uint32_t listBatchSize) {
  removeBatchSize_.store(std::max(1u, removeBatchSize), std::memory_order_relaxed);
  listBatchSize_.store(std::max(1u, listBatchSize), std::memory_order_relaxed);
}

BlobDirectory::StorageClient &BlobDirectory::storageFor(const storage::ChunkId &id) const {
  const auto &data = id.data();
  return !data.empty() && data[0] == kIndexChunkType ? *indexStorage_ : *storage_;
}

bool BlobDirectory::combinedCommitEligible(uint32_t chunk0Length, uint32_t chunkSize) const {
  if (blobStorage_ != nullptr && chunk0Length == chunkSize) {
    // A full chunk 0 on the blob backend belongs to its direct-EC write path: fusing it
    // into the raw batch would demote the data to CR form and leave the EC conversion to
    // a later ec_worker rewrite. Same static gates the blob client itself applies
    // (BatchWrite.cc writeImpl); its dynamic fallbacks (mapping/divisibility/chain
    // availability) still land CR, costing only the missed fusion.
    const auto &config = blobStorage_->getConfig();
    if (config.direct_write_ec() && chunk0Length >= config.direct_wirte_ec_threshould()) {
      return false;
    }
  }
  return true;
}

Result<Void> BlobDirectory::checkDirFormat(const meta::Inode &dir) {
  if (!dir.isBlobDir()) {
    return makeError(StatusCode::kInvalidArg, fmt::format("inode {} is not a blob directory", dir.id));
  }
  const auto version = dir.asDirectory().blobDir->formatVersion;
  if (version > meta::BlobDirInfo::kCurrentFormatVersion) {
    return makeError(StatusCode::kNotSupported,
                     fmt::format("blob directory {} uses format version {}, this client supports up to {}",
                                 dir.id,
                                 version,
                                 meta::BlobDirInfo::kCurrentFormatVersion));
  }
  return Void{};
}

std::optional<meta::Layout> BlobDirectory::putDataLayout(const meta::Directory &dir) {
  if (!dir.isBlobDir() || dir.blobDir->dataLayouts.empty()) return std::nullopt;
  return dir.blobDir->dataLayouts.back();
}

Result<Void> BlobDirectory::validateName(std::string_view name) {
  // Names are raw byte strings under POSIX filename rules, the same as regular 3FS
  // directories — deliberately no charset (e.g. UTF-8) requirement, so any file a normal
  // directory accepts can be copied into a blob dir unchanged. The one carve-out is the
  // ".hf3fs_" prefix, reserved for future internal objects: a reserved namespace can
  // only be claimed before any user data exists, never afterwards.
  if (name.empty() || name.size() > kMaxNameLength) {
    return makeError(StatusCode::kInvalidArg, fmt::format("invalid blob name length {}", name.size()));
  }
  if (name.find_first_of(std::string_view("/\0", 2)) != std::string_view::npos) {
    return makeError(StatusCode::kInvalidArg, "blob name contains '/' or NUL");
  }
  if (name == "." || name == "..") {
    return makeError(StatusCode::kInvalidArg, "blob name is . or ..");
  }
  if (name.starts_with(".hf3fs_")) {
    return makeError(StatusCode::kInvalidArg, "blob name uses the reserved .hf3fs_ prefix");
  }
  // All-0xff names are the one input whose incrementedAsBigEndian() range endpoint
  // carries out of the name field into the nameLen / header structure bytes. No real
  // filename looks like this — ban it so endpoint carries provably stay inside the name
  // (where the NUL prohibition already keeps them harmless, see the encoding comment).
  if (name.find_first_not_of('\xff') == std::string_view::npos) {
    return makeError(StatusCode::kInvalidArg, "blob name is all 0xff bytes");
  }
  return Void{};
}

Result<storage::ChunkId> BlobDirectory::indexChunkId(meta::InodeId dirId, std::string_view name) {
  RETURN_ON_ERROR(validateName(name));
  auto id = nsPrefix(kIndexChunkType, dirId);
  id.reserve(kIndexIdOverhead + name.size());
  id.push_back(char(name.size()));  // nameLen pins the total length — prefix freedom
  id.append(name);
  return storage::ChunkId(std::move(id));
}

Result<storage::ChunkId> BlobDirectory::dataChunkId(meta::InodeId dirId, const Uuid &putUuid, uint32_t index) {
  if (index >= kMaxDataChunks) {
    return makeError(StatusCode::kInvalidArg, fmt::format("data chunk index {} out of range", index));
  }
  auto id = nsPrefix(kDataChunkType, dirId);
  id.reserve(kDataIdLength);
  id.append(putUuid.asStringView());
  id.push_back(char((index >> 8) & 0xff));
  id.push_back(char(index & 0xff));
  return storage::ChunkId(std::move(id));
}

Result<flat::ChainRef> BlobDirectory::indexChain(const meta::Layout &layout, std::string_view name) {
  RETURN_ON_ERROR(validateName(name));
  return chainAt(layout, hashName(name));
}

Result<flat::ChainRef> BlobDirectory::dataChain(const meta::Layout &layout,
                                                const std::optional<meta::Layout> &dataLayout,
                                                std::string_view name,
                                                const Uuid &putUuid,
                                                uint32_t index) {
  if (index >= kMaxDataChunks) {
    return makeError(StatusCode::kInvalidArg, fmt::format("data chunk index {} out of range", index));
  }
  if (index == 0 && !dataLayout) {
    // the index chunk's chain, so the put commit writes both in one atomic same-chain
    // batch
    return indexChain(layout, name);
  }
  // low 64 bits of the uuid, read little-endian (matches Uuid::from(low, high))
  const auto uuidLow = folly::Endian::little(folly::loadUnaligned<uint64_t>(putUuid.data));
  return chainAt(dataLayout ? *dataLayout : layout, uuidLow + index);
}

std::pair<storage::ChunkId, storage::ChunkId> BlobDirectory::indexRange(meta::InodeId dirId) {
  return prefixRange(nsPrefix(kIndexChunkType, dirId));
}

std::pair<storage::ChunkId, storage::ChunkId> BlobDirectory::indexNameRange(meta::InodeId dirId) {
  auto range = indexRange(dirId);
  // Receipts occupy nameLen = 0; every user name has nameLen >= 1. Keep them out of
  // listing/emptiness probes in storage, without scanning/filtering historical receipts.
  range.first = storage::ChunkId(range.first.data() + std::string(1, '\x01'));
  return range;
}

std::pair<storage::ChunkId, storage::ChunkId> BlobDirectory::dataRange(meta::InodeId dirId) {
  return prefixRange(nsPrefix(kDataChunkType, dirId));
}

storage::ChunkId BlobDirectory::commitMarkerChunkId(meta::InodeId dirId, const Uuid &putUuid) {
  auto id = nsPrefix(kIndexChunkType, dirId);
  id.push_back('\0');  // reserved nameLen = 0
  id.append(putUuid.asStringView());
  return storage::ChunkId(std::move(id));
}

std::pair<storage::ChunkId, storage::ChunkId> BlobDirectory::generationRange(meta::InodeId dirId, const Uuid &putUuid) {
  auto prefix = nsPrefix(kDataChunkType, dirId);
  prefix.append(putUuid.asStringView());
  return prefixRange(std::move(prefix));
}

std::array<std::pair<storage::ChunkId, storage::ChunkId>, 2> BlobDirectory::dirRanges(meta::InodeId dirId) {
  // Under the deleted-directory GC contract, the full index range reclaims both
  // names and receipts in the same sweep.
  return {indexRange(dirId), dataRange(dirId)};
}

/* Chain resolution against the current routing info */

Result<flat::ChainId> BlobDirectory::resolveChain(const flat::ChainRef &ref) const {
  auto routing = storage_->getMgmtdClient().getRoutingInfo();
  if (!routing || !routing->raw()) {
    return makeError(StorageClientCode::kRoutingVersionMismatch, "no routing info");
  }
  auto chainId = routing->raw()->getChainId(ref);
  if (!chainId) {
    return makeError(StorageClientCode::kRoutingVersionMismatch,
                     fmt::format("chain ref {} not found in routing info", ref));
  }
  return *chainId;
}

Result<std::vector<flat::ChainId>> BlobDirectory::allChains(const meta::Layout &layout,
                                                            std::span<const meta::Layout> more) const {
  std::vector<flat::ChainId> chainIds;
  auto add = [&](const meta::Layout &l) -> Result<Void> {
    auto chains = detail::layoutChains(l);
    RETURN_ON_ERROR(chains);
    for (auto chainIndex : *chains) {
      auto chainId = resolveChain(flat::ChainRef(l.tableId, l.tableVersion, chainIndex));
      RETURN_ON_ERROR(chainId);
      chainIds.push_back(*chainId);
    }
    return Void{};
  };
  RETURN_ON_ERROR(add(layout));
  for (const auto &l : more) {
    RETURN_ON_ERROR(add(l));
  }
  // Stripes may repeat a chain and layouts may share chains; directory-wide scans visit
  // each physical chain once. Keep the original stripe list unchanged for point addressing.
  std::sort(chainIds.begin(), chainIds.end());
  chainIds.erase(std::unique(chainIds.begin(), chainIds.end()), chainIds.end());
  return chainIds;
}

Result<std::vector<flat::ChainId>> BlobDirectory::generationChains(const meta::Layout &layout,
                                                                   const std::optional<meta::Layout> &dataLayout,
                                                                   std::string_view name,
                                                                   const Uuid &putUuid,
                                                                   uint64_t length) const {
  RETURN_ON_ERROR(validateName(name));
  const auto &data = dataLayout ? *dataLayout : layout;
  auto stripes = detail::layoutChains(data);
  RETURN_ON_ERROR(stripes);
  if (length > uint64_t(kMaxDataChunks) * data.chunkSize) {
    return makeError(StatusCode::kInvalidArg, "blob generation length exceeds the chunk index limit");
  }
  const uint64_t numChunks = folly::divCeil(length, uint64_t(data.chunkSize));
  if (numChunks == 0) {
    return std::vector<flat::ChainId>{};
  }
  // Chunks >= 1 wrap around the stripe; once they cover every slot, there is no
  // need to resolve every chunk individually. Chunk 0 has independent placement.
  if (numChunks > stripes->size()) {
    return allChains(data);
  }
  std::vector<flat::ChainId> chains;
  chains.reserve(numChunks);
  for (uint32_t i = 0; i < numChunks; ++i) {
    auto ref = dataChain(layout, dataLayout, name, putUuid, i);
    RETURN_ON_ERROR(ref);
    auto chain = resolveChain(*ref);
    RETURN_ON_ERROR(chain);
    chains.push_back(*chain);
  }
  // Chunk 0 can overlap the UUID-routed tail; stripes may also repeat a chain.
  std::sort(chains.begin(), chains.end());
  chains.erase(std::unique(chains.begin(), chains.end()), chains.end());
  return chains;
}

Result<std::pair<flat::ChainId, storage::ChunkId>> BlobDirectory::resolveIndex(meta::InodeId dirId,
                                                                               const meta::Layout &layout,
                                                                               std::string_view name) const {
  auto indexId = indexChunkId(dirId, name);
  RETURN_ON_ERROR(indexId);
  auto chainRef = indexChain(layout, name);
  RETURN_ON_ERROR(chainRef);
  auto chainId = resolveChain(*chainRef);
  RETURN_ON_ERROR(chainId);
  return std::pair<flat::ChainId, storage::ChunkId>(*chainId, std::move(*indexId));
}

Result<std::pair<flat::ChainId, storage::ChunkId>> BlobDirectory::resolveData(
    meta::InodeId dirId,
    const meta::Layout &layout,
    const std::optional<meta::Layout> &dataLayout,
    std::string_view name,
    const Uuid &putUuid,
    uint32_t index) const {
  auto chunkId = dataChunkId(dirId, putUuid, index);
  RETURN_ON_ERROR(chunkId);
  auto chainRef = dataChain(layout, dataLayout, name, putUuid, index);
  RETURN_ON_ERROR(chainRef);
  auto chainId = resolveChain(*chainRef);
  RETURN_ON_ERROR(chainId);
  return std::pair<flat::ChainId, storage::ChunkId>(*chainId, std::move(*chunkId));
}

}  // namespace hf3fs::blobdir
