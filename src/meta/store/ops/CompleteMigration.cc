#include <algorithm>
#include <folly/Math.h>
#include <folly/logging/xlog.h>
#include <memory>

#include "common/kv/ITransaction.h"
#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "fbs/meta/Common.h"
#include "fbs/meta/Schema.h"
#include "fbs/meta/Service.h"
#include "meta/store/MetaStore.h"
#include "meta/store/Operation.h"
#include "meta/store/Utils.h"

namespace hf3fs::meta::server {

class CompleteMigrationOp : public Operation<CompleteMigrationRsp> {
 public:
  CompleteMigrationOp(MetaStore &meta, const CompleteMigrationReq &req)
      : Operation<CompleteMigrationRsp>(meta),
        req_(req) {}

  CoTryTask<CompleteMigrationRsp> run(IReadWriteTransaction &txn) override {
    CO_RETURN_ON_ERROR(req_.valid());

    auto inode = (co_await Inode::load(txn, req_.inode)).then(checkMetaFound<Inode>);
    CO_RETURN_ON_ERROR(inode);
    CO_RETURN_ON_ERROR(req_.checkInodeFeatures(*inode));
    CO_RETURN_ON_ERROR(inode->acl.checkPermission(req_.user, AccessType::WRITE));

    if (!inode->isFile()) {
      co_return makeError(MetaCode::kNotFile, fmt::format("{} is not file", inode->id));
    }

    if (inode->asFile().secondaryLayoutStatus != SecondaryLayoutStatus::MIGRATING) {
      co_return makeError(
          MetaCode::kMigrationFailed,
          fmt::format("{} is not migrating, status {}", inode->id, int(inode->asFile().secondaryLayoutStatus)));
    }

    if (!inode->asFile().secondaryLayout.has_value()) {
      XLOGF(DFATAL, "{} is migrating, but no secondary layout found", *inode);
      co_return makeError(MetaCode::kFoundBug,
                          fmt::format("{} is migrating, but no secondary layout found", inode->id));
    }
    if (inode->asFile().dynStripe) {
      // Migration writes the secondary layout without a separate authorization watermark.
      // Keep the full range queryable, including sparse data and the stale old layout.
      inode->asFile().dynStripe = inode->asFile().secondaryLayout->stripeSize;
    }

    inode->asFile().secondaryLayoutStatus = SecondaryLayoutStatus::STALE;
    std::swap(inode->asFile().secondaryLayout.value(), inode->asFile().layout);
    CO_RETURN_ON_ERROR(co_await inode->store(txn));
    co_return CompleteMigrationRsp();
  }

 private:
  const CompleteMigrationReq &req_;
};

MetaStore::OpPtr<CompleteMigrationRsp> MetaStore::completeMigration(const CompleteMigrationReq &req) {
  return std::make_unique<CompleteMigrationOp>(*this, req);
}
}  // namespace hf3fs::meta::server