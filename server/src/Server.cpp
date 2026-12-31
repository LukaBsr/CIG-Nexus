#include "Server.hpp"
#include "protocol/MessageBuilders.hpp"
#include "protocol/MessageParser.hpp"
#include "util/LogSanitizer.hpp"

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <utility>
#include <vector>

Server::Server(uint16_t port) : port_(port), running_(false), listener_(port) {

    dispatcher_.setSessionManager(&session_manager_);
    chat_handler_.setSessionManager(&session_manager_);
    identify_handler_.setSessionManager(&session_manager_);
    // RevocationCache needs no PEM/config, so it's always safe to wire in,
    // unlike JwtVerifier (configureAuth()) and InternalApiClient
    // (setInternalApiClient()), which are constructed with runtime config
    // that isn't available yet at Server construction time.
    identify_handler_.setRevocationCache(&revocation_cache_);
    // docs/guilds/social-presence-design.md §3.4/§1.10: hydrates Session.guild_ids
    // on successful IDENTIFY from GuildManager's membership index.
    identify_handler_.setGuildManager(&guild_manager_);
    guild_handler_.setSessionManager(&session_manager_);
    guild_handler_.setGuildManager(&guild_manager_);
    channel_handler_.setSessionManager(&session_manager_);
    channel_handler_.setGuildManager(&guild_manager_);
    invite_handler_.setSessionManager(&session_manager_);
    invite_handler_.setGuildManager(&guild_manager_);
    join_request_handler_.setSessionManager(&session_manager_);
    join_request_handler_.setGuildManager(&guild_manager_);
    friend_handler_.setSessionManager(&session_manager_);
    block_handler_.setSessionManager(&session_manager_);
    dm_handler_.setSessionManager(&session_manager_);
    dm_read_state_handler_.setSessionManager(&session_manager_);
    dm_read_state_handler_.setDmHandler(&dm_handler_);

    // shared/protocol/README.md's Rate Limits table: every handler with a
    // limited message type shares the one process-wide RateLimiter.
    chat_handler_.setRateLimiter(&rate_limiter_);
    channel_handler_.setRateLimiter(&rate_limiter_);
    dm_handler_.setRateLimiter(&rate_limiter_);
    dm_read_state_handler_.setRateLimiter(&rate_limiter_);
    guild_handler_.setRateLimiter(&rate_limiter_);
    invite_handler_.setRateLimiter(&rate_limiter_);
    join_request_handler_.setRateLimiter(&rate_limiter_);
    friend_handler_.setRateLimiter(&rate_limiter_);
    block_handler_.setRateLimiter(&rate_limiter_);

    registerRoutes();
}

void Server::configureAuth(const std::string& jwt_public_key_pem,
                           const std::string& expected_issuer) {
    jwt_verifier_.emplace(jwt_public_key_pem, expected_issuer);
    identify_handler_.setJwtVerifier(&*jwt_verifier_);
}

void Server::setInternalApiClient(std::unique_ptr<http::InternalApiClient> client) {
    internal_api_client_ = std::move(client);
    dispatcher_.setInternalApiClient(internal_api_client_.get());
    guild_handler_.setInternalApiClient(internal_api_client_.get());
    channel_handler_.setInternalApiClient(internal_api_client_.get());
    invite_handler_.setInternalApiClient(internal_api_client_.get());
    join_request_handler_.setInternalApiClient(internal_api_client_.get());
    friend_handler_.setInternalApiClient(internal_api_client_.get());
    block_handler_.setInternalApiClient(internal_api_client_.get());
    dm_handler_.setInternalApiClient(internal_api_client_.get());
    dm_read_state_handler_.setInternalApiClient(internal_api_client_.get());

    // docs/guilds/social-presence-design.md §4.5: constructed here (not at Server
    // construction) because it needs internal_api_client_.get(), which
    // isn't available yet at that point. Started in start(), stopped
    // explicitly at the end of start()'s loop.
    message_worker_ =
        std::make_unique<persistence::MessagePersistenceWorker>(internal_api_client_.get());
    chat_handler_.setMessagePersistenceWorker(message_worker_.get());
    channel_handler_.setMessagePersistenceWorker(message_worker_.get());
    dm_handler_.setMessagePersistenceWorker(message_worker_.get());

    // IDENTIFY hardening (B2): same constructed-here-not-at-Server-
    // construction reasoning as message_worker_ above. IdentifyHandler no
    // longer holds an InternalApiClient at all: this worker (and
    // processHydrationResults(), which drains it) fully own the
    // post-IDENTIFY load instead.
    hydration_worker_ = std::make_unique<session::SessionHydrationWorker>(
        internal_api_client_.get(), hydration_retry_delays_, [this] { waker_.notify(); });
}

