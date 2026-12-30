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

#include <cassert>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <string>
#include <exception>
#include <iterator>
#include <utility>
#include <condition_variable>
#include <mutex>
#include <new>
#include <optional>
#include <stdexcept>
#include <vector>
#include <pthread.h>
#include <unistd.h>

#include "absl/strings/match.h"

#include "logging.h"
#include "noop.h"
#include "agent.h"
#include "global_agent.h"
#include "object_name.h"
#include "sql.h"
#include "utility.h"

namespace pinpoint {

    // Global agent singleton whose readers bypass the writer mutex
    namespace {
        // Serializes global-agent WRITERS only (StartAgent, Shutdown, the
        // test helpers). Readers never take it: GlobalAgent() goes through the
        // AtomicSharedPtr below, so per-request lookups cannot contend with a
        // create/reload that holds this mutex across make_config()'s file I/O
        // and YAML parsing.
        // Recursive so a host log sink that breaks its contract and calls
        // Shutdown() while StartAgent() logs under this writer lock does not
        // self-deadlock (see pinpoint::LogSink: a sink must not).
        std::recursive_mutex global_agent_mutex;

        // Heap-allocated and never destroyed so its own static destruction
        // cannot release the last AgentImpl: tearing the agent down during
        // __cxa_atexit (thread joins, gRPC channel teardown, logging through
        // possibly-destroyed singletons) is unsafe for a library embedded in a
        // host application. A global agent is torn down through explicit
        // Shutdown(); a non-global instance can still die with its last owner.
        //
        // SnapshotCache::Uncached (the default) is load-bearing for the same
        // invariant: a ThreadCached holder would pin the agent in every reader
        // thread's TLS until its next load or exit, deferring the final
        // release — and ~AgentImpl — into thread/process teardown.
        AtomicSharedPtr<AgentImpl>& global_agent() {
            static auto* holder = new AtomicSharedPtr<AgentImpl>();
            return *holder;
        }

        // Hard wall-clock bound for the blocking phase of do_shutdown(). gRPC
        // cancellation is best-effort and the config watcher can sit in a
        // filesystem call on a hung mount, so the joins cannot be bounded
        // individually; the whole blocking teardown runs under this deadline
        // and is handed to a detached reaper when it expires (see
        // teardown_workers_with_deadline()).
        constexpr std::chrono::milliseconds kDefaultShutdownDeadline{3000};
        std::atomic<std::chrono::milliseconds::rep> shutdown_deadline_ms{
            kDefaultShutdownDeadline.count()};

        std::chrono::milliseconds agent_shutdown_deadline() {
            return std::chrono::milliseconds{shutdown_deadline_ms.load(std::memory_order_relaxed)};
        }

        // Set while this thread runs a config reload under some agent's
        // reload_mutex_. A host log sink must not call ReloadAgentConfig()
        // (see pinpoint::LogSink), but one that does from a line the reload
        // logs would take reload_mutex_ again on the same thread and deadlock;
        // reloadConfigFromYaml() refuses instead.
        thread_local bool config_reload_in_progress = false;

        struct ConfigReloadScope {
            ConfigReloadScope() noexcept { config_reload_in_progress = true; }
            ~ConfigReloadScope() { config_reload_in_progress = false; }
            ConfigReloadScope(const ConfigReloadScope&) = delete;
            ConfigReloadScope& operator=(const ConfigReloadScope&) = delete;
        };
    }

    namespace {
        // Opt-in process-exit hook (AgentOptions::install_atexit_shutdown).
        // Registered at most once per process; at exit it shuts down whichever
        // agent is the global agent then, so StartAgent() cycles after the
        // registering one are covered too. Nothing here runs unless a host
        // asked for it: the default keeps the "no teardown during
        // __cxa_atexit" invariant documented at global_agent() above.
        std::atomic<bool> atexit_shutdown_hook_installed_{false};

        // Set while atexit_shutdown_hook() runs. teardown_workers_with_deadline()
        // reads it to refuse the detach-on-deadline path: a teardown runner
        // detached from an atexit handler would keep tearing down gRPC and
        // logging state on its own thread while __cxa_finalize continues to
        // destroy statics on the main thread — a crash at exit rather than the
        // clean one the hook exists to provide. Joining unbounded instead
        // trades a slow exit for that.
        std::atomic<bool> atexit_shutdown_hook_running_{false};

        void atexit_shutdown_hook() noexcept {
            std::shared_ptr<AgentImpl> agent;
            try {
                std::lock_guard<std::recursive_mutex> lock(global_agent_mutex);
                agent = global_agent().load();
            } catch (...) {}
            if (agent) {
                // Shutdown() (not a plain release) so the teardown is the
                // shared-owned one: a straggler past the deadline is parked on
                // a keep-alive instead of a deferred destroy.
                atexit_shutdown_hook_running_.store(true, std::memory_order_release);
                agent->Shutdown();
                atexit_shutdown_hook_running_.store(false, std::memory_order_release);
            }
        }

        // Called with global_agent_mutex held, right after the agent has been
        // published. A failed std::atexit (table full) is logged and leaves
        // the flag clear so a later StartAgent() retries.
        void maybe_install_atexit_shutdown_hook(const AgentOptions& options) {
            if (!options.install_atexit_shutdown ||
                atexit_shutdown_hook_installed_.load(std::memory_order_acquire)) {
                return;
            }
            if (std::atexit(&atexit_shutdown_hook) != 0) {
                LOG_WARN("failed to register the atexit shutdown hook; "
                         "call Shutdown() explicitly before the process exits");
                return;
            }
            atexit_shutdown_hook_installed_.store(true, std::memory_order_release);
            LOG_INFO("atexit shutdown hook installed");
        }
    }

    bool atexit_shutdown_hook_installed() {
        return atexit_shutdown_hook_installed_.load(std::memory_order_acquire);
    }

    void set_agent_shutdown_deadline(std::chrono::milliseconds deadline) {
        shutdown_deadline_ms.store(deadline.count() > 0 ? deadline.count()
                                                        : kDefaultShutdownDeadline.count(),
                                   std::memory_order_relaxed);
    }

    AgentImpl::AgentImpl(std::shared_ptr<const Config> cfg,
                         std::unique_ptr<GrpcAgent> grpc_agent,
                         std::unique_ptr<GrpcMetadata> grpc_metadata,
                         std::unique_ptr<GrpcSpan> grpc_span,
                         std::unique_ptr<GrpcStats> grpc_stat,
                         std::unique_ptr<GrpcCommand> grpc_command,
                         int32_t app_type,
                         size_t cache_size) :
        logger_generation_(Logger::getInstance().generation()),
        grpc_agent_(std::move(grpc_agent)),
        grpc_metadata_(std::move(grpc_metadata)),
        grpc_span_(std::move(grpc_span)),
        grpc_stat_(std::move(grpc_stat)),
        grpc_command_(std::move(grpc_command)),
        start_time_(to_milli_seconds(std::chrono::system_clock::now())),
        trace_id_sequence_(1) {

        // cfg is required: build_runtime() below dereferences it, and every
        // caller (make_agent(), the tests) hands in a validated config. A null
        // cfg is a programming error, not a runtime condition to tolerate.
        assert(cfg);

        // Snapshot the immutable identity fields once. retainNonReloadableFrom()
        // keeps them fixed across reloads, so the per-request getters below can
        // serve them without touching the atomic runtime_.
        app_type_ = app_type;
        app_name_ = cfg->app_name_;
        agent_id_ = std::make_shared<const std::string>(cfg->agent_id_);
        agent_name_ = cfg->agent_name_;
        service_name_ = cfg->service_name_;
        cluster_namespace_ = cfg->cluster_namespace_;
        trace_id_version_ = cfg->trace_id_version_;

        // Shared (see the member declarations): build_runtime() below hangs
        // both sinks off every runtime generation so spans reach them without
        // an agent keep-alive.
        agent_stats_ = std::make_shared<AgentStats>(this);
        // The send worker's timed wait follows Stat.BatchInterval; a completed
        // tick wakes it immediately regardless. Boot-time value: the key is
        // not reloadable (see Config::retainNonReloadableFrom).
        url_stats_ = std::make_shared<UrlStats>(this, URL_STAT_TICK_INTERVAL,
                                                std::chrono::milliseconds(cfg->stat.collect_interval));

        // Each cache shards its store by kDefaultCacheShardCount (see
        // ShardedLruCache): the api cache in particular is hit once per span
        // plus once per named span event, so a single rwlock's cache line
        // would ping-pong across all request threads.
        //
        // Sql.CacheLengthLimit additionally caps what the text-keyed SQL
        // caches (raw, uid) may retain (see kNoCacheLengthLimit): the
        // normalizer admits statements up to kMaxNormalizedSqlLength, so
        // without it a 1024-entry text-keyed cache is ~1GB in the worst case.
        // Startup-only, like the cache sizes themselves. Deliberately not
        // applied to sql_cache_: its ids come from a sequence, so a bypassed
        // statement would burn a fresh id — and a fresh StringMeta — on every
        // single use. It needs no such bound either: it is keyed by the
        // statement's 16-byte SqlUid (see SqlIdCache), so an entry costs the
        // same whatever the statement's length.
        //
        // Sql.CacheSize sizes the three SQL caches only (see kDefaultCacheSize
        // for why api/error keep the ctor parameter). make_config() has
        // already confined it to [1, 65536], so the cast is safe.
        const size_t sql_cache_size = static_cast<size_t>(cfg->sql.cache_size);
        const size_t sql_cache_length_limit =
            cfg->sql.cache_length_limit < 0
                ? kNoCacheLengthLimit
                : static_cast<size_t>(cfg->sql.cache_length_limit);
        // Only the UID cache expires: a hit there suppresses re-publication of
        // metadata whose collector-side row has a TTL of its own, so an entry
        // that outlives that row leaves the UI with no SQL text (see
        // SqlUidCache). The id caches have no equivalent problem, so they are
        // left alone.
        const CacheExpiry sql_uid_expiry{
            cfg->sql.cache_expire_hours > 0
                ? std::chrono::duration_cast<CacheExpiry::Clock::duration>(
                      std::chrono::hours(cfg->sql.cache_expire_hours))
                : CacheExpiry::Clock::duration::zero()};
        api_cache_ = std::make_unique<ApiIdCache>(cache_size);
        error_cache_ = std::make_unique<IdCache>(cache_size);
        sql_cache_ = std::make_unique<SqlIdCache>(sql_cache_size);
        sql_uid_cache_ = std::make_unique<SqlUidCache>(
            sql_cache_size, kDefaultCacheShardCount, sql_cache_length_limit,
            sql_uid_expiry);
        raw_sql_cache_ = std::make_unique<RawSqlCache>(
            sql_cache_size, kDefaultCacheShardCount, sql_cache_length_limit);
        sql_normalizer_ = std::make_unique<const SqlNormalizer>(
            kMaxNormalizedSqlLength, cfg->sql.remove_comments);

        // Initial build: no previous runtime, so every component is created
        // and published together in one atomic store. The constructor stays
        // "cold": it starts no threads, opens no gRPC channel and installs no
        // config-file watcher — Start() does all of that. The split keeps
        // construction infallible past this point and lets tests exercise a
        // built-but-offline agent.
        apply_config(std::move(cfg));
    }

