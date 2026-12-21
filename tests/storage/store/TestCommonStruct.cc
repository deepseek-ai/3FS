#include <folly/json.h>
#include <initializer_list>
#include <limits>
#include <parquet/schema.h>
#include <utility>
#include <vector>

#include "analytics/SerdeObjectReader.h"
#include "analytics/SerdeObjectWriter.h"
#include "analytics/SerdeSchemaBuilder.h"
#include "common/serde/Serde.h"
#include "common/utils/Reflection.h"
#include "fbs/meta/Schema.h"
#include "fbs/storage/Common.h"
#include "fbs/storage/Service.h"
#include "storage/update/UpdateJob.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::storage::test {
namespace {

struct LegacyBatchReadReq {
  SERDE_STRUCT_FIELD(payloads, std::vector<ReadIO>{});
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  SERDE_STRUCT_FIELD(retryCount, uint32_t{});
  SERDE_STRUCT_FIELD(userInfo, flat::UserInfo{});
  SERDE_STRUCT_FIELD(featureFlags, uint32_t{});
  SERDE_STRUCT_FIELD(checksumType, ChecksumType{});
  SERDE_STRUCT_FIELD(debugFlags, DebugFlags{});
};

struct LegacyBatchReadRsp {
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  SERDE_STRUCT_FIELD(results, std::vector<IOResult>{});
  SERDE_STRUCT_FIELD(inlinebuf, UInt8Vector{});
};

struct LegacyUpdateRsp {
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  SERDE_STRUCT_FIELD(result, IOResult{});
};

struct LegacyUpdateReq {
  SERDE_STRUCT_FIELD(payload, UpdateIO{});
  SERDE_STRUCT_FIELD(options, UpdateOptions{});
  SERDE_STRUCT_FIELD(tag, MessageTag{});
  SERDE_STRUCT_FIELD(retryCount, uint32_t{});
  SERDE_STRUCT_FIELD(userInfo, flat::UserInfo{});
  SERDE_STRUCT_FIELD(featureFlags, uint32_t{});
  SERDE_STRUCT_FIELD(debugFlags, DebugFlags{});
};

struct LegacyUInt8Vector {
  SERDE_STRUCT_FIELD(data, std::vector<uint8_t>{});
};

struct LegacyChunkEngineUsagePerDisk {
  SERDE_STRUCT_FIELD(diskIndex, uint32_t{});
  SERDE_STRUCT_FIELD(diskPath, std::string{});
  SERDE_STRUCT_FIELD(usageBySize, std::vector<ChunkEngineUsageBySize>{});
};

TEST(TestCommonStruct, UpdateJobCopiesOnlyRequestedNode) {
  UpdateIO expected;
  expected.offset = 13;
  expected.length = 3;
  expected.chunkSize = 4096;
  expected.key = {{ChainId{7}, ChainVer{11}}, ChunkId{17, 19}};
  net::RDMARemoteBuf::Keys keys;
  ASSERT_TRUE(keys.insert(2, 0x1234));
  expected.rdmabuf = net::RDMARemoteBuf{0x1000, expected.length, keys};
  expected.updateVer = ChunkVer{23};
  expected.updateType = UpdateType::WRITE;
  expected.checksum = {ChecksumType::CRC32C, 29};
  expected.inlinebuf.data = {0x31, 0x00, 0xff};
  expected.expectedTag = "expected-tag-with-owned-storage";
  expected.desiredTag = "desired-tag-with-owned-storage";
  expected.flags = UpdateFlags::FromBlobClient | UpdateFlags::TagMatchOrCreate;
  expected.tag = UpdateIOTag{RequestId{37}, {ChannelId{41}, ChannelSeqNum{43}}};
  expected.maxAccessTimestamp = 47;
  expected.accessTimestamp = AccessTimestamp{53};

  auto source = expected;
  source.next = std::make_unique<UpdateIO>(expected);
  source.next->next = std::make_unique<UpdateIO>(expected);
  const auto sourceBytes = serde::serialize(source);
  ServiceRequestContext requestCtx;
  CommitContext commitCtx;
  UpdateOptions options;
  options.fromClient = true;

  LIST_FOREACH(node, source) {
    UpdateJob job(requestCtx, *node, commitCtx, options, nullptr);
    ASSERT_FALSE(job.updateIO().next);
    ASSERT_EQ(serde::serialize(job.updateIO()), serde::serialize(expected));
    EXPECT_EQ(job.type(), UpdateType::WRITE);
    EXPECT_EQ(job.commitChainVer(), expected.key.vChainId.chainVer);
    EXPECT_TRUE(job.options().fromClient);
    EXPECT_EQ(&job.requestCtx(), &requestCtx);
    EXPECT_EQ(&job.commitCtx(), &commitCtx);

    job.updateIO().inlinebuf.data[0] = 0;
    job.updateIO().expectedTag.inner[0] = '!';
    job.updateIO().desiredTag.inner[0] = '!';
    EXPECT_EQ(serde::serialize(source), sourceBytes);
  }
}

TEST(TestCommonStruct, CopyResultExceptNextPreservesFieldsAndExistingLink) {
  IOResult expected;
  expected.lengthInfo = makeError(StorageClientCode::kChunkNotFound, "missing chunk with detailed context");
  expected.commitVer = ChunkVer{3};
  expected.updateVer = ChunkVer{5};
  expected.checksum = {ChecksumType::CRC32C, 7};
  expected.commitChainVer = ChainVer{11};
  expected.allocatedBuf.data = {0x13, 0x00, 0xff};
  expected.etag = "result-etag-with-owned-storage";
  expected.chunkTotalLen = 17;
  expected.timestamp = UtcTime::fromMicroseconds(19);
  expected.accessCount = 23;
  expected.accessTimestamp = AccessTimestamp{29};

  for (bool success : {false, true}) {
    if (success) expected.lengthInfo = uint32_t{3};
    auto source = expected;
    source.next = std::make_unique<IOResult>();
    source.next->lengthInfo = uint32_t{0};
    source.next->etag = "following-result";
    const auto sourceBytes = serde::serialize(source);

    IOResult copied;
    copyExceptNext(copied, source);
    ASSERT_FALSE(copied.next);
    ASSERT_EQ(serde::serialize(copied), serde::serialize(expected));

    copied.next = std::make_unique<IOResult>();
    copied.next->lengthInfo = uint32_t{0};
    copied.next->etag = "existing-destination-link";
    auto *existingNext = copied.next.get();
    copyExceptNext(copied, source);
    ASSERT_EQ(copied.next.get(), existingNext);
    EXPECT_EQ(copied.next->etag.inner, "existing-destination-link");

    copied.allocatedBuf.data[0] = 0;
    copied.etag.inner[0] = '!';
    EXPECT_EQ(serde::serialize(source), sourceBytes);
  }
}

struct CopyCountedValue {
  inline static size_t copies = 0;
  size_t value = 0;

