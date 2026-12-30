#ifndef CIG_NEXUS_SERVER_HPP
#define CIG_NEXUS_SERVER_HPP

#include "Connection.hpp"
#include "EpollPoller.hpp"
#include "LoopWaker.hpp"
#include "TcpListener.hpp"
#include "Timers.hpp"

#include "protocol/MessageDispatcher.hpp"
#include "protocol/handlers/BlockHandler.hpp"
#include "protocol/handlers/ChannelHandler.hpp"
#include "protocol/handlers/ChatHandler.hpp"
#include "protocol/handlers/DMHandler.hpp"
#include "protocol/handlers/DMReadStateHandler.hpp"
#include "protocol/handlers/FriendHandler.hpp"
#include "protocol/handlers/GuildHandler.hpp"
#include "protocol/handlers/HelloHandler.hpp"
#include "protocol/handlers/IdentifyHandler.hpp"
#include "protocol/handlers/InviteHandler.hpp"
#include "protocol/handlers/JoinRequestHandler.hpp"

#include "auth/JwtVerifier.hpp"
#include "auth/RevocationCache.hpp"
#include "guild/GuildManager.hpp"
#include "http/InternalApiClient.hpp"
#include "persistence/MessagePersistenceWorker.hpp"
#include "session/SessionHydrationWorker.hpp"
#include "session/SessionManager.hpp"
#include "util/RateLimiter.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

class Server {
  public:
    explicit Server(uint16_t port);

    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    // Constructs the RS256 JwtVerifier IdentifyHandler needs (design doc
    // §6/§8/§9). Must be called before start() for IDENTIFY to ever
    // succeed — without it, jwt_verifier_ stays unset and IdentifyHandler
    // returns INTERNAL_ERROR for every IDENTIFY, matching how an unset
    // GuildManager/InternalApiClient already behaves elsewhere.
    void configureAuth(const std::string& jwt_public_key_pem, const std::string& expected_issuer);

    // Takes ownership. Wires the client into GuildHandler/ChannelHandler
    // (design doc §8.1) and enables catalog hydration at start() and the
    // periodic revocation-cache poll (§9). Tests inject a
    // test_helpers::FakeInternalApiClient here instead of a real
    // CurlInternalApiClient.
    void setInternalApiClient(std::unique_ptr<http::InternalApiClient> client);

    // Test-only hook: overrides the ~60s-total default retry schedule
    // session::SessionHydrationWorker uses for the post-IDENTIFY load.
    // Must be called before setInternalApiClient(), since that's where the
    // worker is actually constructed — a call after that point has no
    // effect on the already-constructed worker.
    void setHydrationRetryDelaysForTesting(std::vector<std::chrono::milliseconds> delays);

    // Test-only hook: overrides the 30s default interval between
    // revocation-cache polls (design doc §9), so a test can watch the
    // sweep in disconnectRevokedSessions() close a live connection without
    // waiting 30s. Must be called before start(): runStartup() reads the
    // interval on the server thread to schedule the poll timer, and this
    // setter is not synchronized with it. Must be positive.
    void setRevocationPollIntervalForTesting(std::chrono::milliseconds interval);

    // Test-only hooks for docs/architecture/event-loop-design.md §3.4, so a
    // test can reach the outbound limits with little data and little
    // waiting. All must be called before start(), like the ones above.
    //
    // Overrides OutboundBuffer::kMaxOutboundBytes and kStallTimeout. The
    // stall check itself still runs once a second.
    void setOutboundLimitsForTesting(std::size_t max_outbound_bytes,
                                     std::chrono::milliseconds stall_timeout);
    // Sets SO_SNDBUF on accepted sockets, which also turns off the kernel's
    // send buffer autotuning, so a client that does not read causes EAGAIN
    // after a few KiB.
    void setSocketSendBufferForTesting(int bytes);
    // How many times a connection was armed for EPOLLOUT, that is, how often
    // a flush hit EAGAIN on a connection without a backlog. Lets a test
    // assert that it happened. Safe from any thread, at any time.
    std::uint64_t outboundArmCountForTesting() const;
    // How many times reading from a connection was paused (§3.3), and how
    // many times the event loop went around. The second tells a loop that
    // sleeps from one that spins. Same thread safety as above.
    std::uint64_t readPauseCountForTesting() const;
    std::uint64_t loopIterationCountForTesting() const;
    // True once start() has finished its startup phase: listening, hydrated,
    // registered with epoll. A thread that has seen true may call
    // bound_port(), which on its own is not synchronized with start(). Same
    // thread safety as above.
    bool startupCompleteForTesting() const;
    // Every message type registerRoutes() gave a handler, so a test can check
    // that a per-type table (protocol::requestKeys()) misses none.
    std::vector<std::string> routedTypesForTesting() const;