void Server::setHydrationRetryDelaysForTesting(std::vector<std::chrono::milliseconds> delays) {
    hydration_retry_delays_ = std::move(delays);
}

void Server::setRevocationPollIntervalForTesting(std::chrono::milliseconds interval) {
    revocation_poll_interval_ = interval;
}

void Server::setOutboundLimitsForTesting(std::size_t max_outbound_bytes,
                                         std::chrono::milliseconds stall_timeout) {
    max_outbound_bytes_ = max_outbound_bytes;
    stall_timeout_ = stall_timeout;
}

void Server::setSocketSendBufferForTesting(int bytes) {
    socket_send_buffer_ = bytes;
}

std::uint64_t Server::outboundArmCountForTesting() const {
    return outbound_arm_count_;
}

std::uint64_t Server::readPauseCountForTesting() const {
    return read_pause_count_;
}

std::uint64_t Server::loopIterationCountForTesting() const {
    return loop_iteration_count_;
}

bool Server::startupCompleteForTesting() const {
    return startup_complete_;
}

std::vector<std::string> Server::routedTypesForTesting() const {
    return dispatcher_.registeredTypes();
}

void Server::start() {
    if (running_) {
        throw std::runtime_error("Server is already running");
    }

    runStartup();

    // docs/architecture/event-loop-design.md §2.1. Nothing here sleeps: the
    // wait ends on socket readiness, on waker_ (a finished hydration job,
    // stop()) or at the next timer deadline.
    EpollPoller::Events events;
    while (running_) {
        poller_.wait(events, timers_.timeoutUntilNextDeadline(Timers::Clock::now()));
        ++loop_iteration_count_;
        for (const EpollPoller::Event& event : events) {
            handleEvent(event);
        }
        runPostIoPhase();
    }

    runShutdown();
}

void Server::runStartup() {
    listener_.start();
    running_ = true;
    std::cout << "CIG Nexus Server starting on port " << port_ << std::endl;

    hydrateGuildCatalog();
    hydrateMessageSequences();
    if (message_worker_) {
        message_worker_->start();
    }
    if (hydration_worker_) {
        hydration_worker_->start();
    }
    // docs/security-audit.md §1.5: without this, every restart opens a
    // window of up to revocation_poll_interval_ where a session revoked
    // before the restart is valid again, since revocation_cache_ starts
    // empty and only the *next* interval tick would repopulate it.
    // Mirrors hydrateGuildCatalog()'s immediate-call pattern above.
    pollRevocationCache();

    // design doc §9: pull-based revocation cache, polled on an interval
    // rather than a network call per IDENTIFY. Also sweeps already-
    // connected sessions so an explicit revocation disconnects them
    // within one poll interval, not just blocks *new* identifies.
    timers_.scheduleRepeating(Timers::Clock::now() + revocation_poll_interval_,
                              revocation_poll_interval_, [this] { pollRevocationCache(); });

    if (!poller_.add(listener_.fd(), EPOLLIN, EpollPoller::kListenerId) ||
        !poller_.add(waker_.fd(), EPOLLIN, EpollPoller::kWakeId)) {
        throw std::runtime_error(std::string("Failed to register with epoll: ") + strerror(errno));
    }

    startup_complete_ = true;
}

