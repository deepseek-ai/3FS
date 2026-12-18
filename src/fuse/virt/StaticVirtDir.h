#pragma once

#include "fuse/virt/VirtNode.h"

namespace hf3fs::fuse {

// A virtual directory with a fixed set of named children (/3fs-virt is one).
// It is itself the node serving the directory's own inode, and its children
// registration is pure dentries: (name, id) plus ownership of the child
// node. A child's attributes are the child node's business - lookup/list
// fetch them through the child's getattr, nothing is stored here.
class StaticVirtDir : public VirtNode {
 public:
  explicit StaticVirtDir(VirtAttrs self)
      : self_(std::move(self)) {}

  // Expose the child's permanent entry id (lifetime = the owned node).
  // These fixed entries need no per-entry reference counting.
  // Returns the node so mounts can be chained.
  VirtNode *addChild(std::string name, meta::InodeId id, std::unique_ptr<VirtNode> node) {
    children_.push_back(Child{std::move(name), id, std::move(node)});
    return children_.back().node.get();
  }

  // the dir itself
  CoTryTask<VirtAttrs> getattr(meta::InodeId ino, const meta::UserInfo &ui) override;
  // the children by name, attributes from their nodes
  CoTryTask<VirtAttrs> lookup(meta::InodeId parent, const std::string &name, const meta::UserInfo &ui) override;
  // the children, attributes from their nodes
  CoTryTask<VirtEntries> list(meta::InodeId ino, const meta::UserInfo &ui) override;
  CoTryTask<VirtAttrBatch> getChildrenAttrs(std::span<const meta::InodeId> inos,
                                            const meta::UserInfo &ui,
                                            bool retain) override;

 private:
  VirtAttrs self_;
  struct Child {
    std::string name;
    meta::InodeId id;
    std::unique_ptr<VirtNode> node;
  };
  std::vector<Child> children_;
};
}  // namespace hf3fs::fuse
