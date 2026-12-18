// Method 33 (GetRoutingInfoForRelay) at the net layer: which pool admits it and its ACL entry.
//
// The follower's confirmation round must not be refused by the routing info pool when a herd of
// clients fills it, and method 33 must be Admin so that a plain client cannot use
// it to bypass that pool. Both are decided by static tables -- MgmtdServer::poolForMethod (the
// coroutines pool getter installed in beforeStart) and MgmtdServiceBase::kAdminMethodIds (which
// Services::addService turns into MethodAccess::Admin, Services.h:65-68) -- so they are asserted
// here without a live net layer. The end-to-end refusal/admission behaviour of the pool and of a
// non-admin peer needs a running server and is not covered here.

#include <algorithm>

#include "fbs/mgmtd/MgmtdServiceBase.h"
#include "mgmtd/MgmtdServer.h"
#include "tests/GtestHelpers.h"

namespace hf3fs::mgmtd::testing {
namespace {

TEST(MgmtdServerAdmissionTest, MethodThirtyTwoSkipsTheRoutingInfoPool) {
  MgmtdServer::Config config;
  MgmtdServer server(config);

  // getRoutingInfo (5) is bounded by the routing info pool; a heartbeat (3) by its own; the relay
  // round (33) is deliberately not pooled, so a full routing info pool cannot refuse it.
  ASSERT_EQ(server.poolForMethod(MgmtdServiceBase<>::getRoutingInfoMethodId), &server.routingInfoPoolForTest());
  ASSERT_EQ(server.poolForMethod(MgmtdServiceBase<>::heartbeatMethodId), &server.heartbeatPoolForTest());
  ASSERT_EQ(server.poolForMethod(MgmtdServiceBase<>::getRoutingInfoForRelayMethodId), nullptr);
  // Anything else is not pooled either.
  ASSERT_EQ(server.poolForMethod(/*unregistered=*/999), nullptr);
}

TEST(MgmtdServerAdmissionTest, MethodThirtyTwoIsAdminOnly) {
  const auto &admin = MgmtdServiceBase<>::kAdminMethodIds;
  const auto &readonly = MgmtdServiceBase<>::kReadonlyMethodIds;

  // Services::addService grants MethodAccess::Admin only for an id in kAdminMethodIds (Services.h:
  // 65-68), and Processor rejects a non-admin peer for such a method.
  ASSERT_NE(std::find(admin.begin(), admin.end(), MgmtdServiceBase<>::getRoutingInfoForRelayMethodId), admin.end());
  ASSERT_EQ(std::find(readonly.begin(), readonly.end(), MgmtdServiceBase<>::getRoutingInfoForRelayMethodId),
            readonly.end());
  // A client's getRoutingInfo stays callable by ordinary peers, as before.
  ASSERT_NE(std::find(readonly.begin(), readonly.end(), MgmtdServiceBase<>::getRoutingInfoMethodId), readonly.end());
  ASSERT_EQ(std::find(admin.begin(), admin.end(), MgmtdServiceBase<>::getRoutingInfoMethodId), admin.end());
}

}  // namespace
}  // namespace hf3fs::mgmtd::testing
