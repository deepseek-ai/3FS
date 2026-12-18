#pragma once

#include <array>
#include <string>
#include <type_traits>
#include <utility>

#include "common/utils/TypeTraits.h"
#include "fbs/storage/Common.h"

namespace hf3fs::storage::client::detail {

// Audited opaque wire values, not request exemptions. Do not add a request or a
// wrapper containing an RDMA descriptor here to silence a failed safety check.
// Changes to these types' custom serialization still require manual RDMA review.
template <typename T>
inline constexpr bool kRemoteBufferFreeWireValue =
    std::is_same_v<T, Void> || std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view> ||
    std::is_same_v<T, flat::Token> || std::is_same_v<T, ChunkId> || std::is_same_v<T, ETag> ||
    std::is_same_v<T, Uuid> || std::is_same_v<T, Size> || std::is_same_v<T, UtcTime>;

// RDMARemoteBuf is the remote-memory descriptor used by current business RPCs.
// If another remote descriptor type is introduced, extend this check explicitly.
// Proves absence of remote RDMA descriptors in serialized field types, independent
// of values (an empty vector/optional is not proof). Unknown types, custom
// serializers and recursive type cycles fail closed. This is only a guard for
// the explicit message-only RPC list, never a way to automatically exempt RPCs.
template <typename Type, typename... Seen>
consteval bool definitelyNoRdmaRemoteBuffer() {
  using T = std::remove_cvref_t<Type>;
  if constexpr (std::is_same_v<T, net::RDMARemoteBuf> || (std::is_same_v<T, Seen> || ...)) {
    return false;
  } else if constexpr (!kRemoteBufferFreeWireValue<T> &&
                       (
                           requires(const T &value, serde::Out<std::string> &out) {
                             serde::SerdeMethod<T>::serialize(value, out);
                           } ||
                           requires(const T &value) { serde::SerdeMethod<T>::serdeTo(value); })) {
    // Custom binary serialization takes precedence over the reflected fields.
    return false;
  } else if constexpr (serde::SerdeType<T>) {
    return []<size_t... I>(std::index_sequence<I...>) {
      return (definitelyNoRdmaRemoteBuffer<decltype(std::declval<T>().*serde::getter<T, I>()), Seen..., T>() && ...);
    }(std::make_index_sequence<serde::count<T>()>{});
  } else if constexpr (std::is_array_v<T>) {
    return definitelyNoRdmaRemoteBuffer<std::remove_extent_t<T>, Seen..., T>();
  } else if constexpr (is_linear_container_v<T> || is_map_v<T> || is_optional_v<T>) {
    return definitelyNoRdmaRemoteBuffer<typename T::value_type, Seen..., T>();
  } else if constexpr (is_smart_ptr_v<T>) {
    return definitelyNoRdmaRemoteBuffer<typename T::element_type, Seen..., T>();
  } else if constexpr (is_pair_v<T>) {
    return definitelyNoRdmaRemoteBuffer<typename T::first_type, Seen..., T>() &&
           definitelyNoRdmaRemoteBuffer<typename T::second_type, Seen..., T>();
  } else if constexpr (is_variant_v<T>) {
    return []<size_t... I>(std::index_sequence<I...>) {
      return (definitelyNoRdmaRemoteBuffer<std::variant_alternative_t<I, T>, Seen..., T>() && ...);
    }(std::make_index_sequence<std::variant_size_v<T>>{});
  } else if constexpr (is_specialization_of_v<T, StrongTypedef>) {
    return definitelyNoRdmaRemoteBuffer<typename T::UnderlyingType, Seen..., T>();
  } else {
    // In particular, is_serde_copyable, trivial copyability, string conversions
    // and lack of reflection do NOT establish that an arbitrary class is safe.
    return std::is_arithmetic_v<T> || std::is_enum_v<T> || kRemoteBufferFreeWireValue<T>;
  }
}

}  // namespace hf3fs::storage::client::detail