    // Runs the event loop on the calling thread until stop().
    void start();
    // Safe from another thread and from a signal handler.
    void stop();
    uint16_t bound_port() const;

  private:
    // Registers every message-type handler with dispatcher_ (defined in
    // ServerRoutes.cpp). Called once from the constructor, after the
    // handlers have been wired to their dependencies.
    void registerRoutes();

    // start()'s phases, in the order one run calls them. addConnection() is
    // the only function that inserts into connections_, and closeConnection()
    // (below) the only one that erases from it; it takes the iterator to
    // erase and returns the next one, so a loop that closes connections while
    // iterating stays valid. Handlers and delivery (processFrames() and
    // everything it calls) do neither.
    //
    // Listener start, catalog and sequence hydration, worker start, the
    // immediate first revocation poll and its timer, then epoll registration
    // of the listener and waker_.
    void runStartup();

    // docs/architecture/event-loop-design.md §2.3 to §2.4 and §5.6 (defined
    // in ServerEventLoop.cpp). handleEvent() routes one epoll event;
    // runPostIoPhase() runs once per iteration, after all of them: hydration
    // results, then due timers, then reapAndFlush(), last so that everything
    // the iteration produced is written before the loop blocks again.
    void handleEvent(const EpollPoller::Event& event);
    void runPostIoPhase();
    // Accepts until the backlog is empty or kMaxAcceptsPerWakeup is reached.
    void acceptBurst();
    void addConnection(int fd);
    // §2.3.1: after ResourceExhausted the pending connection stays in the
    // backlog, so the listener stays readable and the loop would spin on it.
    // Stops watching it and starts again from a one-shot timer.
    void backOffListener();
    // Flushes if writable, then reads, extracts and processes frames, also on
    // a hangup: what the client sent before it is still in the socket. Drops
    // an event whose generation is not the current connection's (fd reuse).
    void handleConnectionEvent(ConnectionId id, std::uint32_t mask);

    // The write side of the loop (§3.2, §5.4; ServerEventLoop.cpp).
    // Closes every connection marked closing, flushes every dirty one and
    // resumes every resumable one, until none is left: a close queues offline
    // PRESENCE_UPDATEs for others, a flush can find a dead socket or make a
    // paused connection resumable, and a resume queues replies.
    void reapAndFlush();
    // Writes what the socket takes now, then arms EPOLLOUT if some is left,
    // disarms it if none is, or calls hangUp() on a socket error. A
    // paused connection that is down to kResumeReadsAt becomes resumable; it
    // is not resumed here, because delivery calls this too, and resuming
    // dispatches requests.
    void flushConnection(Connection& conn);
    // The peer can no longer receive: gives up on everything queued for it,
    // but leaves the connection open until the frames it sent before are read
    // and processed (processFrames() closes it). The first reason given wins.
    void hangUp(Connection& conn, CloseReason reason, std::string detail = {});
    // The only epoll_ctl(MOD) for a connection: its interest set is computed
    // from both flags together, so changing one cannot undo the other. Both
    // setters return false on failure, with errno set and nothing changed.
    [[nodiscard]] bool updateInterest(Connection& conn, bool read_paused, bool write_armed);
    [[nodiscard]] bool setReadPaused(Connection& conn, bool paused);
    [[nodiscard]] bool setWriteArmed(Connection& conn, bool armed);
    // The bookkeeping half of setWriteArmed(), without the epoll call: keeps
    // write_armed_, and the stall timer that runs only while it has entries.
    void trackWriteArmed(Connection& conn, bool armed);
    // §3.4: marks closing every write-armed connection without progress for
    // stall_timeout_.
    void checkStalled();
    // For a connection found broken where connections_ must not change (while
    // delivering, or iterating): the next reapAndFlush(), in the same
    // iteration, runs closeConnection(). The first reason given wins.
    void markClosing(Connection& conn, CloseReason reason, std::string detail = {});

    // §3.3: processes the connection's unprocessed frames in order, and
    // checks before each one and after the last whether kPauseReadsAt is
    // reached. If so, pauses reading and keeps the rest; if not, reading is
    // on when it returns. Also how a paused connection resumes: epoll does
    // not report frames that were already read. Stops early if the
    // connection gets marked closing partway through.
    // Marks the connection closing once the last frame before the end of its
    // input is processed, or if it hung up and the watermark is reached: it
    // will never resume, so the rest is dropped.
    void processFrames(Connection& conn);
    // Parses and dispatches one frame and delivers its responses.
    void processFrame(Connection& conn, const std::vector<uint8_t>& frame);
    // Delivers each response by its scope, in order (defined in
    // ServerDelivery.cpp). A response over the 1 MiB frame limit goes to
    // nobody; the requester gets an INTERNAL_ERROR tagged with request_type
    // instead. Returns true if any response is IDENTIFIED.
    bool deliverResponses(int fd, const std::string& request_type,
                          const std::vector<protocol::Message>& responses);
    // After a successful IDENTIFY dispatch: enqueues the post-IDENTIFY
    // hydration load, or, with no internal API client, marks the session
    // ready and applies the presence increment at once (defined in
    // ServerSessionLifecycle.cpp).
    void completeIdentify(int fd);
    // After the loop exits: stops the persistence and hydration workers, then
    // closes every connection.
    void runShutdown();

