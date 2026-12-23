#include <catch2/catch_test_macros.hpp>

#include "protocol/OutboundLimit.hpp"

#include <cstddef>
#include <string>

using protocol::kMaxPayloadBytes;
using protocol::make_oversized_response_error;

namespace {

std::string repeat(const std::string& unit, std::size_t count) {
    std::string out;
    out.reserve(unit.size() * count);
    for (std::size_t i = 0; i < count; ++i) {
        out += unit;
    }
    return out;
}

// Bytes left for request_type's serialized content in the ERROR.
std::size_t requestTypeBudget() {
    return kMaxPayloadBytes - make_oversized_response_error("").payload.dump().size();
}

} // namespace

TEST_CASE("The oversized-response ERROR names the request it answers", "[OutboundLimit]") {
    const protocol::Message error = make_oversized_response_error("FETCH_HISTORY");
    CHECK(error.type == "ERROR");
    CHECK(error.scope == protocol::Scope::DIRECT);
    CHECK(error.payload["type"] == "ERROR");
    CHECK(error.payload["code"] == "INTERNAL_ERROR");
    CHECK(error.payload["request_type"] == "FETCH_HISTORY");
}

TEST_CASE("The oversized-response ERROR truncates request_type exactly at the limit",
          "[OutboundLimit]") {
    const std::size_t budget = requestTypeBudget();

    // Fits to the byte: kept whole.
    const std::string fits(budget, 'x');
    const protocol::Message exact = make_oversized_response_error(fits);
    CHECK(exact.payload["request_type"].get<std::string>() == fits);
    CHECK(exact.payload.dump().size() == kMaxPayloadBytes);

    // One byte more: one byte cut.
    const protocol::Message cut = make_oversized_response_error(fits + "x");
    CHECK(cut.payload["request_type"].get<std::string>() == fits);
    CHECK(cut.payload.dump().size() == kMaxPayloadBytes);
}

TEST_CASE("The oversized-response ERROR truncates by serialized size and whole characters",
          "[OutboundLimit]") {
    // Quote and backslash serialize to 2 bytes, U+0001 to 6, the others are
    // multi-byte UTF-8. The leading 'a's shift where the limit falls inside
    // a character.
    for (const std::string unit :
         {"\"", "\\", "\n", "\x01", "\xC3\xA9", "\xE2\x82\xAC", "\xF0\x9F\x98\x80"}) {
        for (std::size_t shift = 0; shift < 6; ++shift) {
            const std::string type = std::string(shift, 'a') + repeat(unit, kMaxPayloadBytes / 2);
            const protocol::Message error = make_oversized_response_error(type);

            std::string dumped;
            REQUIRE_NOTHROW(dumped = error.payload.dump()); // throws on a split character
            CHECK(dumped.size() <= kMaxPayloadBytes);
            CHECK(dumped.size() > kMaxPayloadBytes - 6); // no more cut than needed

            const std::string kept = error.payload["request_type"].get<std::string>();
            CHECK(type.compare(0, kept.size(), kept) == 0);
            CHECK((kept.size() - shift) % unit.size() == 0);
        }
    }
}
