#include "common/app/AppInfo.h"
#include "common/net/ib/IBDevice.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::flat::test {
namespace {

net::Address makeAddr(const char *ipPort, net::Address::Type type) { return net::Address::fromString(ipPort, type); }

std::vector<ServiceGroupInfo> makeTestServiceGroups() {
  std::vector<ServiceGroupInfo> groups;

  // group 0: StorageSerde with RDMA endpoints on two subnets
  ServiceGroupInfo g0;
  g0.services.insert("StorageSerde");
  g0.endpoints.push_back(makeAddr("10.0.1.10:8000", net::Address::RDMA));
  g0.endpoints.push_back(makeAddr("10.0.2.20:8000", net::Address::RDMA));
  groups.push_back(std::move(g0));

  // group 1: Core with TCP endpoints
  ServiceGroupInfo g1;
  g1.services.insert("Core");
  g1.endpoints.push_back(makeAddr("10.0.1.10:9000", net::Address::TCP));
  g1.endpoints.push_back(makeAddr("10.0.2.20:9000", net::Address::TCP));
  groups.push_back(std::move(g1));

  return groups;
}

TEST(TestExtractAddresses, ByServiceName) {
  auto groups = makeTestServiceGroups();
  auto addrs = extractAddresses(groups, "StorageSerde", std::nullopt, false);
  ASSERT_EQ(addrs.size(), 2u);
  ASSERT_EQ(addrs[0].type, net::Address::RDMA);
  ASSERT_EQ(addrs[1].type, net::Address::RDMA);
}

TEST(TestExtractAddresses, ByServiceNameAndType) {
  auto groups = makeTestServiceGroups();
  auto addrs = extractAddresses(groups, "Core", net::Address::TCP, false);
  ASSERT_EQ(addrs.size(), 2u);
  ASSERT_EQ(addrs[0].type, net::Address::TCP);
}

TEST(TestExtractAddresses, ByServiceNameNoMatch) {
  auto groups = makeTestServiceGroups();
  auto addrs = extractAddresses(groups, "NonExistent", std::nullopt, false);
  ASSERT_TRUE(addrs.empty());
}

TEST(TestExtractAddresses, ByGroupIndex) {
  auto groups = makeTestServiceGroups();
  auto addrs = extractAddressesByIndex(groups, 0, std::nullopt, false);
  ASSERT_EQ(addrs.size(), 2u);
  ASSERT_EQ(addrs[0].type, net::Address::RDMA);

  addrs = extractAddressesByIndex(groups, 1, std::nullopt, false);
  ASSERT_EQ(addrs.size(), 2u);
  ASSERT_EQ(addrs[0].type, net::Address::TCP);
}

TEST(TestExtractAddresses, ByGroupIndexOutOfRange) {
  auto groups = makeTestServiceGroups();
  auto addrs = extractAddressesByIndex(groups, 99, std::nullopt, false);
  ASSERT_TRUE(addrs.empty());
}

TEST(TestExtractAddresses, AllGroups) {
  auto groups = makeTestServiceGroups();
  auto addrs = extractAllAddresses(groups, std::nullopt, false);
  ASSERT_EQ(addrs.size(), 4u);

  addrs = extractAllAddresses(groups, net::Address::RDMA, false);
  ASSERT_EQ(addrs.size(), 2u);

  addrs = extractAllAddresses(groups, net::Address::TCP, false);
  ASSERT_EQ(addrs.size(), 2u);
}

TEST(TestExtractAddresses, NoFilterWhenRemoteAddressFilterEmpty) {
  net::IBConfig ibConfig;
  // remote_address_filter defaults to empty
  auto res = net::IBManager::start(ibConfig);
  // IBManager::start may fail without IB hardware, but the config is still set
  // The important thing: with empty remote_address_filter, no filtering should happen

  auto groups = makeTestServiceGroups();
  auto addrs = extractAddresses(groups, "StorageSerde");
  ASSERT_EQ(addrs.size(), 2u);

  net::IBManager::stop();
}

TEST(TestExtractAddresses, FilterBySubnet) {
  net::IBConfig ibConfig;
  auto subnet = net::IBConfig::Network::from("10.0.1.0/24");
  ASSERT_OK(subnet);
  ibConfig.set_remote_address_filter({*subnet});
  ibConfig.set_allow_no_usable_devices(true);
  auto res = net::IBManager::start(ibConfig);

  auto groups = makeTestServiceGroups();

  // By service name: should only return 10.0.1.x addresses
  auto addrs = extractAddresses(groups, "StorageSerde");
  ASSERT_EQ(addrs.size(), 1u);
  ASSERT_EQ(addrs[0].ipStr(), "10.0.1.10");

  // By group index: same filtering
  addrs = extractAddressesByIndex(groups, 0);
  ASSERT_EQ(addrs.size(), 1u);
  ASSERT_EQ(addrs[0].ipStr(), "10.0.1.10");

  // All groups: filter applies across all groups
  addrs = extractAllAddresses(groups, std::nullopt);
  ASSERT_EQ(addrs.size(), 2u);  // 10.0.1.10:8000 RDMA + 10.0.1.10:9000 TCP

  // With applyRemoteFilter=false, filter is skipped
  addrs = extractAddresses(groups, "StorageSerde", std::nullopt, false);
  ASSERT_EQ(addrs.size(), 2u);

  net::IBManager::stop();
}

TEST(TestExtractAddresses, FilterNoMatch) {
  net::IBConfig ibConfig;
  auto subnet = net::IBConfig::Network::from("192.168.0.0/16");
  ASSERT_OK(subnet);
  ibConfig.set_remote_address_filter({*subnet});
  ibConfig.set_allow_no_usable_devices(true);
  auto res = net::IBManager::start(ibConfig);

  auto groups = makeTestServiceGroups();
  // No address in 192.168.x.x, should return empty (strict mode)
  auto addrs = extractAddresses(groups, "StorageSerde");
  ASSERT_TRUE(addrs.empty());

  net::IBManager::stop();
}

TEST(TestExtractAddresses, FilterMultipleSubnets) {
  net::IBConfig ibConfig;
  auto subnet1 = net::IBConfig::Network::from("10.0.1.0/24");
  auto subnet2 = net::IBConfig::Network::from("10.0.2.0/24");
  ASSERT_OK(subnet1);
  ASSERT_OK(subnet2);
  ibConfig.set_remote_address_filter({*subnet1, *subnet2});
  ibConfig.set_allow_no_usable_devices(true);
  auto res = net::IBManager::start(ibConfig);

  auto groups = makeTestServiceGroups();
  auto addrs = extractAddresses(groups, "StorageSerde");
  ASSERT_EQ(addrs.size(), 2u);  // both 10.0.1.10 and 10.0.2.20 match

  net::IBManager::stop();
}

TEST(TestExtractAddresses, IBManagerNotInitialized) {
  net::IBManager::stop();
  ASSERT_FALSE(net::IBManager::initialized());

  auto groups = makeTestServiceGroups();
  // Without IBManager, applyRemoteFilter=true should still work (no filtering)
  auto addrs = extractAddresses(groups, "StorageSerde");
  ASSERT_EQ(addrs.size(), 2u);
}

}  // namespace
}  // namespace hf3fs::flat::test
