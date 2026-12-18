#include <gtest/gtest.h>
#include <string>

#include "common/net/ib/IBConnect.h"
#include "common/serde/Serde.h"
#include "common/utils/Result.h"

namespace hf3fs::net {
namespace {

// Wire layout as it existed before the trailing `zone` field was appended to
// IBConnectReq. Kept field-for-field in sync with IBConnectReq (same base + same leading
// derived fields, no `zone`) to prove both directions of the appended-field wire
// compatibility: new code reading old bytes, and old code ignoring the extra trailing
// bytes produced by new code.
struct LegacyIBConnectReq : IBConnectInfo {
  SERDE_STRUCT_FIELD(target_dev, uint8_t(0));
  SERDE_STRUCT_FIELD(target_devname, std::string());
  SERDE_STRUCT_FIELD(target_port, uint8_t(0));
  SERDE_STRUCT_FIELD(config, IBConnectConfig());
};
static_assert(serde::SerializableToBytes<LegacyIBConnectReq>);
static_assert(serde::SerializableToBytes<IBConnectReq>);

IBConnectReq makeReq(std::string zone) {
  IBConnectReq req;
  req.hostname = "host-a";
  req.dev = 2;
  req.dev_name = "mlx5_0";
  req.port = 1;
  req.mtu = 4;
  req.qp_num = 12345;
  req.target_dev = 7;
  req.target_devname = "mlx5_1";
  req.target_port = 3;
  req.config.buf_size = 1048576;
  req.config.max_rdma_wr = 256;
  req.zone = std::move(zone);
  return req;
}

TEST(TestIBConnectWire, RoundtripPreservesZone) {
  auto req = makeReq("zone-1");
  auto bytes = serde::serialize(req);

  IBConnectReq parsed;
  ASSERT_TRUE(serde::deserialize(parsed, bytes).hasValue());
  EXPECT_EQ(parsed.zone, "zone-1");
  EXPECT_EQ(parsed.hostname, req.hostname);
  EXPECT_EQ(parsed.target_dev, req.target_dev);
  EXPECT_EQ(parsed.target_port, req.target_port);
  EXPECT_EQ(parsed.config.buf_size, req.config.buf_size);
}

// New node deserializing a request sent by an old node (no trailing `zone` field) must
// succeed and default the zone to empty — the server then falls back to peer-GID
// inference, i.e. the pre-change behavior.
TEST(TestIBConnectWire, NewReadsOldWithoutZone) {
  LegacyIBConnectReq oldReq;
  oldReq.hostname = "host-a";
  oldReq.dev = 2;
  oldReq.dev_name = "mlx5_0";
  oldReq.port = 1;
  oldReq.qp_num = 12345;
  oldReq.target_dev = 7;
  oldReq.target_devname = "mlx5_1";
  oldReq.target_port = 3;
  oldReq.config.buf_size = 1048576;
  auto oldBytes = serde::serialize(oldReq);

  IBConnectReq parsed;
  ASSERT_TRUE(serde::deserialize(parsed, oldBytes).hasValue());
  EXPECT_TRUE(parsed.zone.empty());
  EXPECT_EQ(parsed.hostname, oldReq.hostname);
  EXPECT_EQ(parsed.dev, oldReq.dev);
  EXPECT_EQ(parsed.port, oldReq.port);
  EXPECT_EQ(parsed.qp_num, oldReq.qp_num);
  EXPECT_EQ(parsed.target_dev, oldReq.target_dev);
  EXPECT_EQ(parsed.target_devname, oldReq.target_devname);
  EXPECT_EQ(parsed.target_port, oldReq.target_port);
  EXPECT_EQ(parsed.config.buf_size, oldReq.config.buf_size);
}

// Old node deserializing a request from a new node: the trailing `zone` bytes must be
// skipped without error and every leading field must still be parsed correctly.
TEST(TestIBConnectWire, OldReadsNewIgnoringZone) {
  auto req = makeReq("zone-9");
  auto newBytes = serde::serialize(req);

  LegacyIBConnectReq parsed;
  ASSERT_TRUE(serde::deserialize(parsed, newBytes).hasValue());
  EXPECT_EQ(parsed.hostname, req.hostname);
  EXPECT_EQ(parsed.dev, req.dev);
  EXPECT_EQ(parsed.dev_name, req.dev_name);
  EXPECT_EQ(parsed.port, req.port);
  EXPECT_EQ(parsed.target_dev, req.target_dev);
  EXPECT_EQ(parsed.target_devname, req.target_devname);
  EXPECT_EQ(parsed.target_port, req.target_port);
  EXPECT_EQ(parsed.config.buf_size, req.config.buf_size);
  EXPECT_EQ(parsed.config.max_rdma_wr, req.config.max_rdma_wr);
}

}  // namespace
}  // namespace hf3fs::net
