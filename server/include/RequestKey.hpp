#ifndef CIG_NEXUS_REQUEST_KEY_HPP
#define CIG_NEXUS_REQUEST_KEY_HPP

#include <string>

enum class KeyMode { Shared, Exclusive };

// What a request must hold while it is in flight
// (docs/architecture/internal-api-executor-design.md §4.2). Requests with the
// same key name run one after the other, unless all of them hold it shared.
struct RequestKey {
    std::string name; // "guild:<id>" or "user:<id>"
    KeyMode mode = KeyMode::Shared;

    friend bool operator==(const RequestKey&, const RequestKey&) = default;
};

#endif // CIG_NEXUS_REQUEST_KEY_HPP