void Server::processFrames(Connection& conn) {
    Connection::LoopState& state = conn.loopState();
    bool over_watermark = false;
    while (!state.closing) {
        over_watermark = conn.outbound().queuedBytes() >= OutboundBuffer::kPauseReadsAt;
        if (over_watermark || state.unprocessed_frames.empty()) {
            break;
        }
        const std::vector<uint8_t> frame = std::move(state.unprocessed_frames.front());
        state.unprocessed_frames.pop_front();
        processFrame(conn, frame);
    }

    if (state.closing) {
        return;
    }

    const bool all_processed = state.unprocessed_frames.empty() && state.input_ended;
    if (all_processed || (state.hung_up && over_watermark)) {
        if (!all_processed) {
            std::cout << "Client gone, dropping the rest of its requests (fd=" << conn.fd()
                      << ", frames=" << state.unprocessed_frames.size()
                      << ", input_ended=" << (state.input_ended ? "yes" : "no") << ")" << std::endl;
        }
        markClosing(conn, state.hung_up.value_or(CloseReason::ReadClosed), state.close_detail);
        return;
    }

    if (!setReadPaused(conn, over_watermark)) {
        markClosing(conn, CloseReason::WriteFailed, strerror(errno));
    }
}

void Server::processFrame(Connection& conn, const std::vector<uint8_t>& frame) {
    const int fd = conn.fd();
    protocol::Message message;

    try {
        message = protocol::parse_message(frame);
    } catch (const std::exception& e) {
        std::cerr << "Parse error (fd=" << fd
                  << "): " << util::sanitizeForLog(e.what(), util::kMaxLoggedErrorBytes)
                  << std::endl;
        return;
    }

    std::vector<protocol::Message> responses;
    try {
        responses = dispatcher_.dispatch(message, fd);
    } catch (const std::exception& e) {
        std::cerr << "Dispatch error (fd=" << fd
                  << "): " << util::sanitizeForLog(e.what(), util::kMaxLoggedErrorBytes)
                  << std::endl;
        protocol::Message error = protocol::make_error_message(
            "PROTOCOL_VIOLATION", "Unknown message type: " + message.type);
        protocol::tag_error_with_request_type(error, message.type);
        static_cast<void>(deliverResponses(fd, message.type, {error}));
        return;
    }

    const bool identified = deliverResponses(fd, message.type, responses);

    // IDENTIFY hardening (B2): presence is no longer
    // incremented here: it's deferred until this connection's
    // async post-IDENTIFY load actually succeeds
    // (processHydrationResults(), in the post-I/O phase),
    // since the PRESENCE_UPDATE broadcast needs a real
    // blocked_user_ids to exclude correctly, not the empty
    // default a freshly-created Session starts with. This is
    // also why removeSessionTrackingPresence() no longer
    // assumes "has a user_id" implies "incremented presence."
    if (message.type == "IDENTIFY" && identified) {
        completeIdentify(fd);
    }
}

void Server::runShutdown() {
    if (message_worker_) {
        message_worker_->stop();
    }
    if (hydration_worker_) {
        hydration_worker_->stop();
    }

    // All marked before the first one closes, so nobody is sent an offline
    // PRESENCE_UPDATE for each of the others on the way out.
    for (const auto& entry : connections_) {
        markClosing(*entry.second, CloseReason::Shutdown);
    }
    reapAndFlush();

    std::cout << "CIG Nexus Server stopped" << std::endl;
}

void Server::stop() {
    // Called from main.cpp's signal handler and, in tests, from another
    // thread: a lock-free atomic store and one write(2), nothing else.
    static_assert(std::atomic<bool>::is_always_lock_free);
    running_ = false;
    waker_.notify();
}

uint16_t Server::bound_port() const {
    return listener_.bound_port();
}