  CopyCountedValue() = default;
  CopyCountedValue(const CopyCountedValue &other)
      : value(other.value) {
    ++copies;
  }
  CopyCountedValue &operator=(const CopyCountedValue &other) {
    value = other.value;
    ++copies;
    return *this;
  }
  CopyCountedValue(CopyCountedValue &&) = default;
  CopyCountedValue &operator=(CopyCountedValue &&) = default;
};

struct CopyCountedNode {
  SERDE_STRUCT_FIELD(value, CopyCountedValue{});
  SERDE_STRUCT_FIELD(next, CopyablePtr<CopyCountedNode>{});
};

TEST(TestCommonStruct, CopyBatchNodesDoesNotCopyRemainingSuffixes) {
  for (size_t count : {1, 8, 64}) {
    CopyCountedNode source;
    auto *tail = &source;
    for (size_t i = 1; i < count; ++i) {
      tail->next = std::make_unique<CopyCountedNode>();
      tail = tail->next.get();
      tail->value.value = i;
    }

    CopyCountedValue::copies = 0;
    size_t index = 0;
    LIST_FOREACH(node, source) {
      CopyCountedNode copied;
      copyExceptNext(copied, *node);
      ASSERT_FALSE(copied.next);
      EXPECT_EQ(copied.value.value, index++);
    }
    EXPECT_EQ(index, count);
    // Copying an entire node and then resetting next would look correct, but would
    // copy count * (count + 1) / 2 values instead of one value per operation.
    EXPECT_EQ(CopyCountedValue::copies, count);
    EXPECT_EQ(list_length(source), count);
  }
}

TEST(TestCommonStruct, ChunkEngineUsageDiskErrorTrailingField) {
  LegacyChunkEngineUsagePerDisk legacy;
  legacy.diskIndex = 3;
  legacy.diskPath = "/data3";
  legacy.usageBySize.push_back(ChunkEngineUsageBySize{.chunkSize = 128_KB, .positionCount = 5});

  ChunkEngineUsagePerDisk decoded;
  ASSERT_OK(serde::deserialize(decoded, serde::serialize(legacy)));
  EXPECT_EQ(decoded.diskIndex, legacy.diskIndex);
  EXPECT_EQ(decoded.diskPath, legacy.diskPath);
  EXPECT_EQ(serde::serialize(decoded.usageBySize), serde::serialize(legacy.usageBySize));
  EXPECT_FALSE(decoded.diskError);

  decoded.diskError = true;
  ChunkEngineUsagePerDisk roundTrip;
  ASSERT_OK(serde::deserialize(roundTrip, serde::serialize(decoded)));
  EXPECT_TRUE(roundTrip.diskError);
  EXPECT_EQ(serde::serialize(roundTrip), serde::serialize(decoded));

  LegacyChunkEngineUsagePerDisk decodedLegacy;
  ASSERT_OK(serde::deserialize(decodedLegacy, serde::serialize(decoded)));
  EXPECT_EQ(serde::serialize(decodedLegacy), serde::serialize(legacy));
}

TEST(TestCommonStruct, UInt8VectorSerde) {
  UInt8Vector value;
  value.data = {0x00, 0x01, 0x7f, 0x80, 0xfe, 0xff};

  LegacyUInt8Vector legacy;
  legacy.data = value.data;
  ASSERT_EQ(serde::serialize(value), serde::serialize(legacy));
  ASSERT_EQ(serde::serializeLength(value), serde::serialize(value).size());

  UInt8Vector decoded;
  ASSERT_OK(serde::deserialize(decoded, serde::serialize(value)));
  ASSERT_EQ(decoded, value);

  UInt8Vector empty;
  ASSERT_OK(serde::deserialize(decoded, serde::serialize(empty)));
  ASSERT_EQ(decoded, empty);
}

TEST(TestCommonStruct, RpcJsonByteStrings) {
  auto check = [](const auto &bytes, std::string_view summary, std::string_view emptySummary) {
    constexpr auto rpc = serde::JsonMode::Rpc;
    using T = std::decay_t<decltype(bytes)>;
    EXPECT_EQ(serde::toJsonString(bytes), summary);
    EXPECT_EQ(serde::toJsonString(bytes, rpc), R"("+/8AgA==")");

    T decoded;
    ASSERT_OK(serde::fromJsonString(decoded, R"("+/8AgA==")", rpc));
    EXPECT_EQ(decoded, bytes);
    for (const auto invalid : {R"("!!!!")", R"("AQ=")", R"("A=AA")"}) {
      SCOPED_TRACE(invalid);
      ASSERT_ERROR(serde::fromJsonString(decoded, invalid, rpc), StatusCode::kSerdeInvalidJson);
      EXPECT_EQ(decoded, bytes);
    }
    ASSERT_ERROR(serde::fromJsonString(decoded, "[1,2]", rpc), StatusCode::kSerdeNotString);

    ASSERT_OK(serde::fromJsonString(decoded, R"("")", rpc));
    EXPECT_EQ(decoded, T{});
    EXPECT_EQ(serde::toJsonString(decoded, rpc), R"("")");
    EXPECT_EQ(serde::toJsonString(decoded), emptySummary);
  };

  UInt8Vector buffer;
  buffer.data = {0xfb, 0xff, 0x00, 0x80};
  check(buffer, "\"std::vector<uint8_t>(4)\"", "\"std::vector<uint8_t>(0)\"");
  check(InlineData{"\xfb\xff\x00\x80", 4}, "\"data(4)\"", R"("none")");
}

TEST(TestCommonStruct, RpcJsonNestedByteStrings) {
  constexpr auto rpc = serde::JsonMode::Rpc;
  WriteReq request;
  ASSERT_OK(serde::fromJsonString(request, R"({"payload":{"inlinebuf":"AP8="}})", rpc));
  EXPECT_EQ(request.payload.inlinebuf.data, (std::vector<uint8_t>{0x00, 0xff}));
  auto requestJson = folly::parseJson(serde::toJsonString(request, rpc));
  EXPECT_EQ(requestJson["payload"]["inlinebuf"].getString(), "AP8=");
  auto requestLog = folly::parseJson(fmt::format("{}", request));
  EXPECT_EQ(requestLog["payload"]["inlinebuf"].getString(), "std::vector<uint8_t>(2)");

  Result<GetAllChunkMetadataRsp> response = GetAllChunkMetadataRsp{};
  response->chunkMetaVec.emplace_back().inlineData = InlineData{"\0\xff", 2};
  auto responseJson = folly::parseJson(serde::toJsonString(response, rpc));
  EXPECT_EQ(responseJson["value"]["chunkMetaVec"][0]["inlineData"].getString(), "AP8=");
  GetAllChunkMetadataRsp decoded;
  ASSERT_OK(serde::fromJsonString(decoded, folly::toJson(responseJson["value"]), rpc));
  ASSERT_EQ(decoded.chunkMetaVec.size(), 1u);
  EXPECT_EQ(decoded.chunkMetaVec[0].inlineData, response->chunkMetaVec[0].inlineData);
  auto responseLog = folly::parseJson(fmt::format("{}", *response));
  EXPECT_EQ(responseLog["chunkMetaVec"][0]["inlineData"].getString(), "data(2)");
}

TEST(TestCommonStruct, BatchReadRDMAPullTrailingFields) {
  LegacyBatchReadReq oldReq;
  oldReq.payloads.emplace_back();
  BatchReadReq newReq;
  ASSERT_OK(serde::deserialize(newReq, serde::serialize(oldReq)));
  ASSERT_EQ(newReq.payloads.size(), 1);
  ASSERT_FALSE(newReq.rdmaPull.valid());

  newReq.rdmaPull = net::RDMAPullRequest{Uuid::random(), 4096, 1_MB, true};
  LegacyBatchReadReq decodedOldReq;
  ASSERT_OK(serde::deserialize(decodedOldReq, serde::serialize(newReq)));
  ASSERT_EQ(decodedOldReq.payloads.size(), 1);

  LegacyBatchReadRsp oldRsp;
  oldRsp.results.emplace_back();
  BatchReadRsp newRsp;
  ASSERT_OK(serde::deserialize(newRsp, serde::serialize(oldRsp)));
  ASSERT_EQ(newRsp.results.size(), 1);
  ASSERT_FALSE(newRsp.rdmaPull.valid());
}

TEST(TestCommonStruct, UpdateChainRoutingWireCompatibility) {
  ChainRouting routing{{ChainId{3}, ChainVer{8}}, {}};
  for (auto [targetId, state] : {std::pair{301, flat::PublicTargetState::SERVING},
                                 std::pair{302, flat::PublicTargetState::SYNCING},
                                 std::pair{303, flat::PublicTargetState::OFFLINE}}) {
    auto &member = routing.targets.emplace_back();
    member.targetId = TargetId{static_cast<uint64_t>(targetId)};
    member.publicState = state;
  }
  ChainRouting decodedRouting;
  ASSERT_OK(serde::deserialize(decodedRouting, serde::serialize(routing)));
  EXPECT_EQ(decodedRouting, routing);

  UpdateIO batch;
  batch.next = std::make_unique<UpdateIO>();
  Result<UpdateRsp> rsp = UpdateRsp{};
  rsp->tag.requestId = RequestId{11};
  rsp->result =
      list_make_error(batch, makeError(StorageClientCode::kRoutingVersionMismatch, "receiver has a newer chain"));
  const auto published = std::make_shared<const ChainRouting>(routing);
  rsp->chainRouting = published;
  EXPECT_EQ(serde::serialize(published), serde::serialize(std::make_shared<ChainRouting>(routing)));
  const auto bytes = serde::serialize(rsp);

  Result<UpdateRsp> decoded = UpdateRsp{};
  ASSERT_OK(serde::deserialize(decoded, bytes));
  ASSERT_OK(decoded);
  ASSERT_TRUE(decoded->chainRouting);
  EXPECT_EQ(*decoded->chainRouting, routing);

  // A legacy predecessor validates the batch length and reads each per-operation error.
  Result<LegacyUpdateRsp> legacy = LegacyUpdateRsp{};
  ASSERT_OK(serde::deserialize(legacy, bytes));
  ASSERT_OK(legacy);
  EXPECT_EQ(legacy->tag.requestId, rsp->tag.requestId);
  ASSERT_EQ(list_length(legacy->result), list_length(batch));
  LIST_FOREACH(item, legacy->result) { ASSERT_ERROR(item->lengthInfo, StorageClientCode::kRoutingVersionMismatch); }

  Result<UpdateRsp> fromLegacy = UpdateRsp{};
  ASSERT_OK(serde::deserialize(fromLegacy, serde::serialize(legacy)));
  ASSERT_OK(fromLegacy);
  EXPECT_FALSE(fromLegacy->chainRouting);
  EXPECT_EQ(serde::serialize(fromLegacy->result), serde::serialize(rsp->result));

  legacy = makeError(StorageClientCode::kRoutingVersionMismatch);
  ASSERT_OK(serde::deserialize(fromLegacy, serde::serialize(legacy)));
  ASSERT_ERROR(fromLegacy, StorageClientCode::kRoutingVersionMismatch);

  // A legacy successor ignores the chain routing on a forwarded update.
  UpdateReq req;
  req.tag.requestId = RequestId{12};
  req.payload.key.vChainId = routing.vChainId;
  req.payload.next = std::make_unique<UpdateIO>();
  req.retryCount = 2;
  req.debugFlags.numOfInjectPtsBeforeFail = 7;
  const auto plain = serde::serialize(req);
  req.chainRouting = published;
  const auto carrying = serde::serialize(req);
  EXPECT_GT(carrying.size(), plain.size());

  LegacyUpdateReq legacyReq;
  ASSERT_OK(serde::deserialize(legacyReq, carrying));
  EXPECT_EQ(legacyReq.tag.requestId, req.tag.requestId);
  EXPECT_EQ(legacyReq.retryCount, req.retryCount);
  EXPECT_EQ(legacyReq.debugFlags.numOfInjectPtsBeforeFail, 7);
  EXPECT_EQ(list_length(legacyReq.payload), 2);

  UpdateReq decodedReq;
  const auto previous = std::make_shared<const ChainRouting>();
  decodedReq.chainRouting = previous;
  ASSERT_OK(serde::deserialize(decodedReq, carrying));
  ASSERT_TRUE(decodedReq.chainRouting);
  EXPECT_EQ(*decodedReq.chainRouting, routing);
  EXPECT_EQ(*previous, ChainRouting{});

  // A legacy predecessor sends none.
  UpdateReq fromLegacyReq;
  ASSERT_OK(serde::deserialize(fromLegacyReq, serde::serialize(legacyReq)));
  EXPECT_FALSE(fromLegacyReq.chainRouting);
  EXPECT_EQ(fromLegacyReq.retryCount, req.retryCount);
  EXPECT_EQ(serde::serialize(fromLegacyReq), plain);
}

TEST(TestCommonStruct, Normal) {
  {
    ChunkId ser(0xface, 0xbeef);
    auto out = serde::serialize(ser);
    ASSERT_EQ(out.size(), 1 + 8 + 8);

    ChunkId des;
    ASSERT_OK(serde::deserialize(des, out));
    ASSERT_EQ(des, ser);

    auto str = ser.describe();
    auto result = ChunkId::fromString(str);
    ASSERT_OK(result);
    ASSERT_EQ(*result, ser);

    auto next = ChunkId{0xface, 0xbef0};
    ASSERT_EQ(ser.incrementedAsBigEndian(), next);
  }

  {
    auto id = ChunkId{0x0000, 0x007f};
    auto next = ChunkId{0x0000, 0x0080};
    ASSERT_EQ(id.incrementedAsBigEndian(), next);
  }
  {
    auto id = ChunkId{0x00ff, 0xffffffffffffffffull};
    auto next = ChunkId{0x0100, 0x0000000000000000ull};
    ASSERT_EQ(id.incrementedAsBigEndian(), next);
  }

  {
    // rangeEndForCurrentChunk() is the exact lexicographic successor: [id, end) covers only id
    // itself. incrementedAsBigEndian() is one bigger in the same-length integer space, so
    // [id, incrementedAsBigEndian()) additionally covers every longer id extending id — which exist
    // in variable-length namespaces (kvcache/blob_kv keys): point operations there must use
    // rangeEndForCurrentChunk().
    auto id = ChunkId(std::string("\x11tbl:key", 8));
    auto end = id.rangeEndForCurrentChunk();
    ASSERT_EQ(end.data(), id.data() + std::string(1, '\0'));
    auto extended = ChunkId(std::string("\x11tbl:key2", 9));
    ASSERT_LT(id, extended);
    ASSERT_LT(end, extended);                          // excluded from [id, end)
    ASSERT_LT(extended, id.incrementedAsBigEndian());  // but included in [id, incrementedAsBigEndian())
  }

  {
    std::string str = "00000000-00000346-85270000-0000000B";
    auto chunk = ChunkId::fromString(str);
    ASSERT_EQ(chunk->describe(), str);
  }

  {
    ChecksumInfo ser;
    ser.type = ChecksumType::CRC32;
    ser.value = 0xff;
    auto out = serde::serialize(ser);
    ASSERT_EQ(out.size(), 1 + 1 + 4);

    ChecksumInfo des;
    ASSERT_OK(serde::deserialize(des, out));
    ASSERT_EQ(des, ser);
  }

  {
    BatchReadReq req;
    req.payloads.emplace_back();
    req.payloads.back().key.chunkId = ChunkId(1, 1);
    net::RDMARemoteBuf::Keys keys;
    ASSERT_TRUE(keys.insert(0, 0));
    req.payloads.back().rdmabuf = {0, 0, keys};
    auto out = serde::serialize(req);
    XLOGF(INFO, "single read req size: {}, json: {}", out.length(), req);

    auto front = req.payloads.front();
    req.payloads.resize(16, front);
    out = serde::serialize(req);
    XLOGF(INFO, "10 read req size: {}", out.length());
  }

  refl::Helper::iterate<StorageSerde<>>([](auto type) {
    using T = decltype(type);
    XLOGF(INFO,
          "method: {}, ID: {}\n  Req: {}\n  Rsp: {}",
          T::name,
          T::id,
          serde::toJsonString(typename T::ReqType{}),
          serde::toJsonString(typename T::RspType{}));
  });

  {
    ETag etag{"hello"};
    ASSERT_NE(fmt::to_string(etag), etag.inner);
  }
}

TEST(TestCommonStruct, DescribeVerbose) {
  // File/Blob Data chunk: inode=0x346, ver=0x8527, chunk=11
  {
    auto str = "00000000-00000000-03468527-0000000B";
    auto chunk = ChunkId::fromString(str);
    ASSERT_OK(chunk);
    // describe() unchanged
    ASSERT_EQ(chunk->describe(), str);
    // describeVerbose() appends semantic info
    auto verbose = chunk->describeVerbose();
    ASSERT_TRUE(verbose.starts_with(str));
    ASSERT_NE(verbose.find("[Data inode=0x346 ver=34087 chunk=11]"), std::string::npos) << verbose;
  }

  // File/Blob Meta chunk: first byte = 0x01, ver=0
  {
    auto id = ChunkId(0x0100000000000000, 0x0ABC00000000002A);
    auto verbose = id.describeVerbose();
    ASSERT_NE(verbose.find("[Meta inode=0xabc chunk=42]"), std::string::npos) << verbose;
    // ver=0 should be omitted
    ASSERT_EQ(verbose.find("ver="), std::string::npos) << verbose;
  }

  // File/Blob Meta chunk: ver != 0
  {
    auto id = ChunkId(0x0100000000000000, 0x0ABC000300000001);
    auto verbose = id.describeVerbose();
    ASSERT_NE(verbose.find("[Meta inode=0xabc ver=3 chunk=1]"), std::string::npos) << verbose;
  }

  // KvCache Meta chunk: prefix 0x11, physical key = "tbl:key123"
  {
    std::string data;
    data.push_back(0x11);
    data.append("tbl:key123");
    auto id = ChunkId(std::move(data));
    auto verbose = id.describeVerbose();
    ASSERT_NE(verbose.find("[Kv:Meta table=tbl key=key123]"), std::string::npos) << verbose;
  }

  // KvCache Data chunk: prefix 0x10
  {
    std::string data;
    data.push_back(0x10);
    data.append("t:abc");
    auto id = ChunkId(std::move(data));
    auto verbose = id.describeVerbose();
    ASSERT_NE(verbose.find("[Kv:Data table=t key="), std::string::npos) << verbose;
  }

  // KvCache EC chunk: prefix 0x13
  {
    std::string data;
    data.push_back(0x13);
    data.append("cache:x");
    auto id = ChunkId(std::move(data));
    auto verbose = id.describeVerbose();
    ASSERT_NE(verbose.find("[Kv:EC table=cache key="), std::string::npos) << verbose;
  }

  // KvCache without colon: no table separation
  {
    std::string data;
    data.push_back(0x12);
    data.append("nocolon");
    auto id = ChunkId(std::move(data));
    auto verbose = id.describeVerbose();
    ASSERT_NE(verbose.find("[Kv:GC key="), std::string::npos) << verbose;
    ASSERT_EQ(verbose.find("table="), std::string::npos) << verbose;
  }

  // Unregistered prefix: no semantic info appended. 0x20 is now a registered BlobKv
  // prefix (this 4-byte id only slips past annotation because blob_kv multi-byte ids
  // carry no layout here), so use the truly unallocated 0x30 to keep a genuine
  // unknown-prefix case.
  {
    auto id = ChunkId(std::string("\x30\x01\x02\x03", 4));
    auto verbose = id.describeVerbose();
    ASSERT_EQ(verbose, id.describe()) << verbose;
  }

  // Non-16-byte with prefix 0x00: should NOT parse as File chunk
  {
    auto id = ChunkId(std::string("\x00\x01\x02", 3));
    auto verbose = id.describeVerbose();
    ASSERT_EQ(verbose, id.describe()) << verbose;
  }

  // Range boundary: single-byte prefix for blobIdRange()
  {
    auto id = ChunkId(std::string(1, 0x00));
    ASSERT_NE(id.describeVerbose().find("[Data prefix]"), std::string::npos) << id.describeVerbose();
  }
  {
    auto id = ChunkId(std::string(1, 0x01));
    ASSERT_NE(id.describeVerbose().find("[Meta prefix]"), std::string::npos) << id.describeVerbose();
  }
  {
    auto id = ChunkId(std::string(1, 0x03));
    ASSERT_NE(id.describeVerbose().find("[EC prefix]"), std::string::npos) << id.describeVerbose();
  }

  // Blob directory indexes have a registered prefix but no blob semantic layout.
  {
    auto id = ChunkId(std::string(1, 0x04));
    ASSERT_NE(id.describeVerbose().find("[BlobDir:Index prefix]"), std::string::npos);
    auto parsed = ChunkId::fromVerboseString(id.describeVerbose());
    ASSERT_TRUE(parsed);
    ASSERT_EQ(*parsed, id);
    ASSERT_FALSE(ChunkId::fromVerboseString("BlobDir:Index inode=0x42 chunk=0"));
  }

  // Range boundary: single-byte prefix for kvBlobIdRange()
  {
    auto id = ChunkId(std::string(1, 0x10));
    ASSERT_NE(id.describeVerbose().find("[Kv:Data prefix]"), std::string::npos) << id.describeVerbose();
  }
  {
    auto id = ChunkId(std::string(1, 0x11));
    ASSERT_NE(id.describeVerbose().find("[Kv:Meta prefix]"), std::string::npos) << id.describeVerbose();
  }
  {
    auto id = ChunkId(std::string(1, 0x13));
    ASSERT_NE(id.describeVerbose().find("[Kv:EC prefix]"), std::string::npos) << id.describeVerbose();
  }

  // Range boundary: single-byte prefix for blob_kv KeyStore ranges
  {
    auto id = ChunkId(std::string(1, 0x20));
    ASSERT_NE(id.describeVerbose().find("[BlobKv:Meta prefix]"), std::string::npos) << id.describeVerbose();
  }
  {
    auto id = ChunkId(std::string(1, 0x21));
    ASSERT_NE(id.describeVerbose().find("[BlobKv:Pending prefix]"), std::string::npos) << id.describeVerbose();
  }

  // Range boundary: unregistered single-byte prefix (0x30~0xFF unallocated)
  {
    auto id = ChunkId(std::string(1, 0x30));
    ASSERT_EQ(id.describeVerbose(), id.describe()) << id.describeVerbose();
  }
}

// Covers what the parquet tests below cannot see: which packed half maps to which readable
// field, the instant each UtcTime denotes, the JSON form admin_cli and the webui consume,
// and that the binary encoding is still the packed uint64.
TEST(TestCommonStruct, AccessTimestampReadableRoundTrip) {
  constexpr uint32_t kMax = std::numeric_limits<uint32_t>::max();
  for (auto [primary, secondary] : std::initializer_list<std::pair<uint32_t, uint32_t>>{
           {0, 0},
           {0, 1700000000},
           {1700000000, 0},
           {1700000000, 1700000001},
           {kMax, kMax},
       }) {
    const AccessTimestamp ts{(static_cast<uint64_t>(primary) << 32) | secondary};
    ASSERT_EQ(ts.primaryTs(), primary);
    ASSERT_EQ(ts.secondaryTs(), secondary);

    // Asserting microseconds, not seconds, pins the unit the parquet columns are declared
    // in: a scale error would round-trip cleanly but store the wrong instant.
    const auto readable = ts.serdeToReadable();
    ASSERT_EQ(readable.primaryTs.toMicroseconds(), int64_t{primary} * 1000000);
    ASSERT_EQ(readable.secondaryTs.toMicroseconds(), int64_t{secondary} * 1000000);

    auto decoded = AccessTimestamp::serdeFromReadable(readable);
    ASSERT_OK(decoded);
    ASSERT_EQ(*decoded, ts);

    // Through JSON, where each UtcTime becomes a local-time string. Zero ("never accessed")
    // is the epoch, not an "N/A" sentinel.
    AccessTimestamp fromJson;
    ASSERT_OK(serde::fromJsonString(fromJson, serde::toJsonString(ts)));
    ASSERT_EQ(fromJson, ts);

    AccessTimestamp fromBinary;
    ASSERT_OK(serde::deserialize(fromBinary, serde::serialize(ts)));
    ASSERT_EQ(fromBinary, ts);
    ASSERT_EQ(serde::serialize(ts).size(), sizeof(uint64_t));
  }
}

// uint32 seconds cannot hold a negative or post-2106 time, so a foreign readable form
// outside that range is rejected rather than silently truncated.
TEST(TestCommonStruct, AccessTimestampReadableOutOfRange) {
  AccessTimestamp::Readable negative;
  negative.primaryTs = UtcTime::fromSeconds(-1);
  ASSERT_FALSE(AccessTimestamp::serdeFromReadable(negative));

  AccessTimestamp::Readable tooLarge;
  tooLarge.secondaryTs = UtcTime::fromSeconds(int64_t{std::numeric_limits<uint32_t>::max()} + 1);
  ASSERT_FALSE(AccessTimestamp::serdeFromReadable(tooLarge));
}

// dump-chunkmeta's two access-timestamp columns, as seen by downstream SQL. The names are
// the established schema contract; the types changed from STRING when Readable stopped
// preformatting them with localtime.
TEST(TestCommonStruct, AccessTimestampParquetSchema) {
  analytics::SerdeSchemaBuilder<ChunkMeta> builder;
  auto schema = builder.getSchema();
  ASSERT_NE(schema, nullptr);

  for (std::string_view name : {"accessTimestamp_primaryTs", "accessTimestamp_secondaryTs"}) {
    const auto *field = schema->field(schema->FieldIndex(std::string{name})).get();
    ASSERT_NE(field, nullptr) << name;
    ASSERT_TRUE(field->is_primitive()) << name;
    const auto *primitive = static_cast<const parquet::schema::PrimitiveNode *>(field);
    ASSERT_EQ(primitive->physical_type(), parquet::Type::INT64) << name;
    // 0 means "never accessed", so the column is REQUIRED rather than nullable.
    ASSERT_EQ(primitive->repetition(), parquet::Repetition::REQUIRED) << name;
    ASSERT_TRUE(primitive->logical_type()->is_timestamp()) << name;
    const auto &ts = static_cast<const parquet::TimestampLogicalType &>(*primitive->logical_type());
    ASSERT_TRUE(ts.is_adjusted_to_utc()) << name;
    ASSERT_EQ(ts.time_unit(), parquet::LogicalType::TimeUnit::MICROS) << name;
  }
}

// Checks that the parquet traversal carries both halves through those two columns. All rows
// share one file so a desync in the writer's or reader's column cursor shows up as values
// bleeding across rows. A zero half is written as the epoch, so it must consume one column
// like any other value.
TEST(TestCommonStruct, AccessTimestampParquetRoundTrip) {
  constexpr uint32_t kMax = std::numeric_limits<uint32_t>::max();
  const std::vector<std::pair<uint32_t, uint32_t>> cases{
      {0, 0},
      {1700000000, 0},
      {0, 1700000000},
      {1700000000, 1700000001},
      {kMax, kMax},
  };

  const Path filePath{"TestCommonStruct.AccessTimestampParquetRoundTrip.parquet"};
  {
    auto writer = analytics::SerdeObjectWriter<ChunkMeta>::open(filePath);
    ASSERT_NE(writer, nullptr);
    for (auto [primary, secondary] : cases) {
      ChunkMeta meta{.chunkId = ChunkId(7, 9), .length = 4096};
      meta.accessTimestamp = AccessTimestamp{(static_cast<uint64_t>(primary) << 32) | secondary};
      *writer << meta;
    }
    ASSERT_TRUE(writer->close());
    ASSERT_EQ(writer->stats().rowsWritten, cases.size());
  }

  auto reader = analytics::SerdeObjectReader<ChunkMeta>::open(filePath);
  ASSERT_NE(reader, nullptr);
  ASSERT_EQ(reader->numRows(), int64_t(cases.size()));
  for (auto [primary, secondary] : cases) {
    ChunkMeta fromFile;
    *reader >> fromFile;
    ASSERT_TRUE(reader->ok());
    ASSERT_EQ(fromFile.accessTimestamp.primaryTs(), primary);
    ASSERT_EQ(fromFile.accessTimestamp.secondaryTs(), secondary);
    // the neighbouring columns must not have been shifted by the two timestamps
    ASSERT_EQ(fromFile.chunkId.data(), ChunkId(7, 9).data());
    ASSERT_EQ(fromFile.length, 4096u);
  }
}

TEST(TestCommonStruct, BlobChunkTypeName) {
  // The four blob chunk types, matching storage::client::blob::ChunkType.
  ASSERT_EQ(blobChunkTypeName(0x00), "Data");
  ASSERT_EQ(blobChunkTypeName(0x01), "Meta");
  ASSERT_EQ(blobChunkTypeName(0x02), "GC");
  ASSERT_EQ(blobChunkTypeName(0x03), "EC");

  // Everything outside the blob namespace: just past it, the KvCache range, and the
  // GC namespace. dump-chunkmeta relies on these being empty to leave its inode
  // columns null rather than unpacking a bogus inode out of a foreign id.
  ASSERT_TRUE(blobChunkTypeName(0x04).empty());
  ASSERT_TRUE(blobChunkTypeName(0x10).empty());
  ASSERT_TRUE(blobChunkTypeName(0x11).empty());
  ASSERT_TRUE(blobChunkTypeName(0x13).empty());
  ASSERT_TRUE(blobChunkTypeName(0xff).empty());

  // The names are exactly what describeVerbose() prints, so they can be pasted back
  // into fromVerboseString(); this keeps the two in sync if either changes.
  for (uint8_t prefix = 0x00; prefix <= 0x03; ++prefix) {
    std::string data(16, '\0');
    data[0] = char(prefix);
    data[9] = '\x42';  // inode = 0x42
    auto verbose = ChunkId(std::move(data)).describeVerbose();
    ASSERT_NE(verbose.find(fmt::format("[{} inode=0x42 chunk=0]", blobChunkTypeName(prefix))), std::string::npos)
        << verbose;
  }
}

// The whole point of normalizing the ChunkType tag in dump-chunkmeta: the four blob chunk
// types of one blob differ only in byte 0, so they must resolve to the same inode/ver/chunk.
// Without normalization meta::ChunkId::unpack rejects 0x01~0x03 outright (kNotFile).
TEST(TestCommonStruct, BlobChunkIdSharesFileChunkLayout) {
  const meta::ChunkId fileChunkId{meta::InodeId{0x346}, meta::LayoutVersion{3}, 11};
  const auto packed = fileChunkId.pack();

  for (uint8_t prefix = 0x00; prefix <= 0x03; ++prefix) {
    auto tagged = packed;
    tagged[0] = char(prefix);
    ASSERT_FALSE(blobChunkTypeName(uint8_t(tagged[0])).empty());

    // As stored, only DataChunk (0x00) unpacks; the rest are a foreign namespace.
    auto asStored = meta::ChunkId::unpack(tagged);
    ASSERT_EQ(bool(asStored), prefix == 0x00) << fmt::format("prefix {:#x}", prefix);

    // After normalizing the tag away, all four yield the original file chunk id.
    tagged[0] = '\0';
    auto normalized = meta::ChunkId::unpack(tagged);
    ASSERT_OK(normalized);
    ASSERT_EQ(normalized->inode(), meta::InodeId{0x346});
    ASSERT_EQ(normalized->track(), 3);
    ASSERT_EQ(normalized->chunk(), 11u);
  }
}

TEST(TestCommonStruct, FromStringVariableLength) {
  // Variable-length ChunkId via fromString (e.g. KvCache keys are not 16 bytes).
  {
    auto result = ChunkId::fromString("11746573743a6b6579313233");  // 0x11 + "test:key123"
    ASSERT_OK(result);
    ASSERT_EQ(result->data().size(), 12u);  // 24 hex chars = 12 bytes
    auto roundTrip = ChunkId::fromString(result->describe());
    ASSERT_OK(roundTrip);
    ASSERT_EQ(*roundTrip, *result);
  }

  // Single-byte ChunkId via fromString.
  {
    auto result = ChunkId::fromString("11");
    ASSERT_OK(result);
    ASSERT_EQ(result->data().size(), 1u);
  }

  // 16-byte still works (backward compatible).
  {
    auto result = ChunkId::fromString("00000000-00000346-85270000-0000000B");
    ASSERT_OK(result);
    ASSERT_EQ(result->data().size(), 16u);
  }

  // Empty string returns empty ChunkId.
  {
    auto result = ChunkId::fromString("");
    ASSERT_OK(result);
    ASSERT_TRUE(result->data().empty());
  }
}

TEST(TestCommonStruct, FromVerboseString) {
  // Round-trip: hex → describeVerbose → fromVerboseString → same ChunkId.
  {
    auto hex = "00000000-00000000-03468527-0000000B";
    auto chunk = ChunkId::fromString(hex);
    ASSERT_OK(chunk);
    auto verbose = chunk->describeVerbose();
    auto roundTrip = ChunkId::fromVerboseString(verbose);
    ASSERT_OK(roundTrip);
    ASSERT_EQ(*roundTrip, *chunk) << verbose;
    // Also round-trip with ChunkId(...) wrapper.
    auto full = fmt::format("{}", *chunk);
    ASSERT_TRUE(full.starts_with("ChunkId("));
    auto fromFull = ChunkId::fromVerboseString(full);
    ASSERT_OK(fromFull);
    ASSERT_EQ(*fromFull, *chunk) << full;
  }

  // Semantic format: Data inode=0x346 ver=34087 chunk=11
  // Should match the hex "00000000-00000000-03468527-0000000B".
  {
    auto hex = "00000000-00000000-03468527-0000000B";
    auto expected = ChunkId::fromString(hex);
    ASSERT_OK(expected);
    auto result = ChunkId::fromVerboseString("Data inode=0x346 ver=34087 chunk=11");
    ASSERT_OK(result);
    ASSERT_EQ(*result, *expected);
    ASSERT_NE(result->describeVerbose().find("[Data inode=0x346 ver=34087 chunk=11]"), std::string::npos)
        << result->describeVerbose();
  }

  // Semantic without type (defaults to Data).
  {
    auto result = ChunkId::fromVerboseString("inode=0x346 chunk=11");
    ASSERT_OK(result);
    ASSERT_NE(result->describeVerbose().find("[Data inode=0x346 chunk=11]"), std::string::npos);
  }

  // Semantic without chunk (defaults to 0).
  {
    auto result = ChunkId::fromVerboseString("inode=0x346");
    ASSERT_OK(result);
    ASSERT_NE(result->describeVerbose().find("[Data inode=0x346 chunk=0]"), std::string::npos);
  }

  // Semantic: Meta inode=0xabc chunk=42
  {
    // Expected: prefix=0x01, inode=0xabc, ver=0, chunk=42
    auto result = ChunkId::fromVerboseString("Meta inode=0xabc chunk=42");
    ASSERT_OK(result);
    ASSERT_NE(result->describeVerbose().find("[Meta inode=0xabc chunk=42]"), std::string::npos);
    ASSERT_EQ(result->describeVerbose().find("ver="), std::string::npos);
  }

  // Semantic: Meta with ver
  {
    auto result = ChunkId::fromVerboseString("Meta inode=0xabc ver=3 chunk=1");
    ASSERT_OK(result);
    ASSERT_NE(result->describeVerbose().find("[Meta inode=0xabc ver=3 chunk=1]"), std::string::npos);
  }

  // Semantic: EC type
  {
    auto result = ChunkId::fromVerboseString("EC inode=0x1 chunk=5");
    ASSERT_OK(result);
    ASSERT_NE(result->describeVerbose().find("[EC inode=0x1 chunk=5]"), std::string::npos);
  }

  // Semantic: GC type
  {
    auto result = ChunkId::fromVerboseString("GC inode=0xff chunk=0");
    ASSERT_OK(result);
    ASSERT_NE(result->describeVerbose().find("[GC inode=0xff chunk=0]"), std::string::npos);
  }

  // Decimal inode (no 0x prefix).
  {
    auto result = ChunkId::fromVerboseString("Data inode=12345 chunk=67");
    ASSERT_OK(result);
    ASSERT_NE(result->describeVerbose().find("[Data inode=0x3039 chunk=67]"), std::string::npos)
        << result->describeVerbose();
  }

  // Kv:Meta with table and key.
  {
    auto result = ChunkId::fromVerboseString("Kv:Meta table=tbl key=key123");
    ASSERT_OK(result);
    ASSERT_NE(result->describeVerbose().find("[Kv:Meta table=tbl key=key123]"), std::string::npos);
  }

  // Kv:Data with table and key.
  {
    auto result = ChunkId::fromVerboseString("Kv:Data table=t key=abc");
    ASSERT_OK(result);
    ASSERT_NE(result->describeVerbose().find("[Kv:Data table=t key="), std::string::npos);
  }

  // Kv:EC with key only (no table).
  {
    auto result = ChunkId::fromVerboseString("Kv:EC key=nocolon");
    ASSERT_OK(result);
    ASSERT_NE(result->describeVerbose().find("[Kv:EC key=nocolon]"), std::string::npos);
    ASSERT_EQ(result->describeVerbose().find("table="), std::string::npos);
  }

  // Kv:GC with table only (no key).
  {
    auto result = ChunkId::fromVerboseString("Kv:GC table=just_table");
    ASSERT_OK(result);
    auto verbose = result->describeVerbose();
    // Physical key is "just_table" — no colon, so displayed as key=
    ASSERT_NE(verbose.find("[Kv:GC key=just_table]"), std::string::npos) << verbose;
  }

  // Key with b[hex] encoding (same convention as kvcache::displayKey).
  {
    auto result = ChunkId::fromVerboseString("Kv:Data table=t key=b[deadbeef]");
    ASSERT_OK(result);
    ASSERT_EQ(result->data().size(), 1u + 1u /*t*/ + 1u /*:*/ + 4u /*deadbeef*/);
    // The raw bytes are: 0x10 + "t:" + 0xDE 0xAD 0xBE 0xEF
    auto &d = result->data();
    ASSERT_EQ(uint8_t(d[0]), 0x10);
    ASSERT_EQ(d[1], 't');
    ASSERT_EQ(d[2], ':');
    ASSERT_EQ(uint8_t(d[3]), 0xde);
    ASSERT_EQ(uint8_t(d[4]), 0xad);
    ASSERT_EQ(uint8_t(d[5]), 0xbe);
    ASSERT_EQ(uint8_t(d[6]), 0xef);
  }

  // Plain hex (no semantic part).
  {
    auto expected = ChunkId::fromString("00000000-00000346-85270000-0000000B");
    ASSERT_OK(expected);
    auto result = ChunkId::fromVerboseString("00000000-00000346-85270000-0000000B");
    ASSERT_OK(result);
    ASSERT_EQ(*result, *expected);
  }

  // Empty string returns empty ChunkId.
  {
    auto result = ChunkId::fromVerboseString("");
    ASSERT_OK(result);
    ASSERT_TRUE(result->data().empty());
  }

  // Error: KV chunk without key or table.
  {
    auto result = ChunkId::fromVerboseString("Kv:Data");
    ASSERT_FALSE(result);
  }

  // Error: blob chunk without inode.
  {
    auto result = ChunkId::fromVerboseString("Data chunk=5");
    ASSERT_FALSE(result);
  }

  // Error: unknown field.
  {
    auto result = ChunkId::fromVerboseString("Data inode=1 unknown=5");
    ASSERT_FALSE(result);
  }

  // Error: invalid hex
  {
    auto result = ChunkId::fromVerboseString("not-a-hex-string");
    ASSERT_FALSE(result);
  }

  // Single-byte range-boundary ids (from blobIdRange()/kvBlobIdRange()/KeyStore
  // ranges) round-trip from describeVerbose() output. Their "[... prefix]" annotation
  // is not a parseable semantic layout, so fromVerboseString falls back to the bare
  // hex before the bracket (e.g. "20 [BlobKv:Meta prefix]" -> 0x20).
  {
    const uint8_t prefixes[] = {0x00, 0x01, 0x10, 0x20, 0x21, 0x30};
    for (uint8_t prefix : prefixes) {
      auto id = ChunkId(std::string(1, static_cast<char>(prefix)));
      auto verbose = id.describeVerbose();
      auto result = ChunkId::fromVerboseString(verbose);
      ASSERT_OK(result);  // ASSERT_OK is a do/while macro; cannot take a << suffix.
      ASSERT_EQ(*result, id) << verbose;
    }
  }
}

}  // namespace
}  // namespace hf3fs::storage::test