    namespace {
        // Blocks (nearly) all signals on the calling thread for the enclosing
        // scope, restoring the previous mask on exit. Threads created inside
        // the scope inherit the mask, and threads THEY create — gRPC's
        // internals and the init thread's worker pool — inherit it
        // transitively, so signal-driven hosts (an nginx worker relying on a
        // process-directed signal to interrupt its own epoll_wait) keep
        // receiving signals on a host thread. The synchronous fatal signals —
        // hardware faults and seccomp's SIGSYS — stay unblocked: a crash
        // inside an agent thread must still raise the normal fatal signal.
        class ScopedSignalBlock {
        public:
            ScopedSignalBlock() noexcept {
                sigset_t all_blocked;
                sigfillset(&all_blocked);
                sigdelset(&all_blocked, SIGABRT);
                sigdelset(&all_blocked, SIGBUS);
                sigdelset(&all_blocked, SIGFPE);
                sigdelset(&all_blocked, SIGILL);
                sigdelset(&all_blocked, SIGSEGV);
                sigdelset(&all_blocked, SIGSYS);
                restore_ = pthread_sigmask(SIG_SETMASK, &all_blocked, &saved_) == 0;
            }
            ~ScopedSignalBlock() noexcept {
                if (restore_) {
                    pthread_sigmask(SIG_SETMASK, &saved_, nullptr);
                }
            }
            ScopedSignalBlock(const ScopedSignalBlock&) = delete;
            ScopedSignalBlock& operator=(const ScopedSignalBlock&) = delete;

        private:
            sigset_t saved_{};
            bool restore_{false};
        };
    }

    bool AgentImpl::Start() noexcept try {
        // Serialized against do_shutdown() (see lifecycle_mutex_): a
        // concurrent Shutdown() waits for the writes to owner_pid_ and
        // init_thread_ below to be published before tearing down, and a
        // Start() arriving after (or during) shutdown refuses instead of
        // spawning workers nobody will ever join.
        std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
        if (shutting_down_) {
            // Terminal, not transient: shutting_down_ is never cleared, so this
            // instance stays offline for the rest of the process and every span
            // it hands out is a noop span. Logged at error level in addition
            // to the false return, because the usual cause is a host trying
            // to restart a shut-down agent instead of building a fresh one
            // through StartAgent().
            LOG_ERROR("agent start rejected: this agent was shut down and cannot "
                      "be restarted; create a new agent with StartAgent()");
            return false;
        }

        // An agent object inherited across fork() must not be (re)started
        // here: the parent's Start() already claimed it (its threads and any
        // gRPC runtime live in the parent only), and gRPC cannot be freshly
        // initialized in a child forked after grpc_init. The supported model
        // is StartAgent() in the process that traces — a master must not
        // start an agent before forking.
        if (owner_pid_ != 0 && owner_pid_ != current_pid()) {
            warn_fork_inheritance();
            return false;
        }

        // Once a Start() launches initialization, later calls are successful
        // no-ops: the agent IS running. Synchronous setup failures reset
        // started_ in the catch handlers below, and the false return makes
        // StartAgent() skip publishing, so the next StartAgent() call
        // rebuilds and retries from scratch.
        if (started_.exchange(true)) {
            return true;
        }

        owner_pid_ = current_pid();

        // gRPC and fork(): the constructor triggers no grpc_init — nothing is
        // built until openChannel() runs from init_grpc_workers below — so
        // this Start() performs the process's first, fresh gRPC init. That is
        // gRPC's own "instantiate gRPC objects only after fork()" pattern,
        // needing no pthread_atfork handlers or GRPC_ENABLE_FORK_SUPPORT. (It
        // assumes the HOST likewise does not use gRPC before forking.)

        // Every agent thread descends from the two spawns below, so blocking
        // signals for the rest of this function keeps process-directed
        // signals away from all of them (see ScopedSignalBlock). The caller's
        // mask is restored when Start() returns or unwinds.
        ScopedSignalBlock signal_block;

        // Start the config-file watcher BEFORE spawning init_thread_ so that, if
        // thread creation throws, no joinable std::thread member exists yet and
        // the stack unwinds without hitting a joinable-thread destructor.
        // The watcher is opt-in (EnableConfigFileWatcher, default off) and the
        // toggle is consumed only here, which is why it is non-reloadable.
        const auto watch_path = resolve_config_file_path(options_);
        if (!watch_path.empty() && getConfig()->enable_config_file_watcher) {
            config_watcher_ = std::make_unique<ConfigFileWatcher>(watch_path, [this] {
                // make_config(options_, old) returns the final reload config —
                // non-reloadable fields retained, logger already reconfigured
                // — and re-reads the file itself. Runs on the watcher thread;
                // teardown_workers() joins the watcher while the agent is
                // still guaranteed alive, so `this` stays valid throughout.
                // Built under reload_mutex_ (see there): a ReloadAgentConfig()
                // between the build and the store would otherwise be lost.
                std::lock_guard<std::mutex> reload_lock(reload_mutex_);
                ConfigReloadScope reload_scope;
                auto new_cfg = make_config(options_, getConfig());
                if (new_cfg) {
                    apply_config(std::move(new_cfg));
                    LOG_INFO("agent config reloaded");
                }
            });
            config_watcher_->start();
        }

        try {
            spawn_worker(kInit);
        } catch (...) {
            if (config_watcher_) {
                config_watcher_->stop();
            }
            throw;
        }
        return true;
    } catch (const std::exception& e) {
        try { LOG_ERROR("agent start failed: exception = {}", e.what()); } catch (...) {}
        enabled_ = false;
        started_ = false;
        return false;
    } catch (...) {
        try { LOG_ERROR("agent start failed: unknown exception"); } catch (...) {}
        enabled_ = false;
        started_ = false;
        return false;
    }

    void AgentImpl::warn_fork_inheritance() const noexcept {
        if (fork_misuse_warned_.exchange(true)) {
            return;
        }
        try {
            LOG_ERROR("agent was started in another process (pid {}); this process inherited it "
                      "across fork() and cannot use it — call StartAgent() in this process instead",
                      static_cast<long>(owner_pid_));
        } catch (...) {}
    }

    std::shared_ptr<const Config> AgentImpl::getConfig() const {
        const auto& runtime = runtime_.load_cached_ref();
        return runtime ? runtime->config : nullptr;
    }

    SpanConfigSnapshot AgentImpl::GetConfigSnapshot() const try {
        const auto config = getConfig();
        return config ? make_config_snapshot(*this, *config) : SpanConfigSnapshot{};
    } catch (...) {
        // Public API boundary: snapshot building only copies strings/vectors,
        // but an allocation failure must not leak into the embedder.
        return {};
    }

    // Served from the construction-time snapshot (see ctor): these never change
    // for the agent's lifetime, so no atomic config_ load is needed.
    const std::string& AgentImpl::getAppName() const {
        return app_name_;
    }

    int32_t AgentImpl::getAppType() const {
        return app_type_;
    }

    const std::string& AgentImpl::getAgentId() const {
        return *agent_id_;
    }

    const std::string& AgentImpl::getServiceName() const {
        return service_name_;
    }

    const std::string& AgentImpl::getClusterNamespace() const {
        return cluster_namespace_;
    }

    void AgentImpl::build_header_recorders(AgentRuntime& rt, const Config& cfg) {
        const struct {
            int32_t annotation_key;
            const std::vector<std::string>& config_value;
            std::shared_ptr<HttpHeaderRecorder>& dst;
        } rows[] = {
            {ANNOTATION_HTTP_REQUEST_HEADER,  cfg.http.server.rec_request_header,  rt.http_srv_header_recorder[HTTP_REQUEST]},
            {ANNOTATION_HTTP_RESPONSE_HEADER, cfg.http.server.rec_response_header, rt.http_srv_header_recorder[HTTP_RESPONSE]},
            {ANNOTATION_HTTP_COOKIE,          cfg.http.server.rec_request_cookie,  rt.http_srv_header_recorder[HTTP_COOKIE]},
            {ANNOTATION_HTTP_REQUEST_HEADER,  cfg.http.client.rec_request_header,  rt.http_cli_header_recorder[HTTP_REQUEST]},
            {ANNOTATION_HTTP_RESPONSE_HEADER, cfg.http.client.rec_response_header, rt.http_cli_header_recorder[HTTP_RESPONSE]},
            {ANNOTATION_HTTP_COOKIE,          cfg.http.client.rec_request_cookie,  rt.http_cli_header_recorder[HTTP_COOKIE]},
        };

        for (const auto& row : rows) {
            if (!row.config_value.empty()) {
                row.dst = std::make_shared<HttpHeaderRecorder>(row.annotation_key, row.config_value);
            }
        }
    }

    std::shared_ptr<const AgentRuntime> AgentImpl::build_runtime(
            std::shared_ptr<const Config> cfg) {
        // Stateless components are rebuilt unconditionally. A reload only fires
        // when the config file's mtime actually changed (see ConfigFileWatcher),
        // so this runs on operator edits, not on a timer: the cost is one
        // pattern compile per edit. The sampler and the exception-chain limiter
        // are the exception — they carry accumulated state, so they are
        // carried over whenever their backing config is unchanged (see below).
        //
        // Null on the constructor's first call, which builds everything fresh.
        const auto prev = runtime_.load();
        const Config* prev_cfg = prev ? prev->config.get() : nullptr;

        auto rt = std::make_shared<AgentRuntime>();
        rt->config = std::move(cfg);
        // Not config-derived: every generation shares the same stats sinks,
        // so spans admitted under different generations aggregate into one
        // place (see AgentRuntime::stats for why spans take them from the
        // runtime instead of an agent keep-alive).
        rt->stats = agent_stats_;
        rt->url_stats = url_stats_;
        const Config& c = *rt->config;

        // Carried over when every Sampling.* key is unchanged. Rebuilding
        // restarts the sampler's counter at 0, and the counter is tested
        // pre-increment, so `CounterRate: 100` would sample the very next
        // request after any unrelated config edit; the throughput buckets would
        // likewise start empty and hand out a fresh second of burst. Type is
        // compared case-insensitively, the way it is resolved below; swapping
        // the COUNTER/COUNTING aliases still rebuilds, which is harmless.
        const bool same_sampling =
            prev_cfg != nullptr &&
            absl::EqualsIgnoreCase(prev_cfg->sampling.type, c.sampling.type) &&
            prev_cfg->sampling.counter_rate == c.sampling.counter_rate &&
            prev_cfg->sampling.percent_rate == c.sampling.percent_rate &&
            prev_cfg->sampling.new_throughput == c.sampling.new_throughput &&
            prev_cfg->sampling.cont_throughput == c.sampling.cont_throughput;

        if (same_sampling) {
            rt->sampler = prev->sampler;
        } else {
            std::unique_ptr<Sampler> sampler;
            if (absl::EqualsIgnoreCase(c.sampling.type, PERCENT_SAMPLING)) {
                sampler = std::make_unique<PercentSampler>(c.sampling.percent_rate);
            } else {
                sampler = std::make_unique<CounterSampler>(c.sampling.counter_rate);
            }
            // Non-positive throughput creates no limiter, so the default config
            // gets the plain pass-through sampler.
            rt->sampler = std::make_shared<TraceSampler>(this, std::move(sampler),
                                                         c.sampling.new_throughput,
                                                         c.sampling.cont_throughput);
        }

        // An error storm produces one exception metadata per errored span, so
        // new chains are admitted at most CallstackTraceNewThroughput per second
        // and the rest are recorded as plain errors without a call stack.
        // Non-positive is unlimited, null.
        //
        // Carried over on an unchanged throughput for the same reason as the
        // sampler: a rebuilt bucket is a full second of exception chains, so a
        // reload during an error storm would lift the cap it exists to enforce.
        if (prev_cfg != nullptr &&
            prev_cfg->callstack_trace_new_throughput == c.callstack_trace_new_throughput) {
            rt->exception_chain_limiter = prev->exception_chain_limiter;
        } else {
            rt->exception_chain_limiter = c.callstack_trace_new_throughput > 0
                ? std::make_shared<RateLimiter>(
                      static_cast<uint64_t>(c.callstack_trace_new_throughput))
                : nullptr;
        }

        // An empty config list means the filter is off, represented as null.
        rt->http_url_filter = c.http.server.exclude_url.empty()
            ? nullptr : std::make_shared<HttpUrlFilter>(c.http.server.exclude_url);
        rt->http_method_filter = c.http.server.exclude_method.empty()
            ? nullptr : std::make_shared<HttpMethodFilter>(c.http.server.exclude_method);
        rt->http_status_errors = c.http.server.status_errors.empty()
            ? nullptr : std::make_shared<HttpStatusErrors>(c.http.server.status_errors);

        build_header_recorders(*rt, c);
        return rt;
    }