    // Delivery. Everything goes through enqueueFrame(), which appends to the
    // connection's outbound buffer and never changes connections_;
    // reapAndFlush() writes it out at the end of the iteration. Only a frame
    // that would exceed the cap makes it flush at once; if the frame still
    // does not fit, the connection is marked closing. No-op for a connection
    // that is gone or marked closing.
    void enqueueFrame(Connection& conn, const EncodedFrame& frame);
    void sendFrame(int fd, const EncodedFrame& frame);
    // For messages that answer no request. Like broadcastExcluding(), drops
    // (and logs) one over the 1 MiB frame limit; replies to a request
    // go through deliverResponses(), which reports it to the requester.
    void sendMessage(int fd, const protocol::Message& message);
    // Delivers to every *identified* connection only. A socket that hasn't
    // completed IDENTIFY has no authenticated session, so it must not see
    // lobby chat or presence (user ids, online status) either. Skips every
    // fd in excluded_fds.
    void broadcast(const EncodedFrame& frame, const std::vector<int>& excluded_fds);
    // docs/social/friends-dms-design.md §2.5: encodes and broadcasts, minus
    // a set of fds to skip — the mechanism presence delivery uses to exclude
    // a blocked user's connections. Same identified-only delivery rule.
    void broadcastExcluding(const protocol::Message& message, const std::vector<int>& excluded_fds);
    // Every fd currently identified as any user in blocked_user_ids — the
    // exclusion set for the presence-subject's own PRESENCE_UPDATE
    // broadcasts. Takes the list directly (not a user_id to look up)
    // because the offline call site must capture it *before*
    // SessionManager::removeSession() erases the subject's own Session.
    // Empty input returns empty output — the common case costs one
    // no-op loop, not a lookup.
    std::vector<int>
    computePresenceExclusionFds(const std::vector<std::string>& blocked_user_ids) const;

    // Startup catalog hydration and the periodic revocation poll/sweep
    // (design doc §8.1, §9) — no-ops if internal_api_client_ is unset.
    void hydrateGuildCatalog();
    void pollRevocationCache();
    void disconnectRevokedSessions();

    // docs/guilds/social-presence-design.md §4.3: seeds both handlers' message
    // counters from Postgres's durable high-water mark at startup — no-op
    // if internal_api_client_ is unset.
    void hydrateMessageSequences();

    // docs/guilds/social-presence-design.md §3.2/§3.3: presence transitions are
    // orchestrated here, not inside IdentifyHandler — this is the one place
    // that already owns both connect (via a successful IDENTIFY dispatch)
    // and disconnect (both the clean/RST readFromSocket() failure path and
    // the revocation sweep), and already has broadcast() available. A
    // handler could compute the transition but has no way to also emit a
    // second, unrelated broadcast message through today's one-Message-per-
    // dispatch return path (that's Step 5's job, and it's scoped to a
    // different problem — two *different* payloads to two different
    // audiences, not one extra uniform broadcast).
    protocol::Message makePresenceUpdate(const std::string& user_id, bool online) const;
    // Wraps SessionManager::removeSession() so every disconnect path
    // consistently checks the 1->0 presence transition — never call
    // session_manager_.removeSession() directly outside this.
    void removeSessionTrackingPresence(int fd);

    using ConnectionMap = std::unordered_map<int, std::unique_ptr<Connection>>;
    // end() if that connection is gone, even if its fd is in use again.
    ConnectionMap::iterator findConnection(ConnectionId id);
    // docs/architecture/event-loop-design.md §5.4: the one disconnect path,
    // and the only function that erases from connections_. Logs the reason
    // (the one given to markClosing(), if it was called), writes what the
    // socket still takes of the queued frames, removes the fd from epoll,
    // runs removeSessionTrackingPresence(), then erases `it` (~Connection
    // closes the fd) and returns the next iterator
    // (std::unordered_map::erase semantics), so callers that iterate
    // connections_ continue from the return value instead of using `it`
    // again. `it` stays valid across removeSessionTrackingPresence() because
    // that path never inserts into or erases from connections_; it only
    // queues frames on other connections. `detail` is part of the
    // FrameError and WriteFailed log lines and ignored otherwise.
    [[nodiscard]] ConnectionMap::iterator
    closeConnection(ConnectionMap::iterator it, CloseReason reason, std::string_view detail = {});
    // IDENTIFY hardening (B2): drains session::SessionHydrationWorker's
    // completed jobs and applies each to the still-matching session (fd +
    // app_session_id both still current — see SessionHydrationResult's
    // comment on why both). A successful result populates
    // blocked_user_ids/friend_ids/display_name/avatar_url and only then
    // performs the presence increment/broadcast this connection's
    // IDENTIFY deferred. A failed result (retry budget exhausted) sends
    // SESSION_CONTEXT_UNAVAILABLE and force-closes the connection, per
    // shared/protocol/README.md's Asynchronous IDENTIFY Hydration section
    // — called once per event-loop iteration, unconditionally (draining an
    // empty queue costs nothing); the worker wakes the loop through waker_
    // when it has a result.
    void processHydrationResults();

