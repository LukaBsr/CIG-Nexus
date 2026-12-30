#ifndef CIG_NEXUS_PROTOCOL_CALL_THEN_HPP
#define CIG_NEXUS_PROTOCOL_CALL_THEN_HPP

#include "http/InternalApiClient.hpp"
#include "protocol/InternalCall.hpp"

#include <functional>
#include <memory>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

// callThen() builds the InternalCall a handler returns
// (docs/architecture/internal-api-executor-design.md §3):
//
//   return callThen(&http::InternalApiClient::fetchUnreadCounts,
//                   std::tuple{session->user_id},
//                   [](const Requester& requester, const auto& counts) -> std::vector<Message> {
//                       ...
//                   });
//
// What the lambdas may capture (§3.3). The handler has returned, and other
// requests may have run, by the time the completion is called. So capture:
//
//   - values: ids, names, the parsed request fields;
//   - the handler's `this`, in the completion only: handlers are members of
//     Server and outlive every call.
//
// Never a Session*, a Guild*, a const Message& or an fd: each can be invalid,
// or belong to someone else, by then. Look the session or guild up again in
// the completion, and take the fd from the Requester. The compiler cannot
// check this for lambdas, so do not write [&] or [=] either: name each capture.
//
// The call itself runs on a worker thread, where nothing but the client may be
// used. That is why the first overload stores its arguments by value and
// refuses pointers and references, and why the callable of the second one may
// capture values only, not `this`.
namespace protocol {

namespace detail {

template <typename T> struct IsReferenceWrapper : std::false_type {};
template <typename T> struct IsReferenceWrapper<std::reference_wrapper<T>> : std::true_type {};

// False for an argument that would still refer to the caller's data when the
// call runs.
template <typename T>
inline constexpr bool kStoredByValue =
    !std::is_reference_v<T> && !std::is_pointer_v<T> && !IsReferenceWrapper<T>::value;

template <typename Call, typename Completion> class CallThen final : public InternalCall {
  public:
    CallThen(Call call, Completion completion)
        : call_(std::move(call)), completion_(std::move(completion)) {}

    void run(http::InternalApiClient& client) override { result_.emplace(call_(client)); }

    std::vector<Message> finish(const Requester& requester) override {
        return completion_(requester, std::as_const(result_).value());
    }

  private:
    using Result = std::decay_t<std::invoke_result_t<Call&, http::InternalApiClient&>>;
    static_assert(
        std::is_invocable_r_v<std::vector<Message>, Completion&, const Requester&, const Result&>,
        "callThen(): the completion must take (const Requester&, const Result&) and "
        "return std::vector<Message>");

    Call call_;
    Completion completion_;
    std::optional<Result> result_; // set by run()
};

} // namespace detail

// For requests that make several calls, where one depends on the previous one
// (DM_SEND). `call` is (http::InternalApiClient&) -> Result and may capture
// values only.
template <typename Call, typename Completion>
std::unique_ptr<InternalCall> callThen(Call call, Completion completion) {
    return std::make_unique<detail::CallThen<Call, Completion>>(std::move(call),
                                                                std::move(completion));
}

// For a single call: a client method and a std::tuple of its arguments. The
// completion is (const Requester&, const Result&) -> std::vector<Message>,
// Result being what the method returns. A failed call is a result like any
// other (nullopt, false, ...), and reaches it.
template <typename Result, typename... Params, typename... Args, typename Completion>
std::unique_ptr<InternalCall> callThen(Result (http::InternalApiClient::*method)(Params...),
                                       std::tuple<Args...> args, Completion completion) {
    static_assert((detail::kStoredByValue<Args> && ...),
                  "callThen(): arguments are used on another thread after the handler has "
                  "returned, so pass them by value, not as pointers or references "
                  "(std::string, not a string literal; std::tuple{...}, not std::tie())");
    return callThen(
        [method, args = std::move(args)](http::InternalApiClient& client) {
            return std::apply(
                [&](const Args&... unpacked) { return (client.*method)(unpacked...); }, args);
        },
        std::move(completion));
}

} // namespace protocol

#endif // CIG_NEXUS_PROTOCOL_CALL_THEN_HPP
