#ifndef CIG_NEXUS_TESTS_CAPTURED_STDERR_HPP
#define CIG_NEXUS_TESTS_CAPTURED_STDERR_HPP

#include <iostream>
#include <sstream>
#include <streambuf>
#include <string>

namespace test_helpers {

// Captures std::cerr for its lifetime. When a server thread writes to it,
// declare this before the RunningServer, so it is destroyed after the thread
// is joined, and call text() only once the server has stopped.
class CapturedStderr {
  public:
    CapturedStderr() : original_(std::cerr.rdbuf(buffer_.rdbuf())) {}
    ~CapturedStderr() { std::cerr.rdbuf(original_); }

    CapturedStderr(const CapturedStderr&) = delete;
    CapturedStderr& operator=(const CapturedStderr&) = delete;

    std::string text() const { return buffer_.str(); }

  private:
    std::ostringstream buffer_;
    std::streambuf* original_;
};

} // namespace test_helpers

#endif // CIG_NEXUS_TESTS_CAPTURED_STDERR_HPP
