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

class StartMigrationOp : public Operation<StartMigrationRsp> {
 public:
  StartMigrationOp(MetaStore &meta, const StartMigrationReq &req)
      : Operation<StartMigrationRsp>(meta),
        req_(req) {}

  CoTryTask<StartMigrationRsp> run(IReadWriteTransaction &txn) override {
    CO_RETURN_ON_ERROR(req_.valid());
    CO_RETURN_ON_ERROR(req_.checkLayoutFeatures(req_.layout));

    auto inode = (co_await Inode::load(txn, req_.inode)).then(checkMetaFound<Inode>);
    CO_RETURN_ON_ERROR(inode);
    CO_RETURN_ON_ERROR(req_.checkInodeFeatures(*inode));
    CO_RETURN_ON_ERROR(inode->acl.checkPermission(req_.user, AccessType::WRITE));

    if (inode->nlink == 0) {
      co_return makeError(MetaCode::kNotFound, fmt::format("{} not found", inode->id));
    }

    if (!inode->isFile()) {
      co_return makeError(MetaCode::kNotFile, fmt::format("{} is not file", inode->id));
    }

    if (inode->hasLazyEof()) {
      co_return makeError(StatusCode::kNotSupported, "layout migration is not supported for lazy EOF files");
    }

    if (inode->asFile().secondaryLayoutStatus != SecondaryLayoutStatus::INVALID) {
      co_return makeError(
          MetaCode::kMigrationFailed,
          fmt::format("{} is migrating, status {}", inode->id, int(inode->asFile().secondaryLayoutStatus)));
    }

    auto exists = co_await FileSession::checkExists(txn, inode->id);
    CO_RETURN_ON_ERROR(exists);

    if (*exists) {
      co_return makeError(MetaCode::kMigrationFailed, fmt::format("{} still has write session", inode->id));
    }

    auto nextLayoutVersion = ((uint32_t)inode->asFile().layout.version + 1) % std::numeric_limits<int16_t>::max();
    inode->asFile().secondaryLayoutStatus = SecondaryLayoutStatus::MIGRATING;
    inode->asFile().secondaryLayout = req_.layout;
    // Persisting a progressive secondary layout also crosses the irreversible format
    // upgrade boundary; downgrades are unsupported before copy/completion as well.
    inode->asFile().secondaryLayout->resolveProgressiveStripeDisable();
    inode->asFile().secondaryLayout->version = LayoutVersion(nextLayoutVersion);
    if (!inode->asFile().secondaryLayout->empty()) {
      CO_RETURN_ON_ERROR(co_await chainAlloc().checkLayoutValid(inode->asFile().secondaryLayout.value()));
    } else {
      CO_RETURN_ON_ERROR(co_await chainAlloc().allocateChainsForLayout(inode->asFile().secondaryLayout.value()));
    }
    CO_RETURN_ON_ERROR(co_await inode->store(txn));
    co_return StartMigrationRsp();
  }

 private:
  const StartMigrationReq &req_;
};

MetaStore::OpPtr<StartMigrationRsp> MetaStore::startMigration(const StartMigrationReq &req) {
  return std::make_unique<StartMigrationOp>(*this, req);
}
}  // namespace hf3fs::meta::server