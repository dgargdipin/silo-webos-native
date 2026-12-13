#pragma once

#include <string>
#include <string_view>

namespace media {

// Credential-safe rendering for logs, status lines and debug state.
// Scheme, host, port and path survive; userinfo is dropped and every query
// value becomes "***" while parameter names are kept. Malformed input is
// returned redacted-but-intact rather than throwing.
std::string redactUri(std::string_view uri);

// Applies redactUri to every URI-shaped token inside a free-form line.
std::string redactText(std::string_view text);

} // namespace media
