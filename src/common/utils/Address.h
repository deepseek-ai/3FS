#pragma once

#include <algorithm>
#include <cstdint>
#include <fmt/core.h>
#include <folly/IPAddressV4.h>
#include <folly/SocketAddress.h>
#include <folly/hash/Hash.h>
#include <folly/small_vector.h>
#include <scn/scn.h>
#include <span>
#include <utility>

#include "common/utils/MagicEnum.hpp"
#include "common/utils/RDMAAffinity.h"
#include "common/utils/Result.h"

namespace hf3fs::net {

constexpr const char *kUnixDomainSocketPrefix[] = {nullptr, "/tmp/domain_socket.", "/tmp/hf3fs_kv_sock."};

struct Address {
  uint32_t ip{};
  uint16_t port{};
  enum Type : uint16_t { TCP, RDMA, IPoIB, LOCAL, UNIX };
  Type type = Type::TCP;
  using is_serde_copyable = void;

  explicit Address(uint64_t addr = 0) { *reinterpret_cast<uint64_t *>(this) = addr; }
  Address(uint32_t ip, uint16_t port, Type type)
      : ip(ip),
        port(port),
        type(type) {}

  bool isTCP() const { return type == Type::TCP || type == Type::IPoIB || type == Type::LOCAL || type == Type::UNIX; }
  bool isRDMA() const { return type == Type::RDMA; }
  bool isUNIX() const { return type == Type::UNIX; }

  bool operator==(const Address &other) const { return uint64_t(*this) == uint64_t(other); }

  Address tcp() { return Address{ip, port, Type::TCP}; }

  operator uint64_t() const { return *reinterpret_cast<const uint64_t *>(this); }
  uint64_t ipAndPort() const {
    static_assert(TCP == 0);
    // Normalize address type to TCP (0) for comparison purposes
    // This allows comparing addresses regardless of their transport type
    // Used for detecting invalid addresses (0.0.0.0:0) across different protocols
    auto v = *this;
    v.type = TCP;
    return v;
  }
  std::string str() const {
    auto &arr = *reinterpret_cast<const std::array<uint8_t, 4> *>(this);
    return fmt::format("{}://{}.{}.{}.{}:{}", magic_enum::enum_name(type), arr[0], arr[1], arr[2], arr[3], port);
  }
  std::string toString() const { return str(); }
  std::string serdeToReadable() const { return toString(); }
  std::string ipStr() const {
    auto &arr = *reinterpret_cast<const std::array<uint8_t, 4> *>(this);
    return fmt::format("{}.{}.{}.{}", arr[0], arr[1], arr[2], arr[3]);
  }
  Result<std::string> domainSocketPath() const {
    if (UNLIKELY(type != Type::UNIX)) {
      return makeError(StatusCode::kInvalidFormat, "invalid type: {} != UNIX", type);
    }
    if (UNLIKELY(ip == 0 || ip >= sizeof(kUnixDomainSocketPrefix) / sizeof(kUnixDomainSocketPrefix[0]))) {
      return makeError(StatusCode::kInvalidFormat, "invalid ip: {}", ip);
    }
    return fmt::format("{}{}", kUnixDomainSocketPrefix[ip], port);
  }

  folly::SocketAddress toFollyAddress() const {
    if (UNLIKELY(type == Type::UNIX)) {
      folly::SocketAddress ret;
      auto result = domainSocketPath();
      if (LIKELY(bool(result))) {
        ret.setFromPath(*result);
      }
      return ret;
    }
    return folly::SocketAddress{folly::IPAddressV4::fromLong(ip).toAddr(), port};
  }
  folly::IPAddressV4 toFollyIP() const { return folly::IPAddressV4::fromLong(ip); }

  static Address fromFollyAddress(const folly::SocketAddress &follyAddr, Type type) {
    auto IPAddr = follyAddr.getIPAddress();
    return Address{IPAddr.isV4() ? IPAddr.asV4().toLong() : 0, follyAddr.getPort(), type};
  }

  static Address fromString(std::string_view sv, Type type) {
    Address addr(0, 0, type);
    auto &arr = *reinterpret_cast<std::array<uint8_t, 4> *>(&addr);
    auto r = scn::scan(sv, "{}.{}.{}.{}:{}", arr[0], arr[1], arr[2], arr[3], addr.port);
    return r ? addr : Address{};
  }

