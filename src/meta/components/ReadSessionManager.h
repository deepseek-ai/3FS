#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "fbs/meta/Service.h"
#include "meta/components/ReadSessionConfig.h"
#include "meta_cache_directory/common/SerdeService.h"

namespace hf3fs::meta_cache_directory::client {
class ReadSessionClient;
}  // namespace hf3fs::meta_cache_directory::client

namespace hf3fs::meta::server {

using ReadSessionState = meta_cache_directory::ReadSessionState;

// Meta keeps no read-session state. Client reports and GC queries are split by
// shard and forwarded to the meta cache directory instance that owns each inode.
// Without a directory client (tests, or no cache support) every request reports
// kReadSessionNotReady, so read-protected GC pauses instead of guessing.
class ReadSessionManager {
 public:
  struct CheckResult {
    // Aligned with the checked inodes; nullopt when the owner could not answer.
    std::vector<std::optional<ReadSessionState>> states;
  };

  ReadSessionManager(const ReadSessionConfig &config, meta_cache_directory::client::ReadSessionClient *client);

  // TTL rounded up to whole seconds; it must match the directory's.
  uint32_t ttlSeconds() const;

  CoTryTask<ReportReadSessionsRsp> report(const ReportReadSessionsReq &req);
  // Served for Meta peers of the previous release, whose GC still broadcasts queries.
  // Fails unless every inode has an answer.
  CoTryTask<QueryReadSessionsRsp> query(const QueryReadSessionsReq &req);
  // Fails only when no inode has an answer.
  CoTryTask<CheckResult> check(std::vector<InodeId> inodes);

 private:
  const ReadSessionConfig &config_;
  meta_cache_directory::client::ReadSessionClient *client_;
};

}  // namespace hf3fs::meta::server
