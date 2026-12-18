#include "ListUniversalTagsOperation.h"

#include <algorithm>

#include "mgmtd/service/helpers.h"

namespace hf3fs::mgmtd {
CoTryTask<ListUniversalTagsRsp> ListUniversalTagsOperation::handle(MgmtdState &state) {
  CO_RETURN_ON_ERROR(state.validateClusterId(*this, req.clusterId));

  auto handler = [&]() -> CoTryTask<ListUniversalTagsRsp> {
    std::vector<UniversalTagsEntry> entries;
    auto dataPtr = state.loadData();
    for (const auto &[universalId, tags] : dataPtr->universalTagsMap) {
      if (universalId.starts_with(req.prefix)) {
        entries.push_back(UniversalTagsEntry::create(universalId, tags));
      }
    }
    // The map iteration order is unspecified: sort for a stable, user-friendly listing.
    std::sort(entries.begin(), entries.end(), [](const auto &a, const auto &b) {
      return a.universalId < b.universalId;
    });
    co_return ListUniversalTagsRsp::create(std::move(entries));
  };
  co_return co_await doAsPrimary(state, std::move(handler));
}
}  // namespace hf3fs::mgmtd