    void AgentImpl::apply_config(std::shared_ptr<const Config> cfg) {
        // Refresh the prepareSql() fast-path flag (see raw_sql_cache_enabled_).
        // Relaxed and slightly ahead of the runtime_ swap below: prepareSql
        // tolerates a stale value for the instant around a reload.
        raw_sql_cache_enabled_.store(cfg->sql.enable_raw_sql_cache,
                                     std::memory_order_relaxed);
        runtime_.store(build_runtime(std::move(cfg)));
    }

    void AgentImpl::reloadConfig(std::shared_ptr<const Config> cfg) {
        // Serialize writers so the two stores in apply_config stay paired: a
        // test-driven reload and the config-file watcher thread could
        // otherwise interleave and leave raw_sql_cache_enabled_ describing a
        // different generation than the published runtime_. Readers do not
        // take reload_mutex_.
        std::lock_guard<std::mutex> reload_lock(reload_mutex_);
        apply_config(std::move(cfg));
    }

    ConfigReloadResult AgentImpl::reloadConfigFromYaml(std::string_view config_yaml) {
        ConfigReloadResult result;
        result.status = ConfigReloadResult::Status::kNoAgent;
        // Checked before taking any lock: a mutex inherited across fork() may
        // be held by a parent thread that does not exist in this process.
        if (!ownedByThisProcess()) {
            result.message = "the agent was started in another process and inherited across "
                             "fork(); call StartAgent() in this process";
            return result;
        }
        if (config_reload_in_progress) {
            result.status = ConfigReloadResult::Status::kError;
            result.message = "called from inside a config reload on the same thread "
                             "(e.g. from the log sink)";
            return result;
        }

        // reload_mutex_, then global_agent_mutex (the order is documented at
        // reload_mutex_). With the global lock held, Shutdown() cannot begin
        // unpublishing this agent and StartAgent() cannot install a successor
        // while the reload runs, so it never reconfigures the process-wide
        // logger behind a successor's back.
        std::lock_guard<std::mutex> reload_lock(reload_mutex_);
        std::lock_guard<std::recursive_mutex> global_lock(global_agent_mutex);
        ConfigReloadScope reload_scope;
        // Shutdown() unpublishes under the global lock but sets shutting_down_
        // only after releasing it, so for an instant an agent can be
        // unpublished while isExiting() still reads false. Only the published
        // agent is reloaded, so that instant never reconfigures the logger
        // for an agent that is already gone.
        if (global_agent().load().get() != this) {
            result.message = "the agent is no longer the running agent (shut down or replaced)";
            return result;
        }
        // Both states are terminal: such an agent never comes back online.
        if (isExiting()) {
            result.message = "the agent is shut down";
            return result;
        }
        if (initFailed()) {
            result.message = "the agent failed to initialize; call StartAgent() to replace it";
            return result;
        }

        // StartAgent()'s precedence: a config file replaces the YAML
        // wholesale, so the YAML would be ignored here and the file re-read
        // instead. Resolved now, not at Start(), the way make_config() would.
        if (const auto path = resolve_config_file_path(options_); !path.empty()) {
            result.status = ConfigReloadResult::Status::kConfigFileActive;
            result.message = "the agent reads its configuration from the config file " + path +
                             ", which outranks YAML";
            return result;
        }

        // Only the YAML changes: the env prefix and the rest of the options
        // are the running agent's own.
        AgentOptions options = options_;
        options.config_yaml = std::string(config_yaml);
        auto cfg = make_reload_config(options, getConfig(), result);
        if (!cfg) {
            return result;
        }
        const auto revision = cfg->revision;
        apply_config(std::move(cfg));
        result.status = ConfigReloadResult::Status::kApplied;
        LOG_INFO("agent config reloaded (revision {})", revision);
        return result;
    }

    void AgentImpl::init_grpc_workers() try {
        grpc_agent_->setAgentService(this);
        grpc_metadata_->setAgentService(this);
        grpc_span_->setAgentService(this);
        grpc_stat_->setAgentService(this);
        if (grpc_command_) {
            grpc_command_->setAgentService(this);
        }

        // Open the channels here (not at construction): this is where grpc_init
        // and gRPC's background threads come up, kept out of the cold
        // constructor so no gRPC state exists until this process starts the
        // agent.
        grpc_agent_->openChannel();
        grpc_metadata_->openChannel();
        grpc_span_->openChannel();
        grpc_stat_->openChannel();
        if (grpc_command_) {
            grpc_command_->openChannel();
        }

        // Boot-phase registration: block here until the collector accepts the
        // first AgentInfo, retrying indefinitely. The other workers are only
        // spawned after that first success. A shutdown during the wait aborts
        // the bring-up: request_stop_workers() signals stopAgentInfo's cv
        // before this thread is joined, which wakes the retry sleep.
        if (!grpc_agent_->registerAgentWithRetry()) {
            return;
        }

        // Registered: start the periodic AgentInfo re-sender and the rest of
        // the workers. Post-boot AgentInfo send failures are tolerated and
        // never touch enabled_.
        grpc_agent_->startAgentInfo();

        for (const auto& spec : worker_specs()) {
            if (spec.phase == WorkerPhase::kAfterRegistration &&
                (spec.enabled == nullptr || spec.enabled(*this))) {
                spawn_worker(spec.worker);
            }
        }

        // All workers are up: enable span recording. A shutdown racing this
        // init must not re-enable an agent being torn down.
        if (!shutting_down_) {
            enabled_ = true;
            // Close the check-then-store window: do_shutdown() may have run
            // entirely between the check above and the store (setting
            // shutting_down_ then enabled_ = false), which would leave a
            // torn-down agent permanently enabled. In the seq_cst total
            // order either this re-check observes shutting_down_ and rolls
            // back, or the store above preceded do_shutdown()'s
            // enabled_ = false — both end with the agent disabled.
            if (shutting_down_) {
                enabled_ = false;
            }
        }
    } catch (const std::exception &e) {
        LOG_ERROR("failed to init grpc workers: exception = {}", e.what());
        enabled_ = false;
        // Terminal, unlike a registration failure (which retries above):
        // nothing ever re-runs this function, so the agent can never come
        // online. Mark it so StartAgent() replaces this instance instead of
        // returning it as the running agent forever. Set after enabled_ so
        // an observer of init_failed_ never sees a still-enabled agent.
        init_failed_ = true;
        stop_after_init_failure();
        return;
    } catch (...) {
        LOG_ERROR("failed to init grpc workers: unknown exception");
        enabled_ = false;
        init_failed_ = true;
        stop_after_init_failure();
        return;
    }

    void AgentImpl::stop_after_init_failure() noexcept {
        // Whatever Start() and init_grpc_workers() brought up before the throw
        // — the config watcher, the channels opened so far, the AgentInfo
        // scheduler, the ping stream and any worker already spawned — has no
        // use left, and used to run until a Shutdown(), a replacing
        // StartAgent() or the last release tore the agent down: AgentInfo and
        // pings for an agent that never traces, and a watcher reconfiguring
        // the process-wide logger. Stopped here instead, on the init thread.
        // Signals only, the same ones the teardown sends: this thread is
        // kInit, which the teardown joins first, so it must neither join
        // itself nor join what the teardown joins before kInit (the watcher,
        // the AgentInfo scheduler). Those threads exit on the signal and stay
        // joinable until the teardown, which repeats every step harmlessly.
        // The URL-stat and agent-stat workers wait for isExiting() alone and
        // keep running until then; they never touch the network.
        request_stop_workers();
        // Closing a channel only drops the client's own reference (see the
        // stub access invariant, grpc.h): a worker still winding down keeps
        // the snapshot it holds, and the next one it asks for is null, which
        // every client treats as no channel. The teardown's own closes run
        // after it joins this thread, so they cannot overlap these.
        GrpcClient* const clients[] = {
            grpc_agent_.get(), grpc_metadata_.get(), grpc_span_.get(),
            grpc_stat_.get(), grpc_command_.get(),
        };
        for (auto* client : clients) {
            try { if (client != nullptr) client->closeChannel(); } catch (...) {}
        }
    }

