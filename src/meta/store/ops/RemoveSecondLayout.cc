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

class RemoveSecondLayoutOp : public Operation<RemoveSecondLayoutRsp> {
 public:
  RemoveSecondLayoutOp(MetaStore &meta, const RemoveSecondLayoutReq &req)
      : Operation<RemoveSecondLayoutRsp>(meta),
        req_(req) {}

  CoTryTask<RemoveSecondLayoutRsp> run(IReadWriteTransaction &txn) override {
    CO_RETURN_ON_ERROR(req_.valid());

    auto inode = (co_await Inode::load(txn, req_.inode)).then(checkMetaFound<Inode>);
    CO_RETURN_ON_ERROR(inode);
    CO_RETURN_ON_ERROR(req_.checkInodeFeatures(*inode));
    CO_RETURN_ON_ERROR(inode->acl.checkPermission(req_.user, AccessType::WRITE));

    if (!inode->isFile()) {
      co_return makeError(MetaCode::kNotFile, fmt::format("{} is not file", inode->id));
    }

    if (inode->asFile().secondaryLayoutStatus != SecondaryLayoutStatus::STALE) {
      co_return makeError(
          MetaCode::kMigrationFailed,
          fmt::format("{} is not migrated, status {}", inode->id, int(inode->asFile().secondaryLayoutStatus)));
    }

    inode->asFile().secondaryLayoutStatus = SecondaryLayoutStatus::INVALID;
    inode->asFile().secondaryLayout = std::nullopt;
    CO_RETURN_ON_ERROR(co_await inode->store(txn));
    co_return RemoveSecondLayoutRsp();
  }

 private:
  const RemoveSecondLayoutReq &req_;
};

MetaStore::OpPtr<RemoveSecondLayoutRsp> MetaStore::removeSecondLayout(const RemoveSecondLayoutReq &req) {
  return std::make_unique<RemoveSecondLayoutOp>(*this, req);
}
}  // namespace hf3fs::meta::server