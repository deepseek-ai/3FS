#pragma once

#include "Serde.h"
#include "common/utils/Result.h"

namespace hf3fs::serde {

template <Serializable T, class S = std::string_view>
class Lazy {
 public:
  Result<Void> deserialize() {
    if (!deserialized_) {
      RETURN_AND_LOG_ON_ERROR(serde::deserialize(inner, s_));
      s_ = {};
      deserialized_ = true;
    }
    return Void{};
  }

  bool deserialized() const { return deserialized_; }

  T &operator*() { return inner; }
  const T &operator*() const { return inner; }
  T *operator->() { return &inner; }
  const T *operator->() const { return &inner; }

 private:
  friend struct SerdeMethod<Lazy<T, S>>;
  SERDE_STRUCT_FIELD(inner, T{});
  S s_{};
  bool deserialized_ = true;
};

template <Serializable T, class S>
struct SerdeMethod<Lazy<T, S>> {
  static Result<Void> deserialize(auto &lazy, auto &&in) {
    lazy.deserialized_ = false;
    return serde::deserialize(lazy.s_, in);
  }
};

}  // namespace hf3fs::serde
