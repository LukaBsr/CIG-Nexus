#include "protocol/OutboundLimit.hpp"

#include "protocol/MessageBuilders.hpp"

namespace protocol {

namespace {

// Bytes nlohmann's dump() writes for one byte of a string: control
// characters and the two reserved ones are escaped, the rest is copied.
std::size_t serializedSize(unsigned char c) {
    switch (c) {
    case '"':
    case '\\':
    case '\b':
    case '\f':
    case '\n':
    case '\r':
    case '\t':
        return 2;
    default:
        return c < 0x20 ? 6 : 1; // \u00XX
    }
}

// The longest prefix of `text` that serializes to at most `budget` bytes and
// does not end inside a UTF-8 sequence (dump() throws on one that does).
std::string truncateToSerializedSize(const std::string& text, std::size_t budget) {
    std::size_t used = 0;
    std::size_t end = 0;
    while (end < text.size()) {
        const std::size_t cost = serializedSize(static_cast<unsigned char>(text[end]));
        if (cost > budget - used) {
            break;
        }
        used += cost;
        ++end;
    }
    // 10xxxxxx is a continuation byte: back up to the start of its character.
    while (end > 0 && end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0) == 0x80) {
        --end;
    }
    return text.substr(0, end);
}

} // namespace

Message make_oversized_response_error(const std::string& request_type) {
    Message error =
        make_error_message("INTERNAL_ERROR", "Response exceeds the 1 MiB frame size limit");
    tag_error_with_request_type(error, "");
    const std::size_t envelope = error.payload.dump().size();
    tag_error_with_request_type(
        error, truncateToSerializedSize(request_type, kMaxPayloadBytes - envelope));
    return error;
}

} // namespace protocol