    // Server runtime state
    uint16_t port_;
    std::atomic<bool> running_;
    TcpListener listener_;

    // The event loop (docs/architecture/event-loop-design.md §2, §4), used
    // by the loop thread only, except waker_.notify(). waker_ is declared
    // before hydration_worker_ so it outlives the thread that notifies it.
    EpollPoller poller_;
    LoopWaker waker_;
    Timers timers_;
    std::uint32_t last_generation_ = 0;
    // Work for the next reapAndFlush(). Ids, not pointers: a connection can
    // be closed by another path before its turn comes.
    std::vector<ConnectionId> dirty_;
    std::vector<ConnectionId> closing_;
    std::vector<ConnectionId> resumable_; // may hold an id twice
    // fds registered for EPOLLOUT. closeConnection() removes a closed one, so
    // every entry is a key of connections_.
    std::unordered_set<int> write_armed_;
    std::optional<Timers::Id> stall_timer_; // set while write_armed_ is not empty

    // Only the ForTesting() setters change these.
    std::size_t max_outbound_bytes_ = OutboundBuffer::kMaxOutboundBytes;
    std::chrono::milliseconds stall_timeout_ = OutboundBuffer::kStallTimeout;
    std::optional<int> socket_send_buffer_; // unset: the kernel's default
    std::atomic<std::uint64_t> outbound_arm_count_{0};
    std::atomic<std::uint64_t> read_pause_count_{0};
    std::atomic<std::uint64_t> loop_iteration_count_{0};
    std::atomic<bool> startup_complete_{false};

    // Protocol dispatch and handlers
    protocol::MessageDispatcher dispatcher_;
    protocol::HelloHandler hello_handler_;
    protocol::ChatHandler chat_handler_;
    protocol::IdentifyHandler identify_handler_;
    protocol::GuildHandler guild_handler_;
    protocol::ChannelHandler channel_handler_;
    protocol::InviteHandler invite_handler_;
    protocol::JoinRequestHandler join_request_handler_;
    protocol::FriendHandler friend_handler_;
    protocol::BlockHandler block_handler_;
    protocol::DMHandler dm_handler_;
    protocol::DMReadStateHandler dm_read_state_handler_;

    // In-memory connection/session/guild state
    session::SessionManager session_manager_;
    guild::GuildManager guild_manager_;
    // shared/protocol/README.md's Rate Limits table — one process-wide
    // limiter, injected into every handler that needs it; see the
    // constructor. Same in-memory, reset-on-restart posture as
    // SessionManager/GuildManager.
    util::RateLimiter rate_limiter_;
    ConnectionMap connections_;

    // Auth (design doc §6/§9) and the internal catalog API (§8.1) — both
    // optional/unset until configureAuth()/setInternalApiClient() are
    // called, so existing tests that only exercise unauthenticated
    // dispatch paths (e.g. HELLO/unknown-message-type) don't need either.
    std::optional<auth::JwtVerifier> jwt_verifier_;
    auth::RevocationCache revocation_cache_;
    std::unique_ptr<http::InternalApiClient> internal_api_client_;
    std::string revocation_poll_as_of_; // empty = "since the beginning" for the first poll
    // design doc §9: "polls on a short interval (e.g. 30s)". Only
    // setRevocationPollIntervalForTesting() changes it.
    std::chrono::milliseconds revocation_poll_interval_{std::chrono::seconds{30}};

    // Declared after internal_api_client_ so it destructs (and stops its
    // thread) first — it holds a raw pointer into internal_api_client_ and
    // must never outlive it (docs/guilds/social-presence-design.md §4.5).
    std::unique_ptr<persistence::MessagePersistenceWorker> message_worker_;
    // Same ownership/lifetime reasoning as message_worker_ above, for
    // IDENTIFY hardening (B2)'s post-IDENTIFY hydration load.
    std::vector<std::chrono::milliseconds> hydration_retry_delays_ =
        session::SessionHydrationWorker::defaultRetryDelays();
    std::unique_ptr<session::SessionHydrationWorker> hydration_worker_;
};

#endif // CIG_NEXUS_SERVER_HPP
