#include "util/LogSanitizer.hpp"

namespace util {

namespace {

unsigned char byteAt(std::string_view text, std::size_t pos) {
    return static_cast<unsigned char>(text[pos]);
}

// Length of the valid UTF-8 character starting at `pos`, 0 if there is none
// (stray continuation byte, overlong form, surrogate, cut sequence, ...).
std::size_t utf8CharLength(std::string_view text, std::size_t pos) {
    const unsigned char lead = byteAt(text, pos);
    if (lead < 0x80) {
        return 1;
    }

    std::size_t length = 0;
    // The range of the second byte is what excludes overlong forms,
    // surrogates and anything above U+10FFFF.
    unsigned char second_min = 0x80;
    unsigned char second_max = 0xBF;
    if (lead >= 0xC2 && lead <= 0xDF) {
        length = 2;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
        length = 3;
        second_min = lead == 0xE0 ? 0xA0 : 0x80;
        second_max = lead == 0xED ? 0x9F : 0xBF;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
        length = 4;
        second_min = lead == 0xF0 ? 0x90 : 0x80;
        second_max = lead == 0xF4 ? 0x8F : 0xBF;
    } else {
        return 0;
    }

    if (length > text.size() - pos || byteAt(text, pos + 1) < second_min ||
        byteAt(text, pos + 1) > second_max) {
        return 0;
    }
    for (std::size_t i = 2; i < length; ++i) {
        if ((byteAt(text, pos + i) & 0xC0) != 0x80) {
            return 0;
        }
    }
    return length;
}

bool isControl(std::string_view text, std::size_t pos, std::size_t length) {
    const unsigned char first = byteAt(text, pos);
    if (length == 1) {
        return first < 0x20 || first == 0x7F;
    }
    // C1 controls, U+0080 to U+009F: some terminals act on them (U+009B is
    // the one-character form of ESC [).
    return length == 2 && first == 0xC2 && byteAt(text, pos + 1) < 0xA0;
}

void appendEscapedByte(std::string& out, unsigned char byte) {
    constexpr char kHex[] = "0123456789abcdef";
    switch (byte) {
    case '\n':
        out += "\\n";
        break;
    case '\r':
        out += "\\r";
        break;
    case '\t':
        out += "\\t";
        break;
    default:
        out += "\\x";
        out += kHex[byte >> 4];
        out += kHex[byte & 0x0F];
    }
}

} // namespace

std::string sanitizeForLog(std::string_view text, std::size_t max_bytes) {
    std::string out;
    std::size_t pos = 0;
    while (pos < text.size()) {
        const std::size_t length = utf8CharLength(text, pos);
        const std::size_t consumed = length == 0 ? 1 : length;
        if (consumed > max_bytes - pos) {
            return out + "...(truncated, " + std::to_string(text.size()) + " bytes)";
        }

        if (length == 0 || isControl(text, pos, length)) {
            for (std::size_t i = 0; i < consumed; ++i) {
                appendEscapedByte(out, byteAt(text, pos + i));
            }
        } else {
            out.append(text, pos, length);
        }
        pos += consumed;
    }
    return out;
}

} // namespace util