  static Address fromString(std::string_view sv) {
    constexpr std::string_view delimiter = "://";
    auto pos = sv.find(delimiter);
    if (pos != sv.npos) {
      auto addressType = sv.substr(0, pos);
      auto opt = magic_enum::enum_cast<Type>(addressType, magic_enum::case_insensitive);
      if (opt) {
        return fromString(sv.substr(pos + delimiter.size()), *opt);
      }
    }
    return fromString(sv, Type::TCP);
  }

  static Result<Address> from(std::string_view sv) {
    auto addr = fromString(sv);
    if (UNLIKELY(!addr)) {
      return makeError(StatusCode::kInvalidFormat, "invalid address: {}", sv);
    }
    return addr;
  }

  static Result<Address> serdeFromReadable(std::string_view sv) { return from(sv); }
};
static_assert(sizeof(Address) == sizeof(uint64_t), "sizeof(Address) != sizeof(uint64_t)");

// A canonical sorted list of equivalent addresses that all point to the same
// server (e.g. one address per NIC). Insertion order does not affect identity or
// connection preference; callers must consistently supply the complete list.
// Invalid (0.0.0.0:0) addresses and duplicates are dropped on insertion.
struct AddressList {
  AddressList() = default;
  /* implicit */ AddressList(Address addr) { push(addr); }
  AddressList(std::initializer_list<Address> list) {
    for (auto addr : list) {
      push(addr);
    }
  }

  static AddressList from(std::span<const Address> list) {
    AddressList addrs;
    for (auto addr : list) {
      addrs.push(addr);
    }
    return addrs;
  }

  void push(Address addr) {
    if (addr.ipAndPort() == 0) {
      return;
    }
    auto it = std::lower_bound(addrs_.begin(), addrs_.end(), addr, [](Address lhs, Address rhs) {
      return uint64_t(lhs) < uint64_t(rhs);
    });
    if (it == addrs_.end() || *it != addr) {
      addrs_.insert(it, addr);
    }
  }

  bool empty() const { return addrs_.empty(); }
  size_t size() const { return addrs_.size(); }
  // Return the first address in canonical order, or an invalid address if empty.
  Address front() const { return addrs_.empty() ? Address{} : addrs_.front(); }
  Address operator[](size_t idx) const { return addrs_[idx]; }
  auto begin() const { return addrs_.begin(); }
  auto end() const { return addrs_.end(); }
  bool contains(Address addr) const { return std::find(addrs_.begin(), addrs_.end(), addr) != addrs_.end(); }
  // Part of the connection pool key, not the TCP negotiation endpoint.
  RDMAAffinity affinity;
  bool operator==(const AddressList &other) const = default;

  AddressList tcp() const {
    AddressList addrs;
    for (auto addr : addrs_) {
      addrs.push(addr.tcp());
    }
    return addrs;
  }

  std::string str() const {
    if (addrs_.size() == 1) {
      return addrs_.front().str();
    }
    std::string out = "[";
    for (size_t i = 0; i < addrs_.size(); ++i) {
      if (i != 0) {
        out += ", ";
      }
      out += addrs_[i].str();
    }
    out += "]";
    return out;
  }
  std::string toString() const { return str(); }

 private:
  folly::small_vector<Address, 4> addrs_;
};

}  // namespace hf3fs::net

template <>
struct std::hash<hf3fs::net::Address> {
  size_t operator()(const hf3fs::net::Address &addr) const { return folly::hash::twang_mix64(addr); }
};

template <>
struct std::hash<hf3fs::net::AddressList> {
  size_t operator()(const hf3fs::net::AddressList &addrs) const {
    size_t hash = addrs.affinity.required ? addrs.affinity.key() : 0;
    for (auto addr : addrs) {
      hash = folly::hash::hash_combine(hash, uint64_t(addr));
    }
    return hash;
  }
};

FMT_BEGIN_NAMESPACE

template <>
struct formatter<hf3fs::net::Address> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::net::Address &address, FormatContext &ctx) const {
    return formatter<std::string_view>::format(address.str(), ctx);
  }
};

template <>
struct formatter<hf3fs::net::AddressList> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const hf3fs::net::AddressList &addrs, FormatContext &ctx) const {
    return formatter<std::string_view>::format(addrs.str(), ctx);
  }
};

FMT_END_NAMESPACE