    // The worker table. Adding a worker: add its enumerator to Worker, a row
    // here (same position), and its place in kTeardownOrder; the static_asserts
    // below fail the build otherwise. Bodies and stop signals are captureless
    // lambdas so the table stays constexpr; they run with `this` as the
    // argument. The stop entries only signal: they may take a worker's mutex
    // for a moment, but must never wait for the worker itself (see
    // request_stop_workers).
    constexpr std::array<AgentImpl::WorkerSpec, AgentImpl::kWorkerCount> AgentImpl::worker_specs() {
        return {{
            // kInit's stop signal is requestStopAgentInfo(): the init thread
            // waits on the AgentInfo cv inside registerAgentWithRetry(), and
            // the same signal also stops the AgentInfo scheduler thread that
            // GrpcAgent owns (not a table worker; joined by stopAgentInfo()).
            {kInit, "init", WorkerPhase::kBoot, nullptr,
             [](AgentImpl& a) { a.init_grpc_workers(); },
             [](AgentImpl& a) { a.grpc_agent_->requestStopAgentInfo(); }},
            {kPing, "ping", WorkerPhase::kAfterRegistration, nullptr,
             [](AgentImpl& a) { a.grpc_agent_->sendPingWorker(); },
             [](AgentImpl& a) { a.grpc_agent_->stopPingWorker(); }},
            {kMeta, "meta", WorkerPhase::kAfterRegistration, nullptr,
             [](AgentImpl& a) { a.grpc_metadata_->sendMetaWorker(); },
             [](AgentImpl& a) { a.grpc_metadata_->stopMetaWorker(); }},
            {kSpan, "span", WorkerPhase::kAfterRegistration, nullptr,
             [](AgentImpl& a) { a.grpc_span_->sendSpanWorker(); },
             [](AgentImpl& a) { a.grpc_span_->stopSpanWorker(); }},
            {kStat, "stat", WorkerPhase::kAfterRegistration, nullptr,
             [](AgentImpl& a) { a.grpc_stat_->sendStatsWorker(); },
             [](AgentImpl& a) { a.grpc_stat_->stopStatsWorker(); }},
            {kCommand, "command", WorkerPhase::kAfterRegistration,
             [](const AgentImpl& a) { return a.grpc_command_ != nullptr; },
             [](AgentImpl& a) { a.grpc_command_->commandWorker(); },
             [](AgentImpl& a) { a.grpc_command_->requestStopCommandWorker(); }},
            {kUrlStatAdd, "url-stat-add", WorkerPhase::kAfterRegistration, nullptr,
             [](AgentImpl& a) { a.url_stats_->addUrlStatsWorker(); },
             [](AgentImpl& a) { a.url_stats_->stopAddUrlStatsWorker(); }},
            {kUrlStatSend, "url-stat-send", WorkerPhase::kAfterRegistration, nullptr,
             [](AgentImpl& a) { a.url_stats_->sendUrlStatsWorker(); },
             [](AgentImpl& a) { a.url_stats_->stopSendUrlStatsWorker(); }},
            {kAgentStat, "agent-stat", WorkerPhase::kAfterRegistration, nullptr,
             [](AgentImpl& a) { a.agent_stats_->agentStatsWorker(); },
             [](AgentImpl& a) { a.agent_stats_->stopAgentStatsWorker(); }},
        }};
    }

    constexpr bool AgentImpl::worker_table_consistent() {
        // Every row sits at the index of its own enumerator, so
        // worker_specs()[w] describes w; kTeardownOrder is a permutation of
        // the enumerators (nothing missing, nothing twice); every row has a
        // name, a body and a stop signal.
        const auto specs = worker_specs();
        unsigned seen = 0;
        for (unsigned i = 0; i < specs.size(); ++i) {
            if (specs[i].worker != i || specs[i].name == nullptr ||
                specs[i].body == nullptr || specs[i].stop == nullptr) {
                return false;
            }
        }
        for (const Worker worker : kTeardownOrder) {
            if (worker >= kWorkerCount || (seen & (1u << worker)) != 0) {
                return false;
            }
            seen |= 1u << worker;
        }
        return seen == (1u << kWorkerCount) - 1u;
    }

    void AgentImpl::spawn_worker(Worker worker) {
        static_assert(std::size(worker_specs()) == kWorkerCount, "worker table and enum disagree");
        static_assert(std::size(kTeardownOrder) == kWorkerCount, "teardown order and enum disagree");
        static_assert(kWorkerCount <= 32, "running_workers_ is a 32-bit mask");
        static_assert(worker_table_consistent(), "worker table rows must match their Worker enumerator");
        constexpr auto specs = worker_specs();
        const auto body = specs[worker].body;
        worker_threads_[worker] = spawn_worker(worker, [this, body] { body(*this); });
    }

    void AgentImpl::request_stop_workers() noexcept {
        // Signals only: each entry sets a flag, notifies a condition variable
        // or issues a best-effort TryCancel, and none waits for its worker, so
        // all of them are signaled before teardown_workers() joins any and
        // they wind down in parallel instead of serially behind each other.
        // Several take a worker mutex to signal (the wait mutexes, the ping
        // and stats stream_mutex_), which is why this runs on the deadline
        // runner, as the first step of teardown_workers(): a host log sink
        // that breaks its contract (see pinpoint::LogSink) may call
        // Shutdown() from a line logged under one of those mutexes,
        // and signaling from that thread would deadlock it, while the runner
        // just waits for the sink to return.
        // Per-call try/catch so one failing signal cannot skip the rest.
        // The config watcher is not a table worker (owned by ConfigFileWatcher,
        // joined first in teardown_workers()); signal it first as well.
        try { if (config_watcher_) config_watcher_->requestStop(); } catch (...) {}
        constexpr auto specs = worker_specs();
        for (const Worker worker : kTeardownOrder) {
            const auto& spec = specs[worker];
            try {
                if (spec.enabled == nullptr || spec.enabled(*this)) {
                    spec.stop(*this);
                }
            } catch (...) {}
        }
    }

    void AgentImpl::teardown_workers() noexcept {
        request_stop_workers();
        // The watcher's reload callback dereferences this agent, so it is
        // joined before anything else; the caller (inline teardown or the
        // deadline runner's keep-alive) guarantees the agent outlives this
        // whole function.
        try { if (config_watcher_) config_watcher_->stop(); } catch (...) {}
        try {
            grpc_agent_->stopAgentInfo();
            wait_grpc_workers();

            grpc_agent_->closeChannel();
            grpc_metadata_->closeChannel();
            grpc_stat_->closeChannel();
            grpc_span_->closeChannel();
            if (grpc_command_) {
                grpc_command_->closeChannel();
            }

            LOG_INFO("close grpc workers done");
        } catch (const std::exception& e) {
            try { LOG_ERROR("agent teardown failed: exception = {}", e.what()); } catch (...) {}
        } catch (...) {
            try { LOG_ERROR("agent teardown failed: unknown exception"); } catch (...) {}
        }
    }

    void AgentImpl::abandon_grpc_workers() noexcept {
        // Abandon (never join or detach) every worker handle, including
        // handles inherited across fork(), on which even pthread_detach is
        // unsafe — see abandon_thread().
        for (auto& thread : worker_threads_) {
            abandon_thread(thread);
        }
    }

    void AgentImpl::wait_grpc_workers() {
        // kTeardownOrder puts kInit first: init_grpc_workers assigns the other
        // worker_threads_ entries, so joining it first keeps the joins below
        // from racing those assignments. The init thread may be blocked in
        // the boot-phase registration, but request_stop_workers() has already
        // signaled stopAgentInfo's cv, which interrupts that retry loop, and
        // an in-flight registerAgent() call has a request deadline.
        static_assert(kTeardownOrder[0] == kInit, "the init thread must be joined first");
        for (const Worker worker : kTeardownOrder) {
            auto& thread = worker_threads_[worker];
            if (thread.joinable()) {
                thread.join();
            }
        }
    }

    std::thread AgentImpl::spawn_worker(Worker worker, std::function<void()> body) {
        const unsigned bit = 1u << worker;
        running_workers_.fetch_or(bit, std::memory_order_relaxed);
        try {
            // Clearing the bit dereferences `this` after the body returns,
            // which is safe for the same reason the body itself is: every
            // worker is joined (or kept alive by the teardown reaper) before
            // the agent is destroyed.
            return std::thread{[this, bit, name = worker_specs()[worker].name, body = std::move(body)] {
                // Last line of defense: the bodies are supervised, but the
                // code before/after their supervisor (getConfig() snapshots,
                // shutdown drains) can still throw on allocation failure, and
                // an exception leaving a std::thread body terminates the host.
                try {
                    body();
                } catch (const std::exception& e) {
                    try { LOG_ERROR("{} worker exited by exception: {}", name, e.what()); } catch (...) {}
                } catch (...) {
                    try { LOG_ERROR("{} worker exited by unknown exception", name); } catch (...) {}
                }
                running_workers_.fetch_and(~bit, std::memory_order_relaxed);
            }};
        } catch (...) {
            running_workers_.fetch_and(~bit, std::memory_order_relaxed);
            throw;
        }
    }

    std::string AgentImpl::running_worker_names() const {
        constexpr auto specs = worker_specs();
        const unsigned running = running_workers_.load(std::memory_order_relaxed);
        std::string names;
        for (unsigned i = 0; i < kWorkerCount; ++i) {
            if (running & (1u << i)) {
                names += names.empty() ? "" : ", ";
                names += specs[i].name;
            }
        }
        // The threads teardown_workers() waits on that are not table workers
        // (owned by GrpcAgent / ConfigFileWatcher, see worker_specs()), and
        // the channel closes it runs after the joins. Each is an atomic flag
        // read: this runs while the teardown runner may be join()ing, so
        // nothing here may lock a mutex or ask std::thread::joinable().
        const auto add = [&names](const char* what) {
            names += names.empty() ? "" : ", ";
            names += what;
        };
        if (grpc_agent_->agentInfoRunning()) {
            add("agent-info scheduler");
        }
        if (config_watcher_ && config_watcher_->running()) {
            add("config watcher");
        }
        const GrpcClient* clients[] = {
            grpc_agent_.get(), grpc_metadata_.get(), grpc_span_.get(),
            grpc_stat_.get(), grpc_command_.get(),
        };
        for (const auto* client : clients) {
            if (client != nullptr && client->closingChannel()) {
                names += names.empty() ? "" : ", ";
                names += client->clientName() + " channel close";
            }
        }
        // Empty means every tracked thread already returned: the remaining
        // wait is a join() completing or the teardown runner's own exit.
        return names.empty()
            ? "none (checked: worker threads, agent-info scheduler, config watcher, channel closes)"
            : names;
    }

