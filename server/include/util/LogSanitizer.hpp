#ifndef CIG_NEXUS_UTIL_LOG_SANITIZER_HPP
#define CIG_NEXUS_UTIL_LOG_SANITIZER_HPP

#include <cstddef>
#include <string>
#include <string_view>

namespace util {

// How much of one client-supplied value a log line may show (#136).
inline constexpr std::size_t kMaxLoggedValueBytes = 128;

// How much of one exception message a log line may show. Larger, so that a
// message built around an already sanitized value (at most 4 output bytes per
// input byte, plus the marker) is not cut a second time.
inline constexpr std::size_t kMaxLoggedErrorBytes = 1024;

// Makes a string that a client can influence safe to write to a log line:
//
// - Only the first `max_bytes` bytes are kept, minus a UTF-8 character that
//   the cut would split. "...(truncated, N bytes)" follows, where N is the
//   size of the whole original string. The limit applies before escaping.
// - Control characters (C0, DEL, C1) and bytes that are not valid UTF-8 are
//   escaped as \n, \r, \t or \xNN, so the value can neither start a new log
//   line nor send an escape sequence to a terminal.
//
// A backslash is not escaped, so a second pass over a sanitized string
// changes nothing as long as it fits in `max_bytes`.
std::string sanitizeForLog(std::string_view text, std::size_t max_bytes = kMaxLoggedValueBytes);

} // namespace util

#endif // CIG_NEXUS_UTIL_LOG_SANITIZER_HPP
