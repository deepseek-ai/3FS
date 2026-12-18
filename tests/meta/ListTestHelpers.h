#pragma once

#include <string_view>
#include <vector>

#include "common/utils/Coroutine.h"
#include "common/utils/Result.h"
#include "common/utils/String.h"
#include "fbs/meta/Service.h"

namespace hf3fs::meta::test {

// Lists a directory completely in pages, as the FUSE client does: `page(prev)`
// issues one list request after the name `prev` and yields something with
// `entries`, `inodes` and `more`.
template <typename Page>
CoTryTask<ListRsp> listAll(Page page) {
  ListRsp all;
  String prev;
  for (;;) {
    auto result = co_await page(prev);
    CO_RETURN_ON_ERROR(result);
    if (result->more && result->entries.empty())
      co_return makeError(StatusCode::kDataCorruption, "empty list page claims more entries");
    for (auto &entry : result->entries) all.entries.push_back(std::move(entry));
    for (auto &inode : result->inodes) all.inodes.push_back(std::move(inode));
    if (!result->more) co_return all;
    prev = all.entries.back().name;
  }
}

// Entry names of any list result (ListRsp, MetaCache::ListPage) in order.
template <typename Page>
std::vector<String> namesOf(const Page &page) {
  std::vector<String> names;
  names.reserve(page.entries.size());
  for (const auto &entry : page.entries) names.push_back(entry.name);
  return names;
}

}  // namespace hf3fs::meta::test