    bool AgentImpl::teardown_workers_with_deadline(bool may_defer_destroy) noexcept {
        // The workers dereference `this` (isExiting/getConfig/getAgentStats),
        // so they must be joined, never detached, before the members they use
        // are destroyed — abandoning a straggler would be a use-after-free.
        // But TryCancel() is best-effort and callback completion has no hard
        // wall-clock bound, so the joins are unbounded. To still bound
        // shutdown, the whole blocking teardown runs on a helper thread: beat
        // the deadline and the helper is joined as before; otherwise it is
        // detached and the object's lifetime secured for it — via a keep-alive
        // self-reference (Shutdown()) or a deferred destroy (SharedDeleter).
        struct TeardownState {
            std::mutex m;
            std::condition_variable cv;
            bool finished{false};
            bool abandoned{false};
            // At most one of the two is set when the deadline expires.
            // keep_alive holds this agent (and every member the draining
            // workers use) alive until the detached runner finishes; releasing
            // it may run the SharedDeleter on the runner thread, benign there
            // since every worker is joined by then. delete_when_done instead
            // hands the runner ownership of an object whose final reference is
            // already gone: it deletes after the joins — a leak only if the
            // stragglers never finish.
            std::shared_ptr<AgentImpl> keep_alive;
            bool delete_when_done{false};
            uint64_t logger_revision{Logger::getInstance().revision()};
            std::chrono::steady_clock::time_point started{std::chrono::steady_clock::now()};
        };

        std::shared_ptr<TeardownState> state;
        std::thread runner;
        try {
            state = std::make_shared<TeardownState>();
            // Same mask as every other agent thread (see Start()): the runner
            // may outlive the deadline on the detached path.
            ScopedSignalBlock signal_block;
            runner = std::thread([this, state, logger_generation = logger_generation_] {
                teardown_workers();
                bool abandoned;
                bool delete_when_done;
                {
                    std::lock_guard<std::mutex> l(state->m);
                    state->finished = true;
                    abandoned = state->abandoned;
                    delete_when_done = state->delete_when_done;
                }
                state->cv.notify_all();
                if (abandoned) {
                    // Shutdown clears the old host sink, but a configured file
                    // can reopen for these final worker diagnostics. Close it
                    // only if no newer agent reconfigured the global logger.
                    try {
                        LOG_INFO("agent shutdown: background teardown finished {}ms after shutdown began",
                                 std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - state->started).count());
                    } catch (...) {}
                    try { Logger::getInstance().shutdown(state->logger_revision, logger_generation); } catch (...) {}
                }
                if (delete_when_done) {
                    // Deferred destroy: the SharedDeleter skipped destruction
                    // when the deadline expired and handed the object here.
                    // Every worker is joined now, so the destructor is
                    // benign (its own do_shutdown call no-ops).
                    delete this;
                }
            });
        } catch (...) {
            // Allocation or thread creation (EAGAIN) failed: no runner can
            // bound teardown, so send the stop signals and join inline.
            try { LOG_WARN("agent shutdown: teardown thread unavailable, tearing down inline"); } catch (...) {}
            teardown_workers();
            return false;
        }

        // From here every path must leave `runner` joined or detached —
        // destroying a joinable std::thread would std::terminate the host.
        bool finished = false;
        try {
            std::unique_lock<std::mutex> l(state->m);
            finished = state->cv.wait_for(l, agent_shutdown_deadline(),
                                          [&state] { return state->finished; });
        } catch (...) {
            finished = false;
        }
        if (finished) {
            runner.join();
            return false;
        }

        // Deadline expired. Detaching requires securing the object for the
        // runner: a keep-alive self-reference while shared-owned (Shutdown()),
        // or handing over ownership when the SharedDeleter is the caller. An
        // object that is neither dies with its scope regardless, so the
        // unbounded join stays its only lifetime-safe option.
        // Inside the atexit hook the detached path is never taken (see
        // atexit_shutdown_hook_running_): static destruction is already under
        // way on this thread, so the runner must not outlive the hook.
        if (atexit_shutdown_hook_running_.load(std::memory_order_acquire)) {
            try {
                LOG_WARN("agent shutdown exceeded the {}ms deadline inside the atexit hook; "
                         "waiting for workers to finish so no teardown runs during "
                         "static destruction; still running: {}",
                         agent_shutdown_deadline().count(), running_worker_names());
            } catch (...) {}
            runner.join();
            return false;
        }

        std::shared_ptr<AgentImpl> keep_alive = weak_from_this().lock();
        if (keep_alive == nullptr && !may_defer_destroy) {
            try {
                LOG_WARN("agent shutdown exceeded the {}ms deadline; not shared-owned, "
                         "waiting for workers to finish; still running: {}",
                         agent_shutdown_deadline().count(), running_worker_names());
            } catch (...) {}
            runner.join();
            return false;
        }

        // Capture diagnostics before publishing delete_when_done: the runner
        // may delete this object as soon as state->m is released below.
        std::string worker_names;
        try { worker_names = running_worker_names(); } catch (...) {}

