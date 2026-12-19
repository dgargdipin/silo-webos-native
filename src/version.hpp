#pragma once

#include <string_view>

#include "silo_build_identity.hpp"

namespace silo {
inline constexpr std::string_view version() noexcept { return build_identity::version; }
inline constexpr std::string_view commit() noexcept { return build_identity::commit; }
} // namespace silo
