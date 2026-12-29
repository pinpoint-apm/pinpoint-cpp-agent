/*
 * Copyright 2020-present NAVER Corp.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include <grpc/grpc.h>
#include <grpcpp/alarm.h>
#include <grpcpp/channel.h>
#include <grpcpp/client_context.h>
#include <grpcpp/create_channel.h>
#include <grpcpp/security/credentials.h>
#include <google/protobuf/arena.h>

#include "v1/Service.grpc.pb.h"

#include "agent_service.h"
#include "atomic_shared_ptr.h"
#include "cache.h"
#include "callstack.h"
#include "sharded_bounded_queue.h"
#include "span.h"
#include "utility.h"

namespace pinpoint {
    /// @brief Return codes used by gRPC request helpers.
    enum GrpcRequestStatus {SEND_OK, SEND_FAIL};
    /// @brief State machine transitions used while streaming to the collector.
    enum GrpcStreamStatus {STREAM_WRITE, STREAM_CONTINUE, STREAM_DONE};
    /// @brief Identifies the type of gRPC client sharing common facilities.
    enum ClientType {AGENT, METADATA, SPAN, STATS};

    /**
     * @brief Build the ordered gRPC metadata header set for a request.
     *
     * v1/v3 send protocol.version=100 (agentname only when present); v4 sends
     * protocol.version=400 plus agentname (always), servicename, and apikey
     * only when one is configured.
     * A pure function so the per-version header set is unit-testable.
     *
     * @p agent_id is passed separately rather than read from @p config so it
     * always comes from the agent's resolved identity snapshot.
     */
    std::vector<std::pair<std::string, std::string>>
    build_grpc_metadata(const Config& config, std::string_view agent_id,
                        int64_t start_time, int32_t app_type);

    /**
     * @brief Internal timing and capacity knobs shared by the gRPC clients.
     *
     * These are deliberately NOT part of Config: they are transport-internal
     * tuning values with no user-facing contract. The defaults are the
     * production values; tests inject shortened timeouts and small caps so
     * timing-dependent behavior (deadlines, retries, restart pacing,
     * overflow) runs in milliseconds instead of seconds. Injected once at
     * construction and treated as immutable after workers start.
     */
    struct GrpcClientTuning {
        /// Deadline applied to every unary RPC.
        std::chrono::milliseconds request_timeout{5000};

        /// Reconnect backoff for channel readiness and stream re-connects.
        std::chrono::milliseconds reconnect_initial_interval{3000};
        double reconnect_multiplier{1.2};
        double reconnect_randomization_factor{0.3};
        std::chrono::milliseconds reconnect_max_interval{30000};
        /// Slice for the channel-ready wait loop so stop requests are
        /// noticed while a longer backoff delay elapses.
        std::chrono::milliseconds backoff_sleep_slice{1000};
        /// Bounded wait for a stream to deliver OnDone at shutdown before
        /// escalating to TryCancel.
        std::chrono::milliseconds stream_finish_timeout{3000};
        /// Interval between WARN lines while a worker waits, with no upper
        /// bound, for a stream's OnDone (see GrpcClient::await_stream_done).
        std::chrono::milliseconds stream_wait_warn_interval{3000};
        /// Interval between WARN lines while boot registration retries, with
        /// no upper bound, for the collector to accept the first AgentInfo
        /// (see GrpcAgent::registerAgentWithRetry). Tracing stays off for the
        /// whole wait, so the log must say why nothing is being recorded.
        std::chrono::milliseconds registration_wait_log_interval{30000};
        /// Bounded wait for a stream write to complete (for the ping stream:
        /// write + server pong) before cancellation is requested and the
        /// worker begins stream cleanup. Fixed: no caller, test included, has
        /// ever needed a different value.
        static constexpr std::chrono::milliseconds stream_write_timeout{5000};
        /// Bounded wait for the shutdown URL-stat flush (see
        /// GrpcStats::flush_url_stats_on_shutdown): one deadline for every
        /// message it writes, so a flush split over
        /// Collector.Grpc.MaxSendMessageSize takes no longer than one message
        /// would. Deliberately far below
        /// stream_write_timeout: the flush and the finish_stats_stream() that
        /// follows it share one kDefaultShutdownDeadline (3s), so the flush
        /// takes a small slice and, on expiry, closes and cancels instead of
        /// waiting longer — leaving the only OnDone wait on the path to the
        /// close, where it was already budgeted. Fixed, like the timeout it is
        /// derived from.
        static constexpr std::chrono::milliseconds stats_shutdown_flush_timeout{500};
        /// Pause before a worker loop is restarted after an unexpected
        /// exception, so a persistent failure cannot become a hot spin.
        std::chrono::milliseconds worker_restart_delay{1000};

        /// Scheduled retries for one metadata item before its cache entry is
        /// released, and the delay between them.
        int meta_retry_max_attempts{3};
        std::chrono::milliseconds meta_retry_delay{1000};
        /// Cap on the retry schedule, held separately from the new-metadata
        /// queue's sender_queue_size budget. With one shared budget a collector
        /// outage fills it with retries and starves new metadata, whose drop
        /// path releases the cache entry and so re-enqueues the same item from
        /// the next span — a drop-feeds-inflow amplification loop. Retries stay
        /// off the send queue; two bounds enforce that. Overflow policy: see
        /// GrpcMetadata::retry_or_drop.
        size_t meta_retry_queue_size{1000};
        /// Concurrently in-flight metadata RPCs. Unary sends are pipelined
        /// behind this permit cap instead of serialized one blocking call at
        /// a time: a high error rate produces one exception metadata per
        /// errored span, and a serial worker caps throughput at ~1/RTT.
        int meta_max_concurrent_requests{4};
        /// Bounded wait for in-flight metadata calls at shutdown before
        /// TryCancel is requested (and again after that request).
        std::chrono::milliseconds meta_shutdown_await_timeout{3000};

        /// Interval between ping writes on the agent ping stream.
        std::chrono::milliseconds ping_interval{60000};
        /// How often the wait between two pings checks whether the stream has
        /// broken (see GrpcAgent::run_ping_worker).
        std::chrono::milliseconds ping_check_interval{5000};

        /// Interval between active-thread-count stream responses, and the cap
        /// on concurrently served streams (each owns a dedicated thread).
        std::chrono::milliseconds active_thread_count_flush_interval{1000};
        size_t max_active_thread_count_streams{10};

        /// Bounded wait for in-flight SendSpanBatch calls at shutdown before
        /// TryCancel is requested (and again after that request).
        std::chrono::milliseconds span_shutdown_await_timeout{3000};
        /// Total wall-clock budget for launching the shutdown span drain
        /// (see GrpcSpan::flush_remaining). Each batch waits for an in-flight
        /// permit, so with a slow collector the drain of a full queue could
        /// otherwise take queue_size / batch.size * flush_interval — minutes —
        /// while the agent object stays alive past its shutdown deadline.
        /// Once the budget is spent the remaining chunks are counted as
        /// dropped instead of waiting for further permits. Kept below the
        /// 3-second agent shutdown deadline so the in-flight await that
        /// follows still gets a slice of it.
        std::chrono::milliseconds span_shutdown_flush_budget{1500};
        /// Minimum spacing between cumulative span-queue-drop reports. Fixed:
        /// the drop-reporting tests drive QueueDropReporter directly.
        static constexpr std::chrono::seconds span_queue_drop_log_interval{60};

        /// Bounded wait for a channel-rotation successor to become READY
        /// before the rotation is abandoned and the current channel kept
        /// (see GrpcClient::rotate_channel_if_due).
        std::chrono::milliseconds channel_rotation_ready_timeout{3000};

        /// Minimum spacing between channel connectivity-state transition
        /// lines (see GrpcClient::log_channel_state_change) and between
        /// channel outage summaries (see GrpcClient::readyChannel). A
        /// flapping connection folds its transitions into one line per
        /// interval; the first recovery to READY in an interval is never
        /// suppressed.
        std::chrono::seconds channel_state_log_interval{60};

        /// Stream-stall escalation (see GrpcClient::record_stream_stall),
        /// applied to stream write timeouts. A channel rotation is forced once
        /// at least `stream_stall_limit_count` consecutive timeouts have been
        /// recorded AND the first of them is at least `stream_stall_limit_time`
        /// old. Both must hold, so one timed-out write never costs a working
        /// channel. Defaults: the ping stream needs ~3 ping intervals of
        /// silence; the stat stream, whose tokens arrive every collect
        /// interval, needs the time window as well. A count <= 0 disables
        /// the escalation.
        int stream_stall_limit_count{3};
        std::chrono::milliseconds stream_stall_limit_time{30000};
    };

    /// @brief Exponential backoff with jitter for reconnect attempts.
    class ExponentialBackoff {
    public:
        explicit ExponentialBackoff(const GrpcClientTuning& tuning)
            : ExponentialBackoff(tuning.reconnect_initial_interval,
                                 tuning.reconnect_multiplier,
                                 tuning.reconnect_randomization_factor,
                                 tuning.reconnect_max_interval) {}
        ExponentialBackoff(std::chrono::milliseconds initial_interval,
                           double multiplier,
                           double randomization_factor,
                           std::chrono::milliseconds max_interval);

        std::chrono::milliseconds next_delay();
        void reset();

    private:
        std::chrono::milliseconds initial_interval_;
        double multiplier_;
        double randomization_factor_;
        std::chrono::milliseconds max_interval_;
        int attempt_{0};
        std::mt19937_64 rng_;
    };

    /// @brief Name of a gRPC channel connectivity state (IDLE, CONNECTING,
    ///        READY, TRANSIENT_FAILURE, SHUTDOWN) for log lines; never a
    ///        number an operator would have to decode. Unknown values map to
    ///        "UNKNOWN".
    const char* channel_state_name(grpc_connectivity_state state) noexcept;

    /**
     * @brief Uniform draw from [interval * (1 - factor), interval * (1 + factor)].
     *
     * Deliberately not ExponentialBackoff: this jitters a renewal period, not
     * a retry delay — it never escalates or resets. Takes the caller's rng so
     * a test can seed it.
     */
    std::chrono::milliseconds randomize_interval(std::chrono::milliseconds interval, double factor,
                                                 std::mt19937_64& rng);

    /**
     * @brief Base client encapsulating the channel management shared by all
     *        gRPC workers.
     *
     * Stub access invariant. A channel and the stub bound to it travel
     * together in one immutable Transport, published through `transport_`
     * (an Uncached AtomicSharedPtr) by exactly two writers: openChannel() on
     * the agent's init thread, once, and rotate_channel_if_due() on the
     * client's own worker thread, at a cycle boundary. Every reader takes an
     * owning snapshot with current_transport<Stub>() and holds it for the
     * whole call or stream session — PendingSpanBatch / PendingMetaRpc keep
     * theirs until their completion callback has run, the AgentInfo sender
     * and the active-thread-count streams keep theirs in a local — so a
     * rotation that publishes a successor can never destroy a channel that
     * still carries a call: the last snapshot holder releases it. The
     * long-lived streams (ping, stat, command) need no extra pin because
     * their worker is the sole rotator and only rotates while opening a new
     * stream, after the previous one delivered OnDone / Finish. gRPC stubs
     * are thread-safe, so a snapshot may be used from any thread. Nothing
     * here takes channel_mutex_, which readyChannel() holds only to serialize
     * its readiness wait (and the rotation inside it) against openChannel()
     * and closeChannel().
     */
    class GrpcClient {
    public:
        /// One channel and the stub bound to it. Immutable once published;
        /// the unit rotate_channel_if_due() swaps. `channel` is null when a
        /// test injected a bare stub (set_*_stub without a channel).
        struct Transport {
            virtual ~Transport() = default;
            std::shared_ptr<grpc::Channel> channel{};
            std::chrono::steady_clock::time_point created_at{};
            uint32_t generation{0};  // 1 for the channel openChannel() built, +1 per rotation
        };
        template <typename Stub>
        struct StubTransport final : Transport {
            std::unique_ptr<Stub> stub{};
        };

        GrpcClient(ClientType client_type, std::shared_ptr<const Config> config,
                   const GrpcClientTuning& tuning = {});
        void setAgentService(AgentService* agent);
        virtual ~GrpcClient() = default;
        /**
         * @brief Opens the gRPC channel and creates the client stub.
         *
         * Deferred out of the constructor so agent construction stays "cold":
         * `grpc::CreateCustomChannel()` triggers `grpc_init` and starts gRPC's
         * own background threads, which must not happen until the agent is
         * started in the process that will use it (StartAgent() runs in each
         * worker, after any fork). Idempotent on the channel: an opened
         * channel is kept, while a test-injected bare stub (no channel) still
         * lets it build the channel and run create_stub().
         */
        void openChannel();
        /// @brief Blocks until the channel is ready; false if the client is
        ///        stopping first, or no channel was opened. Also the one
        ///        place channel rotation runs (see rotate_channel_if_due()).
        virtual bool readyChannel();
        /// @brief Bounded readiness check for metadata sends.
        virtual bool channelReadyNow();
        void closeChannel() {
            // closing_channel_ brackets the whole call so a shutdown-deadline
            // report can name a closeChannel() stuck behind channel_mutex_
            // (held by a readyChannel() wait) as the straggler.
            closing_channel_.store(true, std::memory_order_relaxed);
            {
                std::unique_lock<std::mutex> lock(channel_mutex_);
                transport_.store(nullptr);
            }
            closing_channel_.store(false, std::memory_order_relaxed);
        }
        /// @brief True while a closeChannel() call is in progress. Lock-free,
        ///        so the shutdown-deadline reporter may ask from another thread.
        bool closingChannel() const noexcept {
            return closing_channel_.load(std::memory_order_relaxed);
        }
        /// @brief The client's log name ("agent", "metadata", "span", "stats").
        const std::string& clientName() const noexcept { return client_name_; }

    protected:
        // Non-owning. AgentImpl owns every gRPC client (unique_ptr members) and
        // joins this client's worker before its own destruction, so agent_ never
        // dangles. A shared_ptr here would form a cycle and leak the agent.
        AgentService* agent_{};
        std::shared_ptr<const Config> config_{};
        // Immutable once any worker runs. Non-const only so testable
        // subclasses can shorten values between construction and starting a
        // worker; production code never writes it after the constructor.
        GrpcClientTuning tuning_{};
        // See the stub access invariant in the class comment.
        AtomicSharedPtr<const Transport> transport_{};
        std::mutex channel_mutex_{};
        std::atomic<bool> closing_channel_{false};
        std::string client_name_{};
        ClientType client_type_;

        // Channel rotation state, touched only by the publishing thread (see
        // the stub access invariant): the next due time, re-armed with fresh
        // jitter at every publish and after an abandoned attempt, and the
        // jitter source. The rng is seeded at the first publish rather than
        // in the constructor: the constructor may run before fork(), and
        // workers sharing one seed would renew their connections in lockstep.
        std::chrono::steady_clock::time_point channel_rotate_at_{
            std::chrono::steady_clock::time_point::max()};
        std::mt19937_64 jitter_rng_{};
        uint32_t transport_generation_{0};
        // Stream-stall escalation state (see record_stream_stall). Like the
        // rotation state above, touched only by the client's worker thread:
        // write_and_await_*_stream() records on it and rotate_channel_if_due()
        // consumes it, and both run on that thread — never in a gRPC
        // callback. Zero for the clients without a long-lived stream.
        int stream_stall_count_{0};
        std::chrono::steady_clock::time_point first_stream_stall_at_{};
        // Ping/stat renewal deadline: the earlier of the configured stream max
        // age and the current channel's rotation time; max() while both are
        // disabled. The command stream uses the same calculation as a
        // ClientContext deadline.
        std::chrono::steady_clock::time_point stream_expires_at_{
            std::chrono::steady_clock::time_point::max()};

        // Socket-id-independent gRPC headers, built lazily on the first
        // build_grpc_context() call and reused for every request afterwards
        // (the underlying identity fields never change once the agent runs).
        mutable std::once_flag grpc_metadata_once_{};
        mutable std::vector<std::pair<std::string, std::string>> grpc_metadata_cache_{};

        std::unique_ptr<grpc::ClientContext> stream_context_{};
        std::mutex stream_mutex_{};
        std::condition_variable stream_cv_{};
        grpc::Status stream_status_{};
        // Idle state: no write in flight and the stream is not finished.
        GrpcStreamStatus grpc_status_{STREAM_CONTINUE};
        ExponentialBackoff channel_ready_backoff_;

        // Connectivity diagnostics, all touched under channel_mutex_ (in
        // readyChannel() and the rotation it runs). Lifetime counters that
        // the outage summary and the rotation lines report: how often the
        // current channel was found not READY at a cycle boundary, the time
        // spent waiting for it in total, and the rotations by cause.
        uint64_t channel_ready_lost_count_{0};
        std::chrono::milliseconds channel_unready_total_{0};
        uint32_t channel_rotation_count_{0};
        uint32_t channel_forced_rotation_count_{0};
        uint32_t channel_rotation_abandoned_count_{0};
        // Throttles for the transition lines and the outage summary (acquire()
        // mode, see QueueDropReporter), and whether the current throttle
        // window already carried a recovery-to-READY line.
        QueueDropReporter channel_state_reporter_;
        QueueDropReporter channel_outage_reporter_;
        bool channel_recovery_logged_{false};
        // A loss of READY was seen (a transition out of READY, or a cycle
        // boundary finding a non-IDLE channel not READY) and its recovery has
        // not been logged yet; and whether this client ever reached READY, so
        // the first connect is logged once regardless of the throttle.
        bool channel_ready_lost_pending_{false};
        bool channel_ever_ready_{false};

        // Per-client stop, set by this client's stopXWorker(). do_shutdown()
        // sets the agent-wide exiting flag first, so workers terminate either
        // way, but the wait loops (readyChannel's unbounded retry, the
        // reconnect delays) must not depend on that call ordering: honoring
        // this flag keeps a lone stopXWorker() from joining a thread that can
        // block indefinitely during a collector outage. Never reset.
        std::atomic<bool> stop_requested_{false};

        void request_stop() { stop_requested_.store(true, std::memory_order_relaxed); }
        /// @brief True once this client was stopped or the agent is exiting.
        bool stopping() const {
            return stop_requested_.load(std::memory_order_relaxed) || agent_->isExiting();
        }

        /// @brief Blocks until @p channel is ready or the delay is exceeded.
        ///        Every connectivity-state transition observed while waiting
        ///        is logged through log_channel_state_change(); @p label
        ///        names the channel in those lines ("channel" for the
        ///        current one, "successor channel" during a rotation).
        bool wait_channel_ready(grpc::Channel& channel, std::chrono::milliseconds delay,
                                std::string_view label = "channel");

        /**
         * @brief One INFO line for a connectivity-state transition.
         *
         * Rate-limited per client through channel_state_reporter_ so a
         * flapping connection cannot flood the log: within one
         * `tuning_.channel_state_log_interval` a granted line reports how
         * many transitions it folds, and the rest are silent — except the
         * first transition to READY in a window that follows a loss of READY
         * (and the very first READY of the client), which is always written,
         * because the moment of recovery is the fact an outage post-mortem
         * needs most. Suppressed calls cost one relaxed increment, one clock
         * read and one relaxed load, and no formatting: the caller holds
         * channel_mutex_.
         */
        void log_channel_state_change(grpc_connectivity_state from, grpc_connectivity_state to,
                                      std::string_view label) noexcept;

        /**
         * @brief Waits under @p lock (stream_mutex_) until grpc_status_ ==
         *        STREAM_DONE, logging a WARN every
         *        tuning_.stream_wait_warn_interval it is still waiting.
         *
         * The one wait in this agent with no upper bound, and deliberately
         * so: this object IS the stream's reactor, and the gRPC callback API
         * forbids releasing a reactor while its call is outstanding — an
         * abandoned reactor is a use-after-free when OnDone finally arrives.
         * TryCancel() only requests completion, it gives no bound on it. So
         * the wait keeps waiting; the log makes it visible which client is
         * stuck at which @p stage (finish / drain / recycle) and for how
         * long, which is what a slow-shutdown report needs. Nothing is
         * logged when OnDone arrives within the first interval.
         */
        void await_stream_done(std::unique_lock<std::mutex>& lock, std::string_view stage);

        /// @brief Owning snapshot of the current transport, typed for this
        ///        client's stub; null before openChannel() / after
        ///        closeChannel(). Hold it for the whole call.
        template <typename Stub>
        std::shared_ptr<const StubTransport<Stub>> current_transport() const {
            return std::static_pointer_cast<const StubTransport<Stub>>(transport_.load());
        }

        /// @brief Publishes @p channel and @p stub as the current transport
        ///        in one atomic store, arming the next rotation. The derived
        ///        set_*_stub() helpers (tests) and create_stub() route here.
        template <typename Stub>
        void publish_transport(std::shared_ptr<grpc::Channel> channel, std::unique_ptr<Stub> stub) {
            auto transport = std::make_shared<StubTransport<Stub>>();
            transport->channel = std::move(channel);
            transport->stub = std::move(stub);
            transport->created_at = std::chrono::steady_clock::now();
            transport->generation = ++transport_generation_;
            if (transport->generation == 1) {
                // First publish: openChannel() on the init thread, which is
                // always post-fork (or a test injecting a stub) — see the
                // seeding note at jitter_rng_.
                jitter_rng_.seed(std::random_device{}());
            }
            arm_channel_rotation(transport->created_at);
            transport_.store(std::move(transport));
        }

        /// @brief Creates this client's service stub on @p channel and
        ///        publishes both via publish_transport(). Called by
        ///        openChannel() and by a successful rotation.
        virtual void create_stub(const std::shared_ptr<grpc::Channel>& channel) = 0;

        /**
         * @brief Rotates an aged or stalled channel.
         *
         * No-op while `channel_max_age_ms` is 0 or the current transport is
         * younger than its jittered max age, unless the stream-stall limit
         * has been reached (record_stream_stall), which forces one rotation
         * regardless of age and configuration. Otherwise make-before-break:
         * builds a successor channel, waits up to
         * `tuning_.channel_rotation_ready_timeout` for it to become READY,
         * and only then publishes it through create_stub(); the previous
         * transport lives on in the snapshots of whatever calls still use it.
         * A successor that does not become READY in time (collector down) is
         * dropped and the current channel kept, so an outage never costs the
         * working connection. Abandoned when the client is stopping. Never
         * throws: a failure to build the successor is logged and treated like
         * an unready one. Either way the next attempt is re-armed one
         * jittered period out.
         *
         * Runs inside readyChannel() under channel_mutex_, i.e. at every
         * worker's cycle boundary: before a span batch or metadata item is
         * sent, and while a ping/stat/command stream is (re)opened.
         *
         * Known limitation: an abandoned attempt waits a full period before
         * retrying. Keeping the candidate and polling it per cycle would
         * recover faster after a failed successor.
         */
        void rotate_channel_if_due() noexcept;
        /// @brief Re-arms channel_rotate_at_ one jittered max age after
        ///        @p from; max() while rotation is disabled.
        void arm_channel_rotation(std::chrono::steady_clock::time_point from);

        /**
         * @brief Records a stream write that hit `stream_write_timeout`.
         *
         * The one stall signal this agent has: the channel stays READY (an
         * intermediary keeps HTTP/2 keepalive satisfied) while the collector
         * backend behind it stops reading the ping/stat stream. Neither the
         * channel-ready backoff nor age-based rotation notices, so without
         * this the worker reopens stream after stream on the same stalled
         * backend forever. Once the two-condition limit in
         * GrpcClientTuning is reached, the next rotate_channel_if_due() —
         * i.e. the readyChannel() that reopens the stream — forces a
         * make-before-break rotation whose successor gets its own connection
         * (see build_channel). A stream that ends with an error status does
         * not count: gRPC noticed that failure itself and the usual
         * reconnect handles it. GrpcSpan's unary batches are not fed here
         * either: their DEADLINE_EXCEEDED conflates a stalled backend with
         * slow processing, and their completions run on gRPC threads.
         *
         * Worker thread only, like the rotation state it feeds.
         */
        void record_stream_stall();
        /// @brief A write completed (ping answered / stat write acknowledged):
        ///        the backend is reading, forget the stalls so far. Same
        ///        role as channel_ready_backoff_.reset().
        void record_stream_write_ok() { stream_stall_count_ = 0; }
        /// @brief True once both stall limits hold at @p now.
        bool stream_stall_limit_reached(std::chrono::steady_clock::time_point now) const;

        /// @brief Jittered lifetime for the stream about to open, or zero
        ///        while `stream_max_age_ms` is disabled.
        std::chrono::milliseconds next_stream_max_age();
        /**
         * @brief Lifetime of the stream about to open, capped by the time
         *        remaining until this channel is due for rotation.
         *
         * This cap is what makes ChannelMaxAgeMs sufficient on its own for
         * long-lived ping/stat/command streams: they finish through their
         * normal safe path, then readyChannel() rotates before reopening.
         * Returns zero only when both renewal controls are disabled.
         */
        std::chrono::milliseconds next_stream_renewal_delay();
        /// @brief Arms stream_expires_at_ from next_stream_renewal_delay().
        void arm_stream_expiry();
        bool stream_expired() const {
            return std::chrono::steady_clock::now() >= stream_expires_at_;
        }

        void build_grpc_context(grpc::ClientContext* context, unsigned long socket_id) const;

        /// @brief Applies the tuned unary request deadline to @p context.
        void set_request_deadline(grpc::ClientContext& context) const;
    };

    /// @brief Metadata describing an API string cached on the collector.
    struct ApiMeta {
        int32_t id_;
        int32_t type_;
        std::string api_str_;
        
        ApiMeta(int32_t id, int32_t type, std::string_view api_str) 
            : id_(id), type_(type), api_str_(api_str) {}
    };

    /// @brief Type tag for cached string metadata.
    enum StringMetaType {
        STRING_META_ERROR,
        STRING_META_SQL
    };

    /// @brief Metadata describing a cached string value (error or SQL).
    ///
    /// `str_val_` is the transmitted copy, abbreviated up front to the cap
    /// its type travels under: kMaxErrorStringLength for an error name
    /// (PStringMetaData) and kMaxSqlMetaLength for SQL (PSqlMetaData).
    /// The item also carries the id cache key the entry was stored under, so
    /// removeCacheError() / removeCacheSql() can evict exactly that entry with
    /// `remove(key, id_)`, like every other metadata kind: `error_key_` is the
    /// transmitted error name — the error cache keys by that abbreviated copy
    /// too (AgentImpl::cacheError), so no entry keeps more than
    /// kMaxErrorStringLength (+ marker) bytes of a name — and `sql_key_` is
    /// the SqlUid the SQL id cache keys by (see
    /// SqlIdCache) — 16 bytes, whatever the statement's length. The
    /// normalized SQL text itself is never kept in full: a queued SQL item
    /// holds at most kMaxSqlMetaLength (+ marker) bytes of it, so a full
    /// queue plus retry schedule during a collector outage stays bounded.
    struct StringMeta {
        int32_t id_;
        std::string str_val_;
        std::string error_key_;
        SqlUid sql_key_;
        StringMetaType type_;

        StringMeta(int32_t id, std::string_view str_val, StringMetaType type)
            : id_(id), str_val_(abbreviateString(str_val, maxLength(type))),
              error_key_(type == STRING_META_ERROR ? str_val_ : std::string()),
              sql_key_(type == STRING_META_SQL ? generate_sql_uid(str_val) : SqlUid{}),
              type_(type) {}

        /// @brief The transmitted-copy cap for @p type. Explicit per type so
        ///        an error name is never cut at the SQL cap or vice versa.
        static constexpr size_t maxLength(StringMetaType type) {
            return type == STRING_META_ERROR ? kMaxErrorStringLength
                                             : kMaxSqlMetaLength;
        }
    };

    /// @brief Metadata describing a SQL UID.
    ///
    /// `sql_` is the transmitted copy, abbreviated to kMaxSqlMetaLength up
    /// front. `cache_key_` is the whole normalized SQL the uid cache stored
    /// under, which removeCacheSqlUid() evicts by; it is left empty when the
    /// cache bypassed the statement (Sql.CacheLengthLimit), since there is no
    /// entry to evict then. Either way a queued item holds at most
    /// max(kMaxSqlMetaLength, Sql.CacheLengthLimit) bytes of SQL instead of the
    /// normalizer's 1 MiB worth. `cached_` — not the key's emptiness —
    /// says whether there is an entry to evict: the normalizer yields an
    /// empty string for input that is all comments (sql.cpp normalize()),
    /// and an empty key is below the bypass limit, so such a statement really
    /// is cached under "".
    struct SqlUidMeta {
        SqlUid uid_;
        std::string sql_;
        std::string cache_key_;
        bool cached_;

        SqlUidMeta(SqlUid uid, std::string_view sql, bool cached = true)
            : uid_(uid), sql_(abbreviateString(sql, kMaxSqlMetaLength)),
              cache_key_(cached ? std::string(sql) : std::string()),
              cached_(cached) {}
    };

    /// @brief Metadata bundle carrying exception call stacks for a span.
    struct ExceptionMeta {
        TraceId txid_;
        int64_t span_id_;
        std::string url_template_;
        std::vector<std::unique_ptr<Exception>> exceptions_;
        
        ExceptionMeta(TraceId txid, int64_t span_id, std::string_view url_template, std::vector<std::unique_ptr<Exception>>&& exceptions)
            : txid_(txid), span_id_(span_id), url_template_(url_template), exceptions_(std::move(exceptions)) {}
    };

    /// @brief Metadata item queued for transmission to the collector. The
    /// alternative it holds is the payload type; senders dispatch with
    /// std::visit (see GrpcMetadata::launch_meta_rpc).
    using MetaData = std::variant<ApiMeta, StringMeta, SqlUidMeta, ExceptionMeta>;

    // Pipeline state shared between GrpcMetadata, its worker and the async
    // completion callbacks; definitions live in grpc.cpp.
    struct MetaPipeline;
    struct PendingMetaRpc;

    /**
     * @brief gRPC client responsible for metadata upload.
     *
     * Metadata items are independent unary RPCs (the collector keys each by
     * its id), so they are pipelined: the worker launches async sends behind
     * a small in-flight permit cap and processes completions as they arrive,
     * mirroring GrpcSpan's async batch path. Items that failed transiently
     * re-enter the retry schedule; items rejected for good (a non-retryable
     * status, or PResult.success=false) are not retried. Either way the
     * dropped item releases its cache entry so the id is regenerated and
     * re-sent later — but that release is what feeds the next span's cache
     * miss, so on the rejection path it is scheduled rather than immediate
     * (see schedule_cache_release). Releasing inline would turn one permanently
     * rejecting collector into a re-send per span, bounded only by the
     * in-flight permits, with an error line each; parking the id for one retry
     * delay makes the recovery probe periodic instead.
     */
    class GrpcMetadata : public GrpcClient {
    public:
        explicit GrpcMetadata(std::shared_ptr<const Config> config,
                              const GrpcClientTuning& tuning = {});
        ~GrpcMetadata() override = default;

        /// @brief Adds metadata to the outbound queue (ownership transferred).
        ///        Only the new-metadata queue is charged for this item — the
        ///        retry schedule has its own bound (meta_retry_queue_size).
        ///        On overflow the NEW item is dropped and its cache entry
        ///        released so the id is re-registered and re-sent on next use;
        ///        the rationale is at the definition.
        void enqueueMeta(std::unique_ptr<MetaData> meta) noexcept;
        /// @brief Worker loop that sends metadata payloads.
        void sendMetaWorker();
        void stopMetaWorker();

    protected:
        using MetaStub = v1::Metadata::StubInterface;
        void set_meta_stub(std::unique_ptr<MetaStub> stub, std::shared_ptr<grpc::Channel> channel = nullptr) {
            publish_transport(std::move(channel), std::move(stub));
        }
        void create_stub(const std::shared_ptr<grpc::Channel>& channel) override;

    private:
        // Queues, retry schedule, permits, in-flight registry and completed
        // outcomes, all under the pipeline's one mutex. Heap-resident and
        // shared with the async completion callbacks — never `this` — so a
        // callback delivered after this client (or the whole agent) is
        // destroyed only touches live heap memory (see SpanBatchInflight).
        std::shared_ptr<MetaPipeline> pipeline_{};
        // Rate-limited overflow reporting (see QueueDropReporter).
        QueueDropReporter meta_drop_reporter_{};
        // Permanent rejections report on their own window rather than sharing
        // the one above: "the very first drop always reports" is per reporter,
        // and a collector that starts refusing metadata must show up in the
        // log right then, even if queue-overflow drops just closed a window.
        QueueDropReporter meta_reject_reporter_{};

        void release_failed_cache(const MetaData& meta) const;
        // Builds the type-specific request and launches the async RPC; the
        // caller's permit is owned by the completion callback once launched.
        void launch_meta_rpc(std::unique_ptr<MetaData> meta, int retry_count);
        // Reclaims the permit of a launch that threw and routes the item
        // through the normal retry path.
        void on_launch_failure(const std::shared_ptr<PendingMetaRpc>& call, bool registered,
                               std::unique_ptr<MetaData> meta, int retry_count);
        // Handles completed calls: success logs; a transient failure re-enters
        // the retry schedule, a permanent one (see is_retryable_meta_status)
        // is dropped with its cache entry released.
        void process_completed(std::vector<std::shared_ptr<PendingMetaRpc>>& done);
        // Schedules the item's next retry, or releases its cache entry once
        // the retry budget is exhausted. `retry_count` counts this failure.
        // A full retry schedule head-drops (rationale at the definition).
        // With `release_only` the scheduled entry is not re-sent: when it
        // comes due the worker only releases the cache entry.
        void retry_or_drop(std::unique_ptr<MetaData> meta, int retry_count,
                           bool release_only = false);
        // Parks a permanently rejected item for one retry delay and releases
        // its cache entry when that expires, so the id becomes re-registerable
        // at a bounded rate instead of on the very next span (see the class
        // comment). Same schedule, budget and overflow policy as a retry.
        void schedule_cache_release(std::unique_ptr<MetaData> meta);
        // Bounded wait for in-flight calls at shutdown, escalating to
        // TryCancel (mirrors GrpcSpan::await_in_flight_requests).
        void await_in_flight_requests();
        // Frees what a stopped worker leaves in the pipeline; see sendMetaWorker().
        void release_stopped_pipeline();
        // Worker loop body; sendMetaWorker() restarts it after a transient exception.
        void run_meta_worker();
    };

    /// @brief gRPC client responsible for the profiler command stream.
    class GrpcCommand : public GrpcClient {
    public:
        explicit GrpcCommand(std::shared_ptr<const Config> config,
                             const GrpcClientTuning& tuning = {});
        ~GrpcCommand() override;

        /// @brief Worker loop that receives collector commands and dispatches them.
        void commandWorker();
        /// @brief Signals the worker and every active response stream to stop
        /// without joining anything, so the shutdown signal phase never blocks;
        /// commandWorker() joins the response streams on its way out.
        void requestStopCommandWorker();
        /// @brief Stops the command stream worker and any active response streams,
        /// joining the response stream threads.
        void stopCommandWorker();

    protected:
        using CommandStub = v1::ProfilerCommandService::StubInterface;
        void set_command_stub(std::unique_ptr<CommandStub> stub, std::shared_ptr<grpc::Channel> channel = nullptr) {
            publish_transport(std::move(channel), std::move(stub));
        }
        void create_stub(const std::shared_ptr<grpc::Channel>& channel) override;

    private:
        class ActiveThreadCountStream;

        std::mutex command_worker_mutex_{};
        std::condition_variable command_worker_cv_{};
        grpc::ClientContext* command_stream_context_{nullptr};
        unsigned long socket_id_{0};

        std::mutex active_streams_mutex_{};
        std::vector<std::unique_ptr<ActiveThreadCountStream>> active_thread_count_streams_{};

        // Routes a collector command to its handler, or writes a
        // NOT_SUPPORTED_REQUEST fail message for an unknown code. Returns
        // false when the stream write failed.
        bool dispatch_command(const v1::PCmdRequest& request,
                              grpc::ClientReaderWriterInterface<v1::PCmdMessage, v1::PCmdRequest>* stream);
        bool handle_echo(const v1::PCmdRequest& request,
                         grpc::ClientReaderWriterInterface<v1::PCmdMessage, v1::PCmdRequest>* stream);
        bool handle_active_thread_count(const v1::PCmdRequest& request,
                                        grpc::ClientReaderWriterInterface<v1::PCmdMessage, v1::PCmdRequest>* stream);
        void build_active_thread_count_response(v1::PCmdActiveThreadCountRes* response,
                                                int32_t request_id,
                                                int32_t sequence_id) const;
        bool add_active_thread_count_stream(int32_t request_id);
        void cleanup_active_thread_count_streams();
        void request_stop_active_thread_count_streams();
        void stop_active_thread_count_streams();
        bool write_fail_message(const v1::PCmdRequest& request,
                                grpc::ClientReaderWriterInterface<v1::PCmdMessage, v1::PCmdRequest>* stream,
                                std::string_view message) const;
        void cancel_command_stream();
        bool wait_reconnect_delay(std::chrono::milliseconds delay);
        // Worker loop body; commandWorker() restarts it after a transient exception.
        void run_command_worker();
    };

    /// @brief gRPC client responsible for agent registration and ping.
    class GrpcAgent : public GrpcClient, public grpc::ClientBidiReactor<v1::PPing, v1::PPing> {
    public:
        explicit GrpcAgent(std::shared_ptr<const Config> config,
                           const GrpcClientTuning& tuning = {});
        ~GrpcAgent() override;

        /// @brief Registers with the collector and starts ping streaming.
        virtual GrpcRequestStatus registerAgent();

        /// @brief Boot-phase registration: sends AgentInfo repeatedly until the
        /// collector accepts it. Blocks the caller (the agent's init thread);
        /// stopAgentInfo() or agent exit interrupts the retry wait.
        /// Reports the wait with a WARN line every
        /// tuning_.registration_wait_log_interval, since NewSpan() is a noop
        /// and no stats are collected until this returns true.
        /// @return true once registration succeeded, false when stopped first.
        bool registerAgentWithRetry();

        /// @brief Worker loop that periodically sends ping requests.
        void sendPingWorker();
        void stopPingWorker();
        /// @brief Starts the periodic AgentInfo re-send scheduler.
        void startAgentInfo();
        /// @brief Non-blocking half of stopAgentInfo(): records the stop and
        /// wakes a blocked registerAgentWithRetry() or scheduler wait without
        /// joining. Used by the shutdown signal phase so every worker winds
        /// down in parallel before the joins.
        void requestStopAgentInfo();
        /// @brief Stops the scheduler and wakes a blocked
        /// registerAgentWithRetry(); joins the scheduler thread.
        void stopAgentInfo();
        /// @brief True from startAgentInfo() until the scheduler thread's body
        ///        has returned. Lock-free (no agent_info_mutex_, no
        ///        std::thread::joinable()), so the shutdown-deadline reporter
        ///        may ask while stopAgentInfo() is join()ing the thread.
        bool agentInfoRunning() const noexcept {
            return agent_info_thread_live_.load(std::memory_order_relaxed);
        }
        /// @brief Sets server metadata included in AgentInfo.
        void setServerMetaData(std::string_view server_info,
                               const std::vector<std::string>& args,
                               const std::vector<std::string>& libs,
                               std::string_view agent_version = {});

        //grpc::ClientBidiReactor
        void OnWriteDone(bool ok) override;
        void OnReadDone(bool ok) override;
        void OnDone(const grpc::Status& s) override;

    protected:
        using AgentStub = v1::Agent::StubInterface;
        void set_agent_stub(std::unique_ptr<AgentStub> stub, std::shared_ptr<grpc::Channel> channel = nullptr) {
            publish_transport(std::move(channel), std::move(stub));
        }
        void create_stub(const std::shared_ptr<grpc::Channel>& channel) override;

    private:
        struct ServerMetaData {
            std::string server_info;
            std::string agent_version;  // empty: report VERSION_STRING
            std::vector<std::string> vm_args;
            std::vector<std::string> service_libs;
        };

        v1::PPing ping_{}, pong_{};
        std::mutex ping_worker_mutex_{};
        std::condition_variable ping_cv_{};
        unsigned long socket_id_{0};
        // Set once per ping stream session when the stream starts shutting
        // down, so StartWritesDone()/RemoveHold() run exactly once no matter
        // which of the read-failure / write-failure / finish paths fires first.
        std::atomic<bool> ping_stream_closing_{false};

        std::thread agent_info_thread_;
        std::mutex agent_info_mutex_;
        std::condition_variable agent_info_cv_;
        // Which failure the boot retry loop is stuck on, for its periodic wait
        // line: a rejected registration is an operator's config problem, an
        // unreachable collector is a network one. Written by registerAgent()
        // and read by registerAgentWithRetry() on the init thread during boot;
        // atomic because the scheduler thread also calls registerAgent() once
        // boot is over.
        std::atomic<bool> last_register_rejected_{false};
        // Rate-limits registerAgent()'s failure lines (acquire() mode).
        QueueDropReporter register_failure_reporter_;
        bool agent_info_running_{false};
        bool agent_info_stop_requested_{false};
        // Set before the scheduler thread is created, cleared as its body
        // returns; see agentInfoRunning(). agent_info_running_ above is the
        // mutex-guarded start/stop bookkeeping and stays true until the join.
        std::atomic<bool> agent_info_thread_live_{false};
        bool server_meta_data_set_{false};
        ServerMetaData server_meta_data_;

        bool start_ping_stream();
        void close_ping_stream();
        void close_ping_stream_locked();
        void finish_ping_stream();
        void drain_ping_stream_on_error() noexcept;
        // Drops the last finished session's context once the worker is done
        // with streams; see sendPingWorker().
        void release_finished_ping_stream() noexcept;
        GrpcStreamStatus write_and_await_ping_stream();
        // Worker loop body; sendPingWorker() restarts it after a transient exception.
        // Returns true when it ended on a stop request; false when a stream
        // start failed, so the supervisor retries with a fresh stream.
        bool run_ping_worker();

        void agent_info_worker();
        // Worker loop body; agent_info_worker() restarts it after a transient exception.
        void run_agent_info_worker();
        bool send_agent_info_once();
        bool send_agent_info_with_retries(int max_try_count);
        bool wait_agent_info_until(std::chrono::steady_clock::time_point deadline);
        bool should_stop_agent_info() const;

        void build_agent_info(v1::PAgentInfo* agent_info, google::protobuf::Arena* arena) const;
    };

    /**
     * @brief gRPC client that sends span batches to the collector via the
     *        unary @c SendSpanBatch RPC.
     *
     * Configuration lives under @c Config::span::batch.
     *
     * - **Batching (size or time bounded).** The worker blocks up to
     *   @c flush_interval_ms for the first chunk, then gathers more until the
     *   batch reaches @c size or @c collect_deadline_ms elapses.
     * - **Async unary send.** Per-call state (context, arena, request, reply)
     *   is owned by a @c shared_ptr captured into the completion callback —
     *   never a raw @c this — so a callback firing after this client is
     *   destroyed stays memory-safe.
     * - **Concurrency.** At most @c max_concurrent_requests RPCs in flight; a
     *   batch that cannot get a permit within @c flush_interval_ms is dropped.
     * - **Overflow.** Capacity is split into transferable per-shard quotas;
     *   a full shard head-drops its oldest chunk, keeping the newest telemetry
     *   without a process-wide lock. FIFO per shard; cross-shard order is
     *   unspecified. Cumulative drops are logged at most once per minute.
     * - **Compression.** @c Config::collector.grpc.compression "gzip" (the
     *   default) compresses each batch. The first gzip batch answered UNIMPLEMENTED switches every
     *   later batch to uncompressed for this client's lifetime; batches
     *   already sent compressed are lost, as in the Java agent.
     * - **partial_success.** Rejected spans are logged, never retried.
     * - **Shutdown.** Drains remaining chunks (if the channel is connected)
     *   within @c span_shutdown_flush_budget — chunks it cannot launch inside
     *   that budget are counted as dropped — then
     *   waits @c span_shutdown_await_timeout for in-flight permits, TryCancels
     *   what remains, then waits once more.
     */
    struct SpanBatchInflight;

    class GrpcSpan : public GrpcClient {
    public:
        explicit GrpcSpan(std::shared_ptr<const Config> config,
                          const GrpcClientTuning& tuning = {});
        ~GrpcSpan() override = default;

        /// @brief Adds a span chunk to the outbound queue (ownership
        ///        transferred). On overflow the oldest chunk in the producer's
        ///        shard is head-dropped, retaining the newest telemetry.
        void enqueueSpan(std::unique_ptr<SpanChunk> span) noexcept;
        /// @brief Worker loop that drains the queue and sends spans in batches.
        void sendSpanWorker();
        /// @brief Signals the worker to stop; on a connected channel it sends
        ///        pending spans before exiting.
        void stopSpanWorker();
        /// @brief Spans this client lost, lifetime: queue overflow (oldest
        ///        overwritten) plus every send-side drop — no permit within
        ///        the flush timeout, a launch that threw, a failed RPC, spans
        ///        the collector rejected, a batch cleared while the channel
        ///        was down or on shutdown. The rate-limited "span drops"
        ///        report carries the same total.
        uint64_t droppedSpans() const noexcept;

    protected:
        /// @brief Whether the span channel can carry the shutdown drain right
        /// now, asked without waiting (readyChannel() refuses to wait once the
        /// agent is exiting). Virtual so tests can drive the drain without a
        /// live collector, like GrpcStats::stats_channel_ready().
        virtual bool span_channel_ready() const;
        using SpanStub = v1::Span::StubInterface;
        void set_span_stub(std::unique_ptr<SpanStub> stub, std::shared_ptr<grpc::Channel> channel = nullptr) {
            publish_transport(std::move(channel), std::move(stub));
        }
        void create_stub(const std::shared_ptr<grpc::Channel>& channel) override;

    private:
        ShardedBoundedQueue<std::unique_ptr<SpanChunk>> span_queue_;

        // Queue operations never take this wait mutex. It only closes the race
        // between the single consumer checking all shards and sleeping.
        // Producers touch it only while the consumer is actually waiting; the
        // queue's short-held locks are independent per producer shard.
        std::mutex span_wait_mutex_{};
        std::condition_variable span_queue_cv_{};
        std::atomic<bool> span_consumer_waiting_{false};
        // Raised only while collect_batch accumulates a batch, where producer
        // wakeups are otherwise off. A producer takes the wait mutex on this
        // flag just when its own shard has reached the wake watermark, so an
        // ordinary enqueue still pays nothing while a burst does not have to sit
        // out the rest of a collect slice with the queue head-dropping.
        std::atomic<bool> span_consumer_accumulating_{false};
        // Rate-limited drop reporting, fed the queue's own drop counter plus
        // the send-side count via report_if_due() — see maybe_log_span_drops().
        QueueDropReporter span_drop_reporter_;

        // Permit-based semaphore that caps the number of concurrently in-flight
        // SendSpanBatch RPCs, plus a registry of the in-flight call contexts so
        // shutdown can cancel them. Heap-resident and shared with the async
        // completion callbacks so a late callback never touches this object.
        std::shared_ptr<SpanBatchInflight> inflight_{};

        void collect_batch(std::vector<std::unique_ptr<SpanChunk>>& buffer);
        void maybe_log_span_drops();
        bool wait_dequeue_until(std::unique_ptr<SpanChunk>& span,
                                std::chrono::steady_clock::time_point deadline);
        /// @param shard_activated true when the enqueue activated a shard for
        ///        the first time; the notify then takes the wait mutex
        ///        unconditionally (see ShardedBoundedQueue::enqueue).
        /// @param queue_pressured true when the enqueue left its home shard at
        ///        or above the wake watermark; the notify then also reaches a
        ///        consumer that is accumulating a batch, not just one that is
        ///        idle-waiting.
        void notify_span_worker(bool shard_activated = false,
                                bool queue_pressured = false);
        /// @param permit_timeout how long to wait for an in-flight permit
        ///        before dropping the batch; the periodic sender passes the
        ///        flush interval, the shutdown drain what is left of its budget.
        ///        It bounds the call's permit waits together: a batch split
        ///        over Collector.Grpc.MaxSendMessageSize spends it once, not
        ///        once per request.
        void send_batch_async(std::vector<std::unique_ptr<SpanChunk>>& batch,
                              std::chrono::milliseconds permit_timeout);
        void send_batch_async(std::vector<std::unique_ptr<SpanChunk>>& batch);
        /// Takes a permit, waiting for one until @p deadline at most; a
        /// deadline already past still takes a permit that is free now.
        bool try_acquire_permit(std::chrono::steady_clock::time_point deadline);
        bool try_acquire_all_permits(std::chrono::milliseconds timeout);
        void await_in_flight_requests();
        void flush_remaining(std::vector<std::unique_ptr<SpanChunk>>& pending_batch);
        // Worker loop body; sendSpanWorker() restarts it after a transient exception.
        void run_span_worker(std::vector<std::unique_ptr<SpanChunk>>& pending_batch);
    };

    /// @brief gRPC client that streams agent and URL statistics to the collector.
    ///
    /// With @c Config::collector.grpc.compression "gzip" (the default) each
    /// stream is opened gzip-compressed; gRPC sends a message uncompressed when
    /// gzip does not shrink it. The first gzip stream the collector fails with
    /// UNIMPLEMENTED switches every later stream to uncompressed, as in the Java
    /// agent's StatGrpcDataSender; the message written on it is lost.
    class GrpcStats : public GrpcClient, public grpc::ClientWriteReactor<v1::PStatMessage> {
    public:
        explicit GrpcStats(std::shared_ptr<const Config> config,
                           const GrpcClientTuning& tuning = {});
        ~GrpcStats() override = default;

        /// @brief Queues a token for @p stats; the payload is read from the
        ///        producer's buffer when the token is consumed (see next_write).
        void enqueueStats(StatsType stats) noexcept;
        /// @brief Worker loop that streams statistics.
        void sendStatsWorker();
        void stopStatsWorker();

        //grpc::ClientWriteReactor
        void OnWriteDone(bool ok) override;
        void OnDone(const grpc::Status& status) override;

    protected:
        using StatStub = v1::Stat::StubInterface;
        void set_stats_stub(std::unique_ptr<StatStub> stub, std::shared_ptr<grpc::Channel> channel = nullptr) {
            publish_transport(std::move(channel), std::move(stub));
        }
        void create_stub(const std::shared_ptr<grpc::Channel>& channel) override;

        // At most one token per StatsType (enqueueStats coalesces), so the
        // queue never holds more than two entries and needs no capacity
        // bound. Protected so tests can inspect what a stalled stream left
        // pending.
        std::vector<StatsType> stats_queue_{};
        std::mutex stats_queue_mutex_{};
        std::condition_variable stats_queue_cv_{};

        /// @brief Builds the next message into msg_: the next part of a
        ///        URL-stat snapshot split over Collector.Grpc.MaxSendMessageSize
        ///        while one is pending, otherwise one queued token's payload.
        /// @return STREAM_WRITE when msg_ is ready to be written, or
        ///         STREAM_CONTINUE when there is nothing to send — an empty
        ///         queue, or a URL-stat token with no completed tick behind
        ///         it. Protected so tests can assert the no-message case
        ///         without a live stream.
        GrpcStreamStatus next_write();

        /// @brief Builds the next shutdown URL-stat message into msg_: the
        /// rest of a split periodic send, then every tick still held in
        /// completed_ plus the tick that was being collected, via
        /// takeSnapshot(include_in_progress = true), over as many calls as
        /// Collector.Grpc.MaxSendMessageSize requires.
        ///
        /// Separate from next_write() because it is not token-driven — the
        /// worker has already left its queue wait by the time it runs — and
        /// because only here is include_in_progress correct: the agent is
        /// exiting, so no later entry will arrive to cut that tick.
        /// @return STREAM_WRITE when msg_ is ready, or STREAM_CONTINUE when
        ///         there was nothing left to flush or the channel was not
        ///         READY (the entries are then counted as dropped). Protected,
        ///         with the readiness probe as its own virtual, so tests can
        ///         drive both branches without a live collector.
        GrpcStreamStatus build_shutdown_url_stat_write();
        /// @brief Whether the stats channel can carry a write right now,
        /// asked without waiting: readyChannel() refuses to wait once the
        /// agent is exiting, so the shutdown flush probes the channel state
        /// directly, the way GrpcSpan::flush_remaining does.
        virtual bool stats_channel_ready() const;
        /// @brief URL-stat entries the shutdown flush had to drop because
        /// there was no READY channel (or no live stream) to send them on.
        uint64_t shutdown_dropped_url_stats() const {
            return shutdown_dropped_url_stats_.load(std::memory_order_relaxed);
        }
        /// @brief URL-stat entries dropped because each, on its own, is over
        /// Collector.Grpc.MaxSendMessageSize, so no message could carry it.
        uint64_t oversize_dropped_url_stats() const {
            return oversize_dropped_url_stats_.load(std::memory_order_relaxed);
        }
        /// @brief The message build_shutdown_url_stat_write()/next_write()
        ///        last built; owned by arena_, so only valid until the write
        ///        completes. Protected for the flush assertions.
        const v1::PStatMessage* pending_message() const { return msg_; }

        /// @brief Sends the ticks the collectors still hold, once, over the
        /// live stats stream on the way out.
        void flush_url_stats_on_shutdown();

    private:
        /// @brief Frees msg_ and its arena. Call only under stream_mutex_ once
        ///        grpc_status_ != STREAM_WRITE, i.e. no StartWrite references
        ///        msg_ any more; idempotent.
        void release_written_message_locked() noexcept;

        /// Owns msg_. Reset by the worker under stream_mutex_ (see
        /// release_written_message_locked), never on a gRPC callback thread.
        google::protobuf::Arena arena_{};
        v1::PStatMessage* msg_{};
        std::atomic<uint64_t> shutdown_dropped_url_stats_{0};
        std::atomic<uint64_t> oversize_dropped_url_stats_{0};
        // URL-stat entries taken from UrlStats but not written yet. gRPC
        // refuses a message over Collector.Grpc.MaxSendMessageSize whole, so a
        // snapshot too large for one goes out in several, one per write
        // (build_url_stat_message), ahead of the next token. The front
        // snapshot's entries before url_stat_cursor_ are written or dropped;
        // a second one is queued behind it only by the shutdown flush. Worker
        // thread only, under stream_mutex_ like msg_; the cursor is valid
        // only while the backlog is not empty.
        std::deque<std::unique_ptr<UrlStatSnapshot>> url_stat_backlog_;
        UrlStatSnapshot::UrlStatMap::const_iterator url_stat_cursor_{};
        // True only while flush_url_stats_on_shutdown()'s own write is
        // pending. Guarded by stream_mutex_, which every reader and writer
        // holds, so it needs no atomicity of its own.
        bool shutdown_flush_writing_{false};
        google::protobuf::Empty reply_{};
        // Set once per stats stream session when the stream starts shutting
        // down, so StartWritesDone()/RemoveHold() run exactly once no matter
        // which of the write-failure / write-timeout / finish paths fires
        // first (mirrors GrpcAgent::ping_stream_closing_).
        std::atomic<bool> stats_stream_closing_{false};
        // Raised by the first gzip stream the collector fails with
        // UNIMPLEMENTED. Worker thread only, like every stream start.
        bool stats_compression_fallback_{false};
        bool stats_gzip() const {
            return config_->collector.grpc.compression == "gzip" && !stats_compression_fallback_;
        }

        /// @brief True when both stat and URL-stat reporting are disabled
        /// (boot-time, non-reloadable flags).
        bool stats_disabled() const {
            return !config_->stat.enable && !config_->http.url_stat.enable;
        }

        /// @brief Queues @p snapshot's entries behind the backlog's; an empty
        /// or null one adds nothing.
        void push_url_stat_backlog(std::unique_ptr<UrlStatSnapshot> snapshot);
        /// @brief Entries in the backlog not yet written or dropped.
        size_t url_stat_backlog_entries() const noexcept;
        /// @brief Empties the backlog, counting what it held as dropped on
        /// shutdown; returns that count.
        size_t drop_url_stat_backlog() noexcept;
        /// @brief Builds into msg_ the next message of the backlog: as many
        /// of its entries as fit within Collector.Grpc.MaxSendMessageSize,
        /// in order, all of them when the limit is -1. An entry over the
        /// limit on its own is dropped and counted. STREAM_CONTINUE when
        /// nothing sendable was left.
        GrpcStreamStatus build_url_stat_message();

        bool start_stats_stream();
        GrpcStreamStatus write_and_await_stats_stream();
        void finish_stats_stream();
        void close_stats_stream_locked();
        void drain_stats_stream_on_error() noexcept;
        // Drops the last finished session's context and message once the
        // worker is done with streams; see sendStatsWorker().
        void release_finished_stats_stream() noexcept;

        // Worker loop body; sendStatsWorker() restarts it after a transient exception.
        // Returns true when it ended on a stop request; false when a stream
        // start failed, so the supervisor retries with a fresh stream.
        bool run_stats_worker();
    };
}  // namespace pinpoint