        bool abandoned = false;
        const bool defer_destroy = keep_alive == nullptr;
        try {
            std::lock_guard<std::mutex> l(state->m);
            // The runner may have finished between the timed wait and this
            // lock; hand the object over only while it is still running.
            if (!state->finished) {
                if (defer_destroy) {
                    state->delete_when_done = true;
                } else {
                    state->keep_alive = std::move(keep_alive);
                }
                state->abandoned = true;
                abandoned = true;
            }
        } catch (...) {}
        if (!abandoned) {
            runner.join();
            return false;
        }
        runner.detach();
        try {
            LOG_WARN("agent shutdown exceeded the {}ms deadline; workers keep draining "
                     "in the background and the agent is {} when they finish; "
                     "still running: {}",
                     agent_shutdown_deadline().count(),
                     defer_destroy ? "destroyed" : "released", worker_names);
        } catch (...) {}
        return defer_destroy;
    }

    AgentImpl::~AgentImpl() noexcept {
        // No deferral from a running destructor — the object dies when it
        // returns. For createShared() agents this call is a no-op: the
        // SharedDeleter already ran do_shutdown(true) before delete.
        do_shutdown(false);

        // Belt-and-braces: if do_shutdown() bailed out early for any reason,
        // a joinable std::thread member would call std::terminate() when its
        // destructor runs. Abandon any stragglers so member destruction stays
        // benign. Abandon (not join) is used because by this point the
        // process is likely on its way down and we don't want to block.
        abandon_grpc_workers();

        // A forked child cannot destroy inherited gRPC clients or stats: their
        // destructors may wait for threads that exist only in the parent.
        if (owner_pid_ != 0 && owner_pid_ != current_pid()) {
            (void)grpc_agent_.release();
            (void)grpc_metadata_.release();
            (void)grpc_span_.release();
            (void)grpc_stat_.release();
            (void)grpc_command_.release();
            (void)new (std::nothrow) std::shared_ptr<UrlStats>(url_stats_);
            (void)new (std::nothrow) std::shared_ptr<AgentStats>(agent_stats_);
        }
    }

    bool AgentImpl::tracing_active() const noexcept {
        // Fast reject first: a disabled agent pays nothing extra here.
        if (!enabled_) {
            return false;
        }
        // One pid read per span creation, only on the enabled path — served
        // from current_pid()'s fork-hooked cache, so a relaxed atomic load
        // rather than the syscall getpid() is on Linux (see utility.h). An agent
        // inherited across fork() carries the parent's enabled_ == true,
        // but its worker threads do not exist here: recording would enqueue
        // spans into queues nothing drains, silently, since even the drop
        // reporter runs on the missing worker. Race-free: owner_pid_ is
        // written before the init thread that publishes enabled_ = true is
        // spawned.
        if (owner_pid_ != 0 && owner_pid_ != current_pid()) {
            warn_fork_inheritance();
            return false;
        }
        return true;
    }

    SpanPtr AgentImpl::NewSpan(std::string_view operation, std::string_view rpc_point) {
        NoopTraceContextReader reader;
        return NewSpan(operation, rpc_point, reader);
    }

    SpanPtr AgentImpl::NewSpan(std::string_view operation, std::string_view rpc_point,
                               TraceContextReader& reader) {
        return NewSpan(operation, rpc_point, "", reader);
    }

    namespace {
        // TraceContextReader over a caller-built map of canonical Pinpoint
        // propagation headers, so the map-based NewSpan overload reuses the
        // reader-based extraction funnel unchanged.
        class MapTraceContextReader final : public TraceContextReader {
        public:
            explicit MapTraceContextReader(const std::map<std::string, std::string>& headers)
                : headers_(headers) {}

            std::optional<std::string_view> Get(std::string_view key) const override {
                // Two-tier lookup. Most binding layers key the map by the
                // canonical Pinpoint-* names, so the exact O(log n) find hits
                // first; the key string stays within SSO. HTTP field names are
                // case-insensitive and HTTP/2/3 deliver them lowercase, so a
                // miss falls back to a case-insensitive scan, honoring the
                // TraceContextReader contract for HTTP-backed readers. The map
                // holds at most a handful of Pinpoint headers and NewSpan runs
                // once per request, so the scan is cheap on the miss path.
                const auto it = headers_.find(std::string(key));
                if (it != headers_.end()) {
                    return std::string_view(it->second);
                }
                for (const auto& [name, value] : headers_) {
                    if (absl::EqualsIgnoreCase(name, key)) {
                        return std::string_view(value);
                    }
                }
                return std::nullopt;
            }

        private:
            const std::map<std::string, std::string>& headers_;
        };
    }

    SpanPtr AgentImpl::NewSpan(std::string_view operation, std::string_view rpc_point,
                               std::string_view method,
                               const std::map<std::string, std::string>& pinpoint_headers) {
        MapTraceContextReader reader(pinpoint_headers);
        // A non-empty map with neither a trace id nor a sampling flag under
        // any spelling means the caller handed over headers the agent cannot
        // recognize (a bug in the binding layer, or non-Pinpoint headers
        // dumped wholesale). The span below silently starts a fresh
        // transaction, so leave a trail here. An unsampled upstream legitimately
        // sends only Pinpoint-Sampled: s0 (no trace id), so that case is not a
        // misconfiguration and must stay quiet.
        if (!pinpoint_headers.empty() && !reader.Get(HEADER_TRACE_ID) && !reader.Get(HEADER_SAMPLED)) {
            LOG_WARN_THROTTLED("Pinpoint headers present but unrecognized: {} header(s) given, no {} under any case",
                               pinpoint_headers.size(), HEADER_TRACE_ID);
        }
        return NewSpan(operation, rpc_point, method, reader);
    }

    SpanPtr AgentImpl::NewSpan(std::string_view operation, std::string_view rpc_point,
                               std::string_view method, TraceContextReader& reader) try {
        // Every NewSpan overload funnels through here, so this is the single
        // authoritative admission check: enabled AND owned by this process.
        // An agent inherited across fork() therefore hands out noop spans
        // (with a one-time error log) instead of recording into dead queues.
        if (!tracing_active()) {
            return noopSpan();
        }
        // One owning snapshot covers the filters and the sampler for this
        // request and then moves into the span. AtomicSharedPtr localizes the
        // cached snapshot's control block per reader thread, so this owning
        // copy keeps re-entrant reader.Get() calls safe without making request
        // threads contend on the shared runtime control block.
        auto runtime = runtime_.load();
        const auto& url_filter = runtime->http_url_filter;
        if (url_filter && url_filter->isFiltered(rpc_point)) {
            return noopSpan();
        }
        const auto& method_filter = runtime->http_method_filter;
        if (!method.empty() && method_filter && method_filter->isFiltered(method)) {
            return noopSpan();
        }

        if (const auto parent_sampling = reader.Get(HEADER_SAMPLED); parent_sampling == "s0") {
            agent_stats_->incrUnsampleCont();
            return std::make_shared<UnsampledSpan>(this, std::move(runtime));
        }

        const auto& sampler = runtime->sampler;
        if (!sampler) {
            return noopSpan();
        }

        // One decision for the whole request: which sampler is asked, whether
        // the inbound trace id is adopted, and whether extractContext() reads
        // the upstream headers all come off this single result. Re-deriving
        // "is this continued?" at any of those three points is how the sampler
        // and the extract drift apart.
        auto inbound = readInboundTrace(reader, cluster_namespace_);
        const bool my_sampling = inbound.continued ? sampler->isContinueSampled()
                                                   : sampler->isNewSampled();

        if (my_sampling) {
            // Adopt the parsed inbound id (continued trace) or mint a fresh
            // one. An empty id here means generateTraceId() failed (bad_alloc)
            // — drop to a noop span rather than record a trace with no agent
            // id. A failed *parse* never reaches this point: it is not a
            // continued trace, so the request starts a new one.
            if (!inbound.continued) {
                inbound.trace_id = generateTraceId();
            }
            if (inbound.trace_id.empty()) {
                return noopSpan();
            }
            // Pass this runtime snapshot so the span skips further atomic
            // loads (config limits, status-error checks, URL-stat gating) and
            // lives on the same config generation its admission was decided
            // under, and hand the resolved trace id to the impl-level extract.
            auto span = std::make_shared<SpanImpl>(this, operation, rpc_point, std::move(runtime));
            span->extractContext(reader, std::move(inbound));
            return span;
        }
        return std::make_shared<UnsampledSpan>(this, std::move(runtime));
    } CATCH_AND_LOG_RETURN("new span", noopSpan())

    bool AgentImpl::Enable() {
        return tracing_active();
    }

    void AgentImpl::Shutdown() noexcept {
        // Keep *this alive across do_shutdown() and the wait below: if the
        // global handle holds the last reference, resetting it would destroy
        // the agent mid-call when Shutdown() was reached through a raw pointer
        // or reference.
        std::shared_ptr<AgentImpl> self;
        // Once a teardown is under way there is nothing to unpublish, so skip
        // the global lock, which StartAgent() holds while it tears down an
        // init-failed agent it replaces. Acquire pairs with do_shutdown()'s
        // exchange, so this still sees the first caller's unpublish without
        // that lock.
        if (!shutting_down_.load(std::memory_order_acquire)) {
            try {
                std::lock_guard<std::recursive_mutex> lock(global_agent_mutex);
                self = global_agent().load();
                if (self.get() == this) {
                    global_agent().store(nullptr);
                } else {
                    self.reset();
                }
            } catch (...) {}
            // No deferred destroy from here: `self` (or the caller's own
            // reference) keeps the object shared-owned, so a teardown that
            // outlives the deadline is parked on a keep-alive instead. A
            // no-op when a concurrent caller won the exchange.
            do_shutdown(false);
        }
        // Whoever ran the teardown, return only once it has released the host
        // sink: a host frees the sink's state as soon as Shutdown() returns,
        // and a second caller returning at once — say, while StartAgent()
        // tears down the agent it replaces — left the teardown's last lines
        // calling into freed state.
        wait_for_teardown();
    }

    void AgentImpl::mark_teardown_done() noexcept {
        try {
            {
                std::lock_guard<std::mutex> lock(teardown_done_mutex_);
                teardown_done_ = true;
            }
            teardown_done_cv_.notify_all();
        } catch (...) {}
    }

    void AgentImpl::wait_for_teardown() noexcept {
        // A sink must not call Shutdown() (see pinpoint::LogSink), but one
        // that does must not hang: the teardown's Logger::shutdown() drains
        // sink calls, this one among them. A forked child cannot wait either:
        // its inherited state may name a teardown that runs, if at all, in
        // the parent.
        if (Logger::inSinkCall() || !ownedByThisProcess()) {
            return;
        }
        try {
            std::unique_lock<std::mutex> lock(teardown_done_mutex_);
            teardown_done_cv_.wait(lock, [this] { return teardown_done_; });
        } catch (...) {}
    }

    void AgentImpl::SharedDeleter::operator()(AgentImpl* agent) const noexcept {
        if (agent == nullptr) {
            return;
        }
        // Final release. When the host never called Shutdown(), the terminal
        // teardown runs here, bounded by the shutdown deadline; on timeout
        // the teardown runner assumes ownership (deferred destroy) and this
        // deleter must not touch the object again.
        if (agent->do_shutdown(true)) {
            return;
        }
        delete agent;
    }

    bool AgentImpl::do_shutdown(bool may_defer_destroy) noexcept {
        if (shutting_down_.exchange(true)) {
            return false;
        }

        // Wait for an in-flight Start() to finish publishing owner_pid_ and
        // init_thread_ before reading them below; Start() calls arriving
        // after this point observe shutting_down_ under the same lock and
        // refuse. try/catch keeps the noexcept contract if locking ever fails;
        // the teardown then proceeds unserialized.
        std::unique_lock<std::mutex> lifecycle_lock(lifecycle_mutex_, std::defer_lock);
        try { lifecycle_lock.lock(); } catch (...) {}

        enabled_ = false;

        // PID-guarded teardown. When an agent that was started in a parent is
        // torn down in a forked child (owner_pid_ != getpid()), its worker and
        // watcher threads and its gRPC runtime do not exist in this process.
        // Joining those dead handles would abort; touching the inherited gRPC
        // stack is unsafe. Abandon the handles and skip the normal teardown.
        if (owner_pid_ != 0 && owner_pid_ != current_pid()) {
            try { LOG_INFO("agent shutdown in forked child: abandoning inherited workers"); } catch (...) {}
            abandon_grpc_workers();
            // The watcher thread does not exist in this process either; its
            // stop() abandons the inherited dead handle via its own pid guard.
            try { if (config_watcher_) config_watcher_->stop(); } catch (...) {}
            // The inherited gRPC clients are intentionally leaked, but not
            // here: nulling the unique_ptrs while a racing thread that read
            // enabled_ == true just before the store above is about to
            // dereference grpc_span_ / grpc_metadata_ would crash the host on
            // a null operator->. Deferred to ~AgentImpl instead, so the
            // pointers stay valid for this object's whole lifetime.
            mark_teardown_done();
            return false;
        }

        // Serialization is achieved: the lock above waited out any in-flight
        // Start() and published its writes, and later calls refuse on
        // shutting_down_. Release it before the teardown — on the
        // deferred-destroy path the runner may delete this object as soon as
        // ownership is handed over, and unlocking a destroyed mutex is UB.
        if (lifecycle_lock.owns_lock()) {
            lifecycle_lock.unlock();
        }

        try { LOG_INFO("agent shutdown"); } catch (...) {}
        const auto logger_generation = logger_generation_;
        // Through the runner even for an agent that never started, which has
        // no worker to join: its stop signals take the same worker mutexes,
        // and the caller may be holding one (a log sink that breaks its
        // contract and calls Shutdown(), see request_stop_workers()). Only a runner that cannot be spawned makes
        // the teardown inline.
        const bool destroy_deferred = teardown_workers_with_deadline(may_defer_destroy);
        // The runner may already have deleted this object. Only locals and
        // the process-wide logger may be accessed from here.
        // Always release the host sink before returning to its owner. Logger
        // shutdown bans stdout, but still allows a configured file to reopen
        // for stragglers; the runner closes it again when they finish.
        try { Logger::getInstance().shutdown(0, logger_generation); } catch (...) {}
        // The sink is released: let the other Shutdown() callers return.
        // Not on the deferred path, where the object may be gone already —
        // and nobody can be waiting: only the SharedDeleter defers, and it
        // runs once the last reference is gone.
        if (!destroy_deferred) {
            mark_teardown_done();
        }
        return destroy_deferred;
    }

    namespace {
        // Strict: an optional leading '+'/'-', then ASCII digits only, no
        // whitespace, range-checked. stoll_ (absl::SimpleAtoi) is not used here
        // because it tolerates surrounding whitespace.
        std::optional<int64_t> parseLongStrict(std::string_view s) noexcept {
            const char* first = s.data();
            const char* const last = first + s.size();
            if (first != last && (*first == '+' || *first == '-')) ++first;
            if (first == last) return std::nullopt;
            for (const char* p = first; p != last; ++p) {
                if (*p < '0' || *p > '9') return std::nullopt;
            }
            int64_t v = 0;
            const char* const begin = (s.front() == '+') ? first : s.data(); // from_chars rejects '+'
            if (std::from_chars(begin, last, v).ec != std::errc{}) return std::nullopt;
            return v;
        }
    }

    // Transaction ids are agentId^startTime^sequence. The agent id is checked
    // for charset only (the 24-char limit applies to self registration, not to
    // inbound ids), and anything after the third field is ignored. A V2 id
    // (<base64url 22 chars>^2^0) has the same shape and is kept as received, as
    // is one with a version this agent does not know: rejecting it would break
    // the trace here once a later version exists. Warnings are
    // throttled per reason: a malformed header is peer-controlled input that can
    // recur once per request.
    TraceId TraceId::parseTraceId(std::string_view txid) noexcept try {
        constexpr size_t kMaxInt64StringLength = 20; // max digits of int64_t

        const std::string_view sv = txid;

        // Validate the structure before building anything: any malformation
        // yields an empty TraceId, which readInboundTrace() treats as "no
        // continued trace" so the request starts a new one.
        // AgentId (first field before '^')
        const auto pos1 = sv.find('^');
        if (pos1 == std::string_view::npos) {
            LOG_WARN_THROTTLED("parsing Txid: invalid txid format = {:?}", log_excerpt(sv));
            return {};
        }
        if (pos1 == 0) {
            LOG_WARN_THROTTLED("parsing Txid: empty AgentId = {:?}", log_excerpt(sv));
            return {};
        }
        if (!isIdChars(sv.substr(0, pos1))) {
            LOG_WARN_THROTTLED("parsing Txid: AgentId contains characters outside [a-zA-Z0-9._-] (length={})", pos1);
            return {};
        }
        // StartTime (second field)
        const auto pos2 = sv.find('^', pos1 + 1);
        if (pos2 == std::string_view::npos) {
            LOG_WARN_THROTTLED("parsing Txid: invalid txid format = {:?}", log_excerpt(sv));
            return {};
        }
        const auto start_time_len = pos2 - pos1 - 1;
        if (start_time_len > kMaxInt64StringLength) {
            LOG_WARN_THROTTLED("parsing Txid: StartTime too long (length={}, max={})", start_time_len, kMaxInt64StringLength);
            return {};
        }
        // Sequence (third field), cut at the next '^': anything after it is
        // ignored rather than rejected.
        const auto pos3 = sv.find('^', pos2 + 1);
        const auto sequence_str = sv.substr(pos2 + 1, pos3 == std::string_view::npos ? std::string_view::npos : pos3 - pos2 - 1);
        if (sequence_str.length() > kMaxInt64StringLength) {
            LOG_WARN_THROTTLED("parsing Txid: Sequence too long (length={}, max={})", sequence_str.length(), kMaxInt64StringLength);
            return {};
        }

        // Non-numeric fields are rejected structurally like the malformations
        // above: absorbing them as 0 via value_or would record a live trace on
        // which every distinct malformed header collides at (agentId, 0, 0).
        const auto start_time = parseLongStrict(sv.substr(pos1 + 1, start_time_len));
        const auto sequence = parseLongStrict(sequence_str);
        if (!start_time || !sequence) {
            LOG_WARN_THROTTLED("parsing Txid: invalid txid format = {:?}", log_excerpt(sv));
            return {};
        }

        return TraceId{sv.substr(0, pos1), *start_time, *sequence};
    } catch (...) {
        // This function allocates (AgentId copy, log formatting); without this
        // handler an OOM would hit the noexcept boundary and terminate the host.
        // Degrade to an empty trace id (caller drops to a noop span) instead. No
        // logging here: formatting allocates too, and a throw escaping a catch
        // block would still terminate.
        return {};
    }

    TraceId AgentImpl::generateTraceId() {
        if (trace_id_version_ == TraceId::kVersion2) {
            return TraceId{base64_encode_uuid(generate_trace_id_v2()), TraceId::kVersion2, 0};
        }
        // Allocation-free: agent_id_ is already a shared string that is
        // immutable once spans can be created (see its declaration), so every
        // TraceId minted here — and every downstream copy (async child span,
        // queued ExceptionMeta) — only bumps its refcount.
        return TraceId{agent_id_, start_time_,
                       static_cast<int64_t>(trace_id_sequence_.fetch_add(1))};
    }

    void AgentImpl::recordSpan(std::unique_ptr<SpanChunk> span) const {
        if (tracing_active()) {
            grpc_span_->enqueueSpan(std::move(span));
        }
    }

    // Default for implementations without the snapshot-taking override
    // (mocks/test doubles): fall back to the config-loading overload. Defined
    // out-of-line because an inline body in agent_service.h would need
    // UrlStatEntry complete there.
    void AgentService::recordUrlStat(UrlStatEntry stat, const Config& /*config*/) const {
        recordUrlStat(std::move(stat));
    }

    void AgentImpl::recordUrlStat(UrlStatEntry stat) const {
        if (tracing_active()) {
            url_stats_->enqueueUrlStats(std::move(stat));
        }
    }

    void AgentImpl::recordUrlStat(UrlStatEntry stat, const Config& config) const {
        if (tracing_active()) {
            url_stats_->enqueueUrlStats(std::move(stat), config);
        }
    }

    void AgentImpl::recordStats(const StatsType stats) const {
        if (tracing_active()) {
            grpc_stat_->enqueueStats(stats);
        }
    }

    namespace {
        // Per-thread front cache in front of the sharded ApiIdCache. That
        // cache's hit path is a shared_lock on the shard the key hashes to —
        // two RMWs on the shard's lock word — and a hot operation name
        // always hashes to the same shard, so with N request threads all
        // serving the same endpoint that one cache line bounces between
        // their cores once per span and once per named span event. A hit
        // here does no shared write at all: the entry is validated by owner
        // (agent instance), the shared cache's invalidation count (bumped on
        // every eviction or remove, so an id that left the shared cache is
        // never served from here — the collector must see the fresh id's
        // metadata), hash, type and the key bytes. Direct-mapped: an application
        // cycling through more distinct names than slots on one thread falls
        // back to the shared cache and pays one extra hash per lookup.
        struct ApiFrontCacheEntry {
            uint64_t owner{0};
            uint64_t generation{0};
            size_t hash{0};
            int32_t api_type{0};
            int32_t id{0};
            std::string api_str;
        };
        constexpr size_t kApiFrontCacheSlots = 32;
        using ApiFrontCache = std::array<ApiFrontCacheEntry, kApiFrontCacheSlots>;

        ApiFrontCache& api_front_cache() {
            return thread_local_lazy<ApiFrontCache>([] { return new ApiFrontCache(); });
        }
    }

    int32_t AgentImpl::cacheApi(std::string_view api_str, int32_t api_type) const try {
        if (!tracing_active()) {
            return 0;
        }

        // Cached, keyed and sent abbreviated past the cap: two long names
        // that share the kept prefix and their length then share one id,
        // which is harmless — the collector would show both as that same
        // abbreviated text anyway.
        std::string abbreviated;
        if (api_str.size() > kMaxApiNameLength) {
            abbreviated = abbreviateString(api_str, kMaxApiNameLength);
            api_str = abbreviated;
        }

        const auto hash = ApiCacheKeyHash{}(ApiCacheKey{api_str, api_type});
        const auto generation = api_cache_->invalidations();
        auto& entry = api_front_cache()[hash % kApiFrontCacheSlots];
        if (entry.owner == api_cache_owner_ && entry.generation == generation &&
            entry.hash == hash && entry.api_type == api_type && entry.api_str == api_str) {
            return entry.id;
        }

        const auto [id, found] = api_cache_->get(ApiCacheKey{api_str, api_type});
        if (!found) {
            auto meta = std::make_unique<MetaData>(ApiMeta(id, api_type, api_str));
            grpc_metadata_->enqueueMeta(std::move(meta));
        }
        if (id > 0) {
            // The only throwing step goes first: if the string assignment
            // fails, the entry keeps its previous consistent contents instead
            // of a new id paired with the old key.
            entry.api_str.assign(api_str.data(), api_str.size());
            entry.owner = api_cache_owner_;
            entry.generation = generation;
            entry.hash = hash;
            entry.api_type = api_type;
            entry.id = id;
        }
        return id;
    } CATCH_AND_LOG_RETURN("failed to cache api meta:", 0)

    // The removeCache* functions carry the same exception boundary as their
    // cache* siblings: they build allocating keys, and their caller is the
    // meta worker loop — an escaping exception would trip its supervisor
    // restart for what is only a best-effort cache eviction.
    void AgentImpl::removeCacheApi(const ApiMeta& api_meta) const try {
        if (enabled_) {
            api_cache_->remove(ApiCacheKey{api_meta.api_str_, api_meta.type_},
                               api_meta.id_);
        }
    } CATCH_AND_LOG("failed to remove cached api meta:")

    int32_t AgentImpl::cacheError(std::string_view error_name) const try {
        if (!tracing_active()) {
            return 0;
        }

        // Keyed by the transmitted copy, abbreviated like StringMeta::str_val_
        // (see its error_key_), so an entry keeps at most
        // kMaxErrorStringLength bytes of the name.
        std::string abbreviated;
        std::string_view key = error_name;
        if (error_name.size() > kMaxErrorStringLength) {
            abbreviated = abbreviateString(error_name, kMaxErrorStringLength);
            key = abbreviated;
        }
        const auto [id, found] = error_cache_->get(key);
        if (found) {
            return id;
        }

        auto meta = std::make_unique<MetaData>(StringMeta(id, error_name, STRING_META_ERROR));
        grpc_metadata_->enqueueMeta(std::move(meta));

        return id;
    } CATCH_AND_LOG_RETURN("failed to cache error meta:", 0)

    void AgentImpl::removeCacheError(const StringMeta& error_meta) const try {
        if (enabled_) {
            error_cache_->remove(error_meta.error_key_, error_meta.id_);
        }
    } CATCH_AND_LOG("failed to remove cached error meta:")

    int32_t AgentImpl::cacheSql(std::string_view sql_query) const try {
        if (!tracing_active()) {
            return 0;
        }

        // Keyed by the hash of the whole normalized statement, not by the
        // text (see SqlIdCache): the text would be retained for the life of
        // the entry, bounded only by kMaxNormalizedSqlLength. Hashing is O(n)
        // like the string hash it replaces, so a hit costs the same.
        const auto [id, found] = sql_cache_->get(generate_sql_uid(sql_query));
        if (found) {
            return id;
        }

        // The StringMeta re-derives the same key from the text; a miss is
        // rare enough that the second hash is noise next to the send.
        auto meta = std::make_unique<MetaData>(StringMeta(id, sql_query, STRING_META_SQL));
        grpc_metadata_->enqueueMeta(std::move(meta));

        return id;
    } CATCH_AND_LOG_RETURN("failed to cache sql meta:", 0)

    std::optional<PreparedSqlResult> AgentImpl::prepareSql(
            std::string_view raw_sql, SqlMetaMode mode) const try {
        if (!tracing_active()) {
            return std::nullopt;
        }
        if (mode != SqlMetaMode::Id && mode != SqlMetaMode::Uid) {
            return std::nullopt;
        }

        const SqlNormalizer& normalizer = *sql_normalizer_;
        // The raw cache holds the normalization result only. Resolving the
        // id/uid below instead of caching it here is what keeps one failed
        // metadata send from invalidating unrelated entries (see PreparedSql);
        // the cost is one shared-lock lookup in the id/uid cache per use.
        auto prepare = [&]() -> PreparedSqlRef {
            auto normalized = normalizer.normalize(raw_sql);
            return std::make_shared<const PreparedSql>(PreparedSql{
                std::move(normalized.parameters),
                std::move(normalized.normalized_sql)});
        };

        // The cache is shared by both modes (see raw_sql_cache_): the
        // normalization does not depend on the mode, only the identity
        // resolution below does, so switching Sql.EnableSqlStats at runtime
        // keeps every entry valid.
        //
        // One relaxed load instead of a runtime snapshot lookup plus owning
        // Config copy: this runs once per SQL statement and only needs this flag.
        auto sql = raw_sql_cache_enabled_.load(std::memory_order_relaxed)
                       ? raw_sql_cache_->get(raw_sql, prepare).value
                       : prepare();

        // The normalized cache key can exceed the raw input; reject it whole.
        if (sql->normalized_sql.size() > kMaxNormalizedSqlLength) {
            LOG_WARN_THROTTLED("dropping sql whose normalized form is {} bytes: over the {} byte limit",
                               sql->normalized_sql.size(), kMaxNormalizedSqlLength);
            return std::nullopt;
        }

        if (mode == SqlMetaMode::Id) {
            const auto id = cacheSql(sql->normalized_sql);
            if (id <= 0) {
                // cacheSql() already logged the underlying failure. Drop the
                // annotation rather than record an id the collector has no
                // metadata for; the cached normalization stays valid and the
                // next use retries the registration.
                return std::nullopt;
            }
            return PreparedSqlResult{std::move(sql), SqlIdentity{id}};
        }

        const auto uid = cacheSqlUid(sql->normalized_sql);
        if (!uid) {
            return std::nullopt;
        }
        return PreparedSqlResult{std::move(sql), SqlIdentity{*uid}};
    } CATCH_AND_LOG_RETURN("failed to prepare raw sql:", std::nullopt)

    void AgentImpl::removeCacheSql(const StringMeta& sql_meta) const try {
        if (enabled_) {
            // The raw cache needs no invalidation: it holds no ids, so the
            // next use of any raw variant re-resolves through this cache and
            // picks up the fresh id on its own.
            sql_cache_->remove(sql_meta.sql_key_, sql_meta.id_);
        }
    } CATCH_AND_LOG("failed to remove cached sql meta:")

    std::optional<SqlUid> AgentImpl::cacheSqlUid(std::string_view sql) const try {
        if (!tracing_active()) {
            return std::nullopt;
        }

        const auto [uid, found] = sql_uid_cache_->get(sql);
        if (found) {
            return uid;
        }

        // Cold path (first time this SQL is seen): enqueue the UID for the
        // collector. A statement the cache bypassed has no entry to evict on
        // send failure, so the meta carries no cache key for it — otherwise
        // every use of a huge statement would park up to 1 MiB in the queue.
        auto meta = std::make_unique<MetaData>(
            SqlUidMeta(uid, sql, /*cached=*/!sql_uid_cache_->bypasses(sql)));
        grpc_metadata_->enqueueMeta(std::move(meta));

        return uid;
    } CATCH_AND_LOG_RETURN("failed to cache sql uid meta:", std::nullopt)

    void AgentImpl::removeCacheSqlUid(const SqlUidMeta& sql_uid_meta) const try {
        // Only a bypassed statement has nothing to evict; an empty key is a
        // real cache entry (the normalizer empties all-comment SQL).
        if (enabled_ && sql_uid_meta.cached_) {
            sql_uid_cache_->remove(sql_uid_meta.cache_key_, sql_uid_meta.uid_);
        }
    } CATCH_AND_LOG("failed to remove cached sql uid meta:")

    void AgentService::recordException(
            const TraceId& trace_id, int64_t span_id,
            std::string_view url_template,
            std::vector<std::unique_ptr<Exception>>&& exceptions,
            const Config& /*config*/) const {
        recordException(trace_id, span_id, url_template, std::move(exceptions));
    }

    void AgentImpl::recordException(const TraceId& trace_id, int64_t span_id,
                                    std::string_view url_template,
                                    std::vector<std::unique_ptr<Exception>>&& exceptions) const try {
        // Callers without a snapshot use the current generation; spans keep
        // their captured generation through the overload below.
        const auto config = getConfig();
        if (!config) {
            return;
        }
        recordException(trace_id, span_id, url_template, std::move(exceptions), *config);
    } CATCH_AND_LOG("failed to record exception meta:")

    void AgentImpl::recordException(const TraceId& trace_id, int64_t span_id,
                                    std::string_view url_template,
                                    std::vector<std::unique_ptr<Exception>>&& exceptions,
                                    const Config& config) const try {
        if (!tracing_active() || !config.enable_callstack_trace) {
            return;
        }

        auto meta = std::make_unique<MetaData>(ExceptionMeta(trace_id, span_id, url_template,
                                                             std::move(exceptions)));
        grpc_metadata_->enqueueMeta(std::move(meta));
    } CATCH_AND_LOG("failed to record exception meta:")

    // These check enabled_ before touching the runtime generation so the
    // disabled-agent path remains free.
    bool AgentImpl::isStatusFail(const int status) const {
        if (!enabled_) {
            return false;
        }
        const auto& runtime = runtime_.load_cached_ref();
        if (runtime->http_status_errors) {
            return runtime->http_status_errors->isErrorCode(status);
        }
        return false;
    }

    void AgentImpl::recordHttpHeader(const bool server, const HeaderType which,
                                     HeaderReader& reader, PinpointAnnotation* annotation) const {
        if (!enabled_ || which < HTTP_REQUEST || which > HTTP_COOKIE) {
            return;
        }
        const auto& runtime = runtime_.load_cached_ref();
        // Owning copy of the recorder, not a reference into the snapshot:
        // recordHeader() runs host code (reader.Get()), and a re-entrant load
        // of runtime_ racing a config reload would refresh the TLS entry the
        // snapshot lives in, destroying a merely-referenced recorder mid-call.
        const auto recorder = server ? runtime->http_srv_header_recorder[which]
                                     : runtime->http_cli_header_recorder[which];
        if (recorder) {
            recorder->recordHeader(reader, annotation);
        }
    }

    void AgentImpl::recordServerHeader(const HeaderType which, HeaderReader& reader, PinpointAnnotation* annotation) const {
        recordHttpHeader(true, which, reader, annotation);
    }

    void AgentImpl::recordClientHeader(const HeaderType which, HeaderReader& reader, PinpointAnnotation* annotation) const {
        recordHttpHeader(false, which, reader, annotation);
    }

    static std::shared_ptr<AgentImpl> make_agent(std::shared_ptr<const Config> cfg,
                                                 const AgentOptions& options) {
        if (!cfg->enable) {
            return nullptr;
        }
        try {
            auto grpc_agent = std::make_unique<GrpcAgent>(cfg);
            grpc_agent->setServerMetaData(options.server_info, options.args, options.libs, options.agent_version);
            auto grpc_metadata = std::make_unique<GrpcMetadata>(cfg);
            auto grpc_span = std::make_unique<GrpcSpan>(cfg);
            auto grpc_stat = std::make_unique<GrpcStats>(cfg);
            auto grpc_command = std::make_unique<GrpcCommand>(cfg);
            // createShared (not make_shared): its SharedDeleter keeps the
            // final release bounded when the host drops the last reference
            // without calling Shutdown().
            return AgentImpl::createShared(cfg,
                std::move(grpc_agent), std::move(grpc_metadata), std::move(grpc_span),
                std::move(grpc_stat), std::move(grpc_command), options.app_type);
        } CATCH_AND_LOG_RETURN("make agent", nullptr)
    }

    // Public entry point: a failure to configure or construct the agent must
    // surface as a false return, never as an exception in the host
    // application.
    bool StartAgent(const AgentOptions& options) try {
        std::lock_guard<std::recursive_mutex> lock(global_agent_mutex);

        auto agent = global_agent().load();

        // Already running in this process: StartAgent() is one-shot per
        // process. Config changes flow through the config-file watcher, not
        // through repeated StartAgent() calls. Decided before the sink swap
        // below, so a repeated call cannot re-route the running agent's log.
        if (agent != nullptr && agent->ownedByThisProcess() &&
            !agent->isExiting() && !agent->initFailed()) {
            LOG_WARN("StartAgent() called again in this process; keeping the running agent");
            return true;
        }

        bool inherited_agent = false;
        bool init_failed_agent = false;
        bool replaced_agent = false;
        if (agent != nullptr) {
            // A global agent inherited across fork() is unusable here (its
            // threads and gRPC runtime live in the parent), and a fresh agent
            // cannot be built either: the parent's Start() ran grpc_init, and
            // gRPC must not be re-initialized in a process that forked after
            // grpc_init. Refuse loudly — the master process must not call
            // StartAgent() before forking.
            if (!agent->ownedByThisProcess()) {
                inherited_agent = true;
                // Evict the inherited handle so GlobalAgent() degrades to the
                // noop agent from now on, matching the message above. Dropping
                // what may be the last reference is safe: destruction in a
                // forked child goes through the pid-guarded teardown, which
                // abandons the inherited thread handles and leaks the parent's
                // gRPC clients instead of touching them.
                global_agent().store(nullptr);
                agent.reset();
            } else {
                // Retained AgentPtrs may outlive replacement; their teardown
                // must only close the logger generation they were created with.
                init_failed_agent = agent->initFailed();
                replaced_agent = true;
                if (init_failed_agent) {
                    // An init-failed agent has signaled its threads to stop
                    // (stop_after_init_failure()), but they are joined, and
                    // the URL-stat and agent-stat workers stopped, only by a
                    // teardown. Dropping our reference is not enough for one
                    // when the host still holds an AgentPtr, so tear it down
                    // here, before the successor takes over the logger below.
                    // Shutdown() also evicts it from the global handle.
                    agent->Shutdown();
                }
                global_agent().store(nullptr);
                agent.reset();
            }
        }

        // Start a new logger generation even if an old AgentPtr is still alive.
        Logger::getInstance().setSink(options.log_sink, /*new_agent=*/true);

        // Every failure below must drop the host sink installed above: with
        // no agent published, pt_agent_shutdown() reaches the noop agent and
        // a pure-C host has no other way to detach it, so a later warning
        // (e.g. from pt_agent_options_free) would call into userdata the host
        // already freed. The C header promises the sink is gone once
        // StartAgent() has failed.
        struct SinkGuard {
            bool armed{true};
            ~SinkGuard() {
                if (armed) {
                    try { Logger::getInstance().setSink({}); } catch (...) {}
                }
            }
        } sink_guard;

        if (inherited_agent) {
            LOG_ERROR("StartAgent() refused: the global agent was started in another process "
                      "(a master must not start an agent before fork()); tracing stays "
                      "disabled in this process");
            return false;
        }
        if (init_failed_agent) {
            LOG_WARN("global agent failed to initialize; replacing it with a new agent");
        } else if (replaced_agent) {
            // The documented way to restart after Shutdown(), not a fault.
            LOG_INFO("global agent is shut down; replacing it with a new agent");
        }

        auto cfg = make_config(options);
        if (!cfg || !cfg->check()) {
            return false;
        }
        agent = make_agent(std::move(cfg), options);
        if (agent == nullptr) {
            return false;
        }
        agent->setOptions(options);
        // Publish only a successfully launched agent. A synchronous Start()
        // failure must not install a permanently cold instance: every later
        // StartAgent() would treat it as the running agent and never call
        // Start() again. Leaving the singleton empty makes the next call
        // rebuild and retry from scratch.
        if (!agent->Start()) {
            return false;
        }
        global_agent().store(agent);
        sink_guard.armed = false;
        maybe_install_atexit_shutdown_hook(options);
        return true;
    } catch (...) {
        return false;
    }

    AgentPtr GlobalAgent() {
        // Reader path: a single owning load, no global_agent_mutex — taking
        // the writers' mutex here would stall every request behind a reload in
        // progress. Deliberately uncached (see global_agent()): a TLS snapshot
        // would pin the agent per thread, and the host may keep the returned
        // AgentPtr beyond this call, so an owning copy is needed regardless.
        auto agent = global_agent().load();
        if (agent == nullptr) {
            return noopAgent();
        }
        return agent;
    }

    uint64_t global_agent_generation() {
        return global_agent().generation();
    }

    // Public entry point: every failure is a result, never an exception in the
    // host, and every refusal leaves the agent as it was.
    ConfigReloadResult ReloadAgentConfig(std::string_view config_yaml) try {
        // Lock-free, like GlobalAgent(): reloadConfigFromYaml() takes
        // global_agent_mutex itself, after reload_mutex_ (the order every
        // reload path uses), and checks the agent's state under it.
        const auto agent = global_agent().load();

        ConfigReloadResult result;
        if (agent == nullptr) {
            result.status = ConfigReloadResult::Status::kNoAgent;
            result.message = "no agent is running in this process (StartAgent() was not called, "
                             "failed, or the agent was shut down)";
        } else {
            // Refuses the agents StartAgent() would replace (shut down, init
            // failed, inherited across fork()) without evicting them: a
            // refusal must not change state.
            result = agent->reloadConfigFromYaml(config_yaml);
        }
        if (!result.ok()) {
            LOG_WARN("agent config reload refused, nothing changed: {}", result.message);
        }
        return result;
    } catch (const std::exception& e) {
        ConfigReloadResult failed;
        try { failed.message = e.what(); } catch (...) {}
        return failed;
    } catch (...) {
        return {};
    }

    void set_global_agent(std::shared_ptr<AgentImpl> agent) {
        std::lock_guard<std::recursive_mutex> lock(global_agent_mutex);
        global_agent().store(std::move(agent));
    }

    void reset_global_agent() {
        std::lock_guard<std::recursive_mutex> lock(global_agent_mutex);
        global_agent().store(nullptr);
    }

}  // namespace pinpoint
