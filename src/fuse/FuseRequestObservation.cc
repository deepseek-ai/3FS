#include "FuseRequestObservation.h"

#include <cerrno>
#include <folly/hash/Hash.h>
#include <string_view>

#include "FuseRequestContext.h"

#define FUSE_USE_VERSION 312
#include "fuse_lowlevel.h"

namespace hf3fs::fuse {
MetadataRequestObserver::Ticket observeLookup(MetadataRequestObserver &observer,
                                              fuse_req *req,
                                              uint64_t parent,
                                              const char *name,
                                              SteadyTime arrival) {
  const auto ctx = getRequestContext(req);
  return observer.begin(MetadataRequestObserver::Op::Lookup,
                        folly::hash::hash_combine(parent, std::string_view(name), ctx.uid, ctx.gid),
                        arrival);
}

MetadataRequestObserver::Ticket observeGetattr(MetadataRequestObserver &observer,
                                               fuse_req *req,
                                               uint64_t ino,
                                               SteadyTime arrival) {
  const auto ctx = getRequestContext(req);
  return observer.begin(MetadataRequestObserver::Op::Getattr,
                        folly::hash::hash_combine(ino, ctx.uid, ctx.gid),
                        arrival);
}

int observedReplyEntry(fuse_req *req, const fuse_entry_param *entry, MetadataRequestObserver::Ticket *ticket) {
  if (ticket) ticket->finish(entry->ino ? 0 : ENOENT, entry->attr.st_mode);
  return fuse_reply_entry(req, entry);
}

int observedReplyAttr(fuse_req *req, const struct stat *attr, double timeout, MetadataRequestObserver::Ticket *ticket) {
  if (ticket) ticket->finish(0, attr->st_mode);
  return fuse_reply_attr(req, attr, timeout);
}

int observedReplyError(fuse_req *req, int error, MetadataRequestObserver::Ticket *ticket) {
  if (ticket) ticket->finish(error);
  return fuse_reply_err(req, error);
}
}  // namespace hf3fs::fuse
