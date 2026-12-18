#include "fuse/virt/StaticVirtDir.h"

#include "common/utils/StatusCode.h"

namespace hf3fs::fuse {

CoTryTask<VirtAttrs> StaticVirtDir::getattr(meta::InodeId ino, const meta::UserInfo &ui) {
  if (ino == self_.id) {
    co_return self_;
  }
  co_return co_await VirtNode::getattr(ino, ui);
}

CoTryTask<VirtAttrs> StaticVirtDir::lookup(meta::InodeId parent, const std::string &name, const meta::UserInfo &ui) {
  for (const auto &child : children_) {
    if (child.name == name) {
      co_return co_await child.node->getattr(child.id, ui);
    }
  }
  co_return co_await VirtNode::lookup(parent, name, ui);
}

CoTryTask<VirtAttrBatch> StaticVirtDir::getChildrenAttrs(std::span<const meta::InodeId> inos,
                                                         const meta::UserInfo &ui,
                                                         bool) {
  // Registered child ids are permanent, like lookup() above. Attribute
  // synthesis still belongs to each child and must run again for every page.
  VirtAttrBatch batch(inos.size());
  for (size_t i = 0; i < inos.size(); ++i) {
    for (const auto &child : children_) {
      if (child.id != inos[i]) {
        continue;
      }
      auto attrs = co_await child.node->getattr(child.id, ui);
      if (attrs.hasError() && attrs.error().code() == MetaCode::kNotFound) {
        break;
      }
      CO_RETURN_ON_ERROR(attrs);
      batch.attrs[i] = std::move(*attrs);
      break;
    }
  }
  co_return std::move(batch);
}

CoTryTask<VirtEntries> StaticVirtDir::list(meta::InodeId, const meta::UserInfo &ui) {
  auto entries = std::make_shared<std::vector<VirtEntry>>();
  entries->reserve(children_.size());
  for (const auto &child : children_) {
    auto attrs = co_await child.node->getattr(child.id, ui);
    CO_RETURN_ON_ERROR(attrs);
    entries->push_back(VirtEntry{child.name, std::move(*attrs)});
  }
  co_return entries;
}

}  // namespace hf3fs::fuse
