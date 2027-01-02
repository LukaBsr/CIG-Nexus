#ifndef CIG_NEXUS_VERSION_HPP
#define CIG_NEXUS_VERSION_HPP

// The version of the server application, MAJOR.MINOR.PATCH, sent to clients as
// `server_version` in WELCOME. Not the wire protocol version of HELLO.
//
// The release script (docs/release-process.md) edits the next line with a text
// replacement: keep the declaration on one line, alone.
inline constexpr char kServerVersion[] = "0.7.0";

#endif // CIG_NEXUS_VERSION_HPP
