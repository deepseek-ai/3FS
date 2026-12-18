#pragma once

#include "MetadataRequestObserver.h"

struct fuse_req;
struct fuse_entry_param;

namespace hf3fs::fuse {
MetadataRequestObserver::Ticket observeLookup(MetadataRequestObserver &observer,
                                              fuse_req *req,
                                              uint64_t parent,
                                              const char *name,
                                              SteadyTime arrival);
MetadataRequestObserver::Ticket observeGetattr(MetadataRequestObserver &observer,
                                               fuse_req *req,
                                               uint64_t ino,
                                               SteadyTime arrival);

// Handler coroutines own tickets by value. Awaited helpers borrow this pointer;
// nullptr leaves replies from other operations unobserved.
int observedReplyEntry(fuse_req *req, const fuse_entry_param *entry, MetadataRequestObserver::Ticket *ticket);
int observedReplyAttr(fuse_req *req, const struct stat *attr, double timeout, MetadataRequestObserver::Ticket *ticket);
int observedReplyError(fuse_req *req, int error, MetadataRequestObserver::Ticket *ticket);
}  // namespace hf3fs::fuse
