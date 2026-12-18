#include "RegisteredPeer.h"

#include "common/serde/CallContext.h"
#include "fbs/mgmtd/PersistentNodeInfo.h"
#include "fbs/mgmtd/RoutingInfo.h"

namespace hf3fs::core {
namespace {

bool isIPTransport(net::Address::Type type) {
  return type == net::Address::TCP || type == net::Address::RDMA || type == net::Address::IPoIB;
}

bool isServiceNode(flat::NodeType type) {
  switch (type) {
    case flat::NodeType::MGMTD:
    case flat::NodeType::META:
    case flat::NodeType::STORAGE:
    case flat::NodeType::EC_WORKER:
    case flat::NodeType::GC_WORKER:
    case flat::NodeType::META_CACHE_DIRECTORY:
      return true;
    default:
      return false;
  }
}

bool hasRegisteredIP(uint32_t peerIP, flat::NodeId id, const std::vector<flat::ServiceGroupInfo> &groups) {
  if (!peerIP || id == flat::NodeId{}) return false;
  // The connection source port is ephemeral. Any published IP interface may originate a request.
  for (const auto &group : groups) {
    for (const auto &addr : group.endpoints) {
      if (isIPTransport(addr.type) && addr.ip == peerIP && addr.port != 0) return true;
    }
  }
  return false;
}

template <typename Matches>
std::optional<flat::NodeId> findRegisteredPeer(uint32_t peerIP, const flat::RoutingInfo &routing, Matches matches) {
  if (peerIP) {
    for (const auto &[id, node] : routing.nodes) {
      if (matches(peerIP, id, node)) return id;
    }
  }
  return std::nullopt;
}

}  // namespace

uint32_t socketPeerIP(const serde::CallContext &ctx) {
  const auto &transport = ctx.transport();
  if (!transport || !isIPTransport(transport->serverAddr().type)) return 0;
  // For RDMA, use the TCP handshake peer. The remote side supplies its own RoCE GID.
  return transport->peerIP().toLong();
}

bool canIdentifyServiceHost(uint32_t peerIP) {
  // LOCAL listeners also publish loopback endpoints as TCP. Host- and link-scoped addresses
  // can be identical on unrelated machines in the cluster.
  const auto address = folly::IPAddressV4::fromLong(peerIP);
  return peerIP && !address.isLoopback() && !address.isLinkLocal();
}

bool matchesRegisteredServicePeer(uint32_t peerIP, const flat::PersistentNodeInfo &node) {
  return canIdentifyServiceHost(peerIP) && isServiceNode(node.type) &&
         flat::findTag(node.tags, flat::kDisabledTagKey) == -1 &&
         hasRegisteredIP(peerIP, node.nodeId, node.serviceGroups);
}

std::optional<flat::NodeId> findRegisteredServicePeer(uint32_t peerIP, const flat::RoutingInfo &routing) {
  if (!canIdentifyServiceHost(peerIP)) return std::nullopt;
  return findRegisteredPeer(peerIP, routing, [](uint32_t ip, flat::NodeId id, const flat::NodeInfo &node) {
    return id == node.app.nodeId && node.status != flat::NodeStatus::DISABLED && isServiceNode(node.type) &&
           hasRegisteredIP(ip, id, node.app.serviceGroups);
  });
}

std::optional<flat::NodeId> findRegisteredStoragePeer(uint32_t peerIP, const flat::RoutingInfo &routing) {
  return findRegisteredPeer(peerIP, routing, [](uint32_t ip, flat::NodeId id, const flat::NodeInfo &node) {
    return node.type == flat::NodeType::STORAGE && hasRegisteredIP(ip, id, node.app.serviceGroups);
  });
}

}  // namespace hf3fs::core
