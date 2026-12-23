#ifndef CIG_NEXUS_PROTOCOL_OUTBOUND_LIMIT_HPP
#define CIG_NEXUS_PROTOCOL_OUTBOUND_LIMIT_HPP

#include "FrameDecoder.hpp"
#include "protocol/Message.hpp"

#include <cstddef>
#include <string>

namespace protocol {

// shared/protocol/README.md, Transport and Framing: the largest JSON payload
// the server may send, the same limit it enforces on what it receives.
inline constexpr std::size_t kMaxPayloadBytes = FrameDecoder::MAX_FRAME_SIZE;

// The ERROR INTERNAL_ERROR a client gets in place of a response larger than
// kMaxPayloadBytes. An unknown message type is echoed as sent, so
// request_type can itself be close to the limit; it is truncated, at a UTF-8
// character boundary, to what keeps the serialized ERROR within it.
Message make_oversized_response_error(const std::string& request_type);

} // namespace protocol

#endif // CIG_NEXUS_PROTOCOL_OUTBOUND_LIMIT_HPP
