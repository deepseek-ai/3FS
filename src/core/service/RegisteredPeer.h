#pragma once

#include <cstdint>
#include <optional>

#include "common/app/NodeId.h"

namespace hf3fs::flat {
struct PersistentNodeInfo;
struct RoutingInfo;
}  // namespace hf3fs::flat

namespace hf3fs::serde {
class CallContext;
}

namespace hf3fs::core {

// Returns the connection's control-plane IPv4 address, or zero for a non-IP or missing transport.
uint32_t socketPeerIP(const serde::CallContext &ctx);

bool canIdentifyServiceHost(uint32_t peerIP);
bool matchesRegisteredServicePeer(uint32_t peerIP, const flat::PersistentNodeInfo &node);
std::optional<flat::NodeId> findRegisteredServicePeer(uint32_t peerIP, const flat::RoutingInfo &routing);

// Storage target administration trusts registered storage membership regardless of node status.
std::optional<flat::NodeId> findRegisteredStoragePeer(uint32_t peerIP, const flat::RoutingInfo &routing);

}  // namespace hf3fs::core
