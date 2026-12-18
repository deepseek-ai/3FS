#include "JsonOperations.h"

#include <array>
#include <fcntl.h>
#include <folly/json.h>
#include <limits>
#include <string_view>
#include <vector>

#include "meta/service/MetaOperator.h"

namespace hf3fs::meta::server {
namespace {
using Access = serde::MethodAccess;
struct OperationResult {
  folly::dynamic body;
  std::vector<InodeId> invalidatedInodes;
};
using Handler = CoTryTask<OperationResult> (*)(MetaOperator &, const JsonReq &, const folly::dynamic &);
struct Operation {
  std::string_view name;
  int64_t version;
  Access access;
  Handler handler;
};
CoTryTask<OperationResult> capabilities(MetaOperator &, const JsonReq &, const folly::dynamic &);
CoTryTask<OperationResult> chown(MetaOperator &, const JsonReq &, const folly::dynamic &);
const std::array operations{Operation{"capabilities", 1, Access::Read, capabilities},
                            Operation{"chown", 1, Access::Write, chown}};

struct Parsed {
  const Operation *operation;
  folly::dynamic args;
};
Result<Parsed> parse(const JsonReq &req) {
  RETURN_ON_ERROR(req.valid());
  try {
    auto doc = folly::parseJson(req.payload);
    if (!doc.isObject() || !doc.count("op") || !doc["op"].isString()) {
      return makeError(StatusCode::kInvalidArg, "JSON request requires a string op");
    }
    auto version = doc.getDefault("version", 1);
    auto args = doc.getDefault("args", folly::dynamic::object);
    if (!version.isInt() || !args.isObject()) {
      return makeError(StatusCode::kInvalidArg, "version must be an integer and args an object");
    }
    for (const auto &operation : operations) {
      if (doc["op"].asString() == operation.name && version.asInt() == operation.version) {
        return Parsed{&operation, std::move(args)};
      }
    }
    return makeError(StatusCode::kNotSupported, "unsupported JSON operation or version");
  } catch (const std::exception &) {
    return makeError(StatusCode::kInvalidArg, "invalid JSON request");
  }
}

CoTryTask<OperationResult> capabilities(MetaOperator &, const JsonReq &req, const folly::dynamic &) {
  folly::dynamic supported = folly::dynamic::array;
  for (const auto &op : operations) {
    supported.push_back(folly::dynamic::object("op", std::string(op.name))("version", op.version)(
        "access",
        op.access == Access::Read    ? "read"
        : op.access == Access::Write ? "write"
                                     : "admin"));
  }
  folly::dynamic result = folly::dynamic::object("version", 1)("max_request_bytes", uint64_t(JsonReq::kMaxRequestSize))(
      "max_response_bytes",
      uint64_t(JsonReq::kMaxResponseSize))("operations", std::move(supported));
  // Diagnostic: prove that the transport supplied the binding, independently of any
  // similarly named JSON fields. chown takes its target from req.inode.
  if (req.inode) result["bound_inode"] = req.inode->toHexString();
  co_return OperationResult{std::move(result), {}};
}

// An optional uid/gid argument: absent, or an integer in the uint32 range.
template <typename Id>
Result<std::optional<Id>> idArg(const folly::dynamic &args, const char *name) {
  const auto *value = args.get_ptr(name);
  if (!value) return std::optional<Id>();
  if (!value->isInt() || value->asInt() < 0 || value->asInt() > std::numeric_limits<uint32_t>::max()) {
    return makeError(StatusCode::kInvalidArg, fmt::format("{} must be an integer in [0, 2^32)", name));
  }
  return std::optional<Id>(Id(uint32_t(value->asInt())));
}

// An optional direct child entry name under the bound directory fd (fchownat with AT_SYMLINK_NOFOLLOW).
// Must be a single path component without '/' or NUL, and not "." or "..".
Result<std::optional<std::string>> nameArg(const folly::dynamic &args) {
  const auto *value = args.get_ptr("name");
  if (!value) return std::optional<std::string>();
  if (!value->isString()) return makeError(StatusCode::kInvalidArg, "name must be a string");
  auto name = value->asString();
  if (name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos ||
      name.find('\0') != std::string::npos) {
    return makeError(StatusCode::kInvalidArg, "name must be a single child entry name");
  }
  return std::optional<std::string>(std::move(name));
}

// chown(2) on an inode, with the setAttr permission rules: besides root, a user with the chown-transfer capability may
// transfer an inode it owns to another user, which FUSE can't express as the kernel requires CAP_CHOWN
// (SetAttr::chownTransfer).
CoTryTask<OperationResult> chown(MetaOperator &meta, const JsonReq &req, const folly::dynamic &args) {
  if (!req.inode) co_return makeError(StatusCode::kInvalidArg, "chown requires a bound fd");
  if (args.get_ptr("inode")) {
    co_return makeError(StatusCode::kInvalidArg, "chown does not accept an inode argument; use a bound fd");
  }
  auto name = nameArg(args);
  CO_RETURN_ON_ERROR(name);
  auto uid = idArg<Uid>(args, "uid");
  CO_RETURN_ON_ERROR(uid);
  auto gid = idArg<Gid>(args, "gid");
  CO_RETURN_ON_ERROR(gid);
  if (!*uid && !*gid) co_return makeError(StatusCode::kInvalidArg, "chown requires uid or gid");

  PathAt path = *name ? PathAt(*req.inode, Path(std::move(**name))) : PathAt(*req.inode);
  AtFlags flags = *name ? AtFlags(AT_SYMLINK_NOFOLLOW) : AtFlags();
  auto setAttr = SetAttrReq::setPermission(req.user, std::move(path), flags, *uid, *gid, std::nullopt);
  // Keep the caller's identity, request id, addresses and features for auditing and capability checks.
  static_cast<ReqBase &>(setAttr) = static_cast<const ReqBase &>(req);
  auto rsp = co_await meta.setAttr(std::move(setAttr));
  CO_RETURN_ON_ERROR(rsp);
  const auto &acl = rsp->stat.acl;
  folly::dynamic result = folly::dynamic::object("inode", rsp->stat.id.toHexString())("uid", acl.uid.toUnderType())(
      "gid",
      acl.gid.toUnderType())("perm", acl.perm.toUnderType());
  if (rsp->stat.originalOwner) result["original_owner"] = rsp->stat.originalOwner->toUnderType();
  co_return OperationResult{std::move(result), {rsp->stat.id}};
}
}  // namespace

serde::MethodAccess JsonOperations::access(const JsonReq &req) {
  auto parsed = parse(req);
  // Invalid/unknown requests are rejected without execution, even for read peers.
  return parsed ? parsed->operation->access : Access::Read;
}

CoTryTask<JsonRsp> JsonOperations::execute(MetaOperator &meta, const JsonReq &req) {
  auto parsed = parse(req);
  CO_RETURN_ON_ERROR(parsed);
  if (parsed->operation->access != Access::Read && (req.readonly || req.user.readonly || meta.config().readonly())) {
    co_return makeError(StatusCode::kReadOnlyMode);
  }
  auto result = co_await parsed->operation->handler(meta, req, parsed->args);
  CO_RETURN_ON_ERROR(result);
  std::string payload;
  try {
    payload = folly::toJson(result->body);
  } catch (const std::exception &) {
    co_return makeError(StatusCode::kIOError, "cannot serialize JSON response");
  }
  if (payload.size() > req.maxResponseSize) {
    co_return makeError(MetaCode::kFileTooLarge, "JSON response exceeds caller limit");
  }
  co_return JsonRsp(std::move(payload), std::move(result->invalidatedInodes));
}
}  // namespace hf3fs::meta::server
