#pragma once

#include "common/utils/MagicEnum.hpp"
#include "fmt/core.h"

namespace hf3fs {

template <typename T>
concept is_enum = std::is_enum_v<T>;

}

FMT_BEGIN_NAMESPACE

template <hf3fs::is_enum T>
struct formatter<T> : formatter<std::string_view> {
  template <typename FormatContext>
  auto format(const T &t, FormatContext &ctx) const {
    using E = std::decay_t<T>;
    return fmt::format_to(ctx.out(),
                          "{}",
                          magic_enum::enum_name<E, magic_enum::as_flags<magic_enum::detail::is_flags_v<E>>>(t));
  }
};

FMT_END_NAMESPACE
