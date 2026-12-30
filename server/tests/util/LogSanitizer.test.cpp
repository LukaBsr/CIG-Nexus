#include <catch2/catch_test_macros.hpp>

#include "util/LogSanitizer.hpp"

#include <string>

using util::kMaxLoggedErrorBytes;
using util::kMaxLoggedValueBytes;
using util::sanitizeForLog;

// #136: what a client-supplied value may look like in a log line.

TEST_CASE("sanitizeForLog leaves short printable text unchanged", "[LogSanitizer]") {
    CHECK(sanitizeForLog("").empty());
    CHECK(sanitizeForLog("CHAT_MESSAGE") == "CHAT_MESSAGE");
    CHECK(sanitizeForLog(R"(quote " and backslash \)") == R"(quote " and backslash \)");
    // 2, 3 and 4 byte characters: e acute, euro sign, an emoji.
    CHECK(sanitizeForLog("\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80") ==
          "\xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80");
}

TEST_CASE("sanitizeForLog truncates past the limit and states the original size",
          "[LogSanitizer]") {
    const std::string at_limit(kMaxLoggedValueBytes, 'a');
    CHECK(sanitizeForLog(at_limit) == at_limit);
    CHECK(sanitizeForLog(at_limit + "a") == at_limit + "...(truncated, 129 bytes)");
    CHECK(sanitizeForLog(std::string(1024 * 1024, 'a')) ==
          at_limit + "...(truncated, 1048576 bytes)");
    CHECK(sanitizeForLog("abcdef", 4) == "abcd...(truncated, 6 bytes)");
    CHECK(sanitizeForLog("a", 0) == "...(truncated, 1 bytes)");
}

TEST_CASE("sanitizeForLog never cuts inside a UTF-8 character", "[LogSanitizer]") {
    const std::string emoji = "\xF0\x9F\x98\x80";
    // The 4 byte character ends exactly at the limit, then 1 to 3 bytes past it.
    CHECK(sanitizeForLog(std::string(124, 'a') + emoji) == std::string(124, 'a') + emoji);
    for (std::size_t prefix = 125; prefix <= 127; ++prefix) {
        const std::string head(prefix, 'a');
        CHECK(sanitizeForLog(head + emoji) ==
              head + "...(truncated, " + std::to_string(prefix + 4) + " bytes)");
    }
}

TEST_CASE("sanitizeForLog escapes control characters", "[LogSanitizer]") {
    CHECK(sanitizeForLog("a\r\nForged log line\t") == R"(a\r\nForged log line\t)");
    CHECK(sanitizeForLog("\x1B[31mred") == R"(\x1b[31mred)");
    CHECK(sanitizeForLog(std::string("a\0b", 3)) == R"(a\x00b)");
    CHECK(sanitizeForLog("\x7F") == R"(\x7f)");
    // C1: U+009B, then U+00A0, the first character after the C1 range.
    CHECK(sanitizeForLog("\xC2\x9B") == R"(\xc2\x9b)");
    CHECK(sanitizeForLog("\xC2\xA0") == "\xC2\xA0");
}

TEST_CASE("sanitizeForLog escapes bytes that are not valid UTF-8", "[LogSanitizer]") {
    CHECK(sanitizeForLog("\x80") == R"(\x80)");                 // stray continuation
    CHECK(sanitizeForLog("\xC3") == R"(\xc3)");                 // cut sequence
    CHECK(sanitizeForLog("\xE2\x82z") == R"(\xe2\x82z)");       // cut, then ASCII
    CHECK(sanitizeForLog("\xC0\x8A") == R"(\xc0\x8a)");         // overlong newline
    CHECK(sanitizeForLog("\xED\xA0\x80") == R"(\xed\xa0\x80)"); // surrogate
    CHECK(sanitizeForLog("\xFF") == R"(\xff)");
}

TEST_CASE("sanitizeForLog output is bounded and stable under a second pass", "[LogSanitizer]") {
    // Worst case: every kept byte becomes a 4 byte escape.
    const std::string once = sanitizeForLog(std::string(1024 * 1024, '\x01'));
    CHECK(once.size() ==
          4 * kMaxLoggedValueBytes + std::string("...(truncated, 1048576 bytes)").size());
    const std::string message = "Unknown message type: " + once;
    REQUIRE(message.size() <= kMaxLoggedErrorBytes);
    CHECK(sanitizeForLog(message, kMaxLoggedErrorBytes) == message);
}
