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

#include <atomic>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <string>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <system_error>
#include <mutex>
#include <thread>
#include <memory>
#include <sstream>
#include <algorithm>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <unistd.h>

#include "absl/strings/ascii.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_join.h"
#include "absl/strings/str_replace.h"
#include "absl/strings/str_split.h"

#include "logging.h"
#include "sampling.h"
#include "utility.h"
#include "config.h"
#include "object_name.h"

namespace YAML {
    // One `Span.IgnoreErrors` entry: `{ name: <exact error name>,
    // message_contains: <substring> }`. Both keys are optional (an absent one
    // matches anything) and, like every other config key, matched
    // case-insensitively; unknown keys are ignored. A non-map entry fails the
    // decode, which yaml-cpp reports as the BadConversion get_yaml() logs
    // before falling back to the current value.
    template <>
    struct convert<pinpoint::IgnoreErrorRule> {
        static Node encode(const pinpoint::IgnoreErrorRule& rule) {
            Node node(NodeType::Map);
            node["Name"] = rule.name;
            node["MessageContains"] = rule.message_contains;
            return node;
        }

        static bool decode(const Node& node, pinpoint::IgnoreErrorRule& rule) {
            if (!node.IsMap()) {
                return false;
            }
            for (const auto& kv : node) {
                if (!kv.first.IsScalar() || !kv.second.IsScalar()) {
                    return false;
                }
                const auto& key = kv.first.Scalar();
                if (absl::EqualsIgnoreCase(key, "Name")) {
                    rule.name = kv.second.Scalar();
                } else if (absl::EqualsIgnoreCase(key, "MessageContains") ||
                           absl::EqualsIgnoreCase(key, "Message_Contains")) {
                    rule.message_contains = kv.second.Scalar();
                }
            }
            return true;
        }
    };
}  // namespace YAML

namespace pinpoint {

    bool is_ignored_error(const std::vector<IgnoreErrorRule>& rules,
                          const std::string_view error_name, const std::string_view error_message) {
        return std::any_of(rules.begin(), rules.end(), [&](const IgnoreErrorRule& rule) {
            // An empty field is a wildcard, so a rule is "name and/or message".
            return (rule.name.empty() || rule.name == error_name) &&
                   (rule.message_contains.empty() || absl::StrContains(error_message, rule.message_contains));
        });
    }

    // One `Span.ErrorMark` / `Span.ErrorMarkExclude` token to its bit, 0 for an
    // unrecognised one. Tokens are matched case-insensitively like every other
    // config value here. kUnknown has no spelling on purpose: it is never
    // selectable, because it is always on.
    static int error_category_bit(const std::string_view token) {
        if (absl::EqualsIgnoreCase(token, "exception")) {
            return static_cast<int>(ErrorCategory::kException);
        }
        if (absl::EqualsIgnoreCase(token, "http-status")) {
            return static_cast<int>(ErrorCategory::kHttpStatus);
        }
        if (absl::EqualsIgnoreCase(token, "sql")) {
            return static_cast<int>(ErrorCategory::kSql);
        }
        return 0;
    }

    // Folds a category list into a mask. Each entry is split on commas, so the
    // YAML list also accepts comma-separated values. An empty entry is skipped
    // silently; anything else unrecognised is a typo worth naming, since it
    // silently widens or narrows which errors fail a transaction.
    static int to_category_mask(const std::vector<std::string>& categories,
                                const std::string_view key) {
        int mask = 0;
        for (const auto& entry : categories) {
            for (const std::string_view token : absl::StrSplit(entry, ',')) {
                const auto trimmed = absl::StripAsciiWhitespace(token);
                if (trimmed.empty()) {
                    continue;
                }
                if (const int bit = error_category_bit(trimmed); bit != 0) {
                    mask |= bit;
                } else {
                    LOG_WARN("invalid {} error category: '{}'", key, trimmed);
                }
            }
        }
        return mask;
    }

    int error_mark_mask(const std::vector<std::string>& mark,
                        const std::vector<std::string>& exclude) {
        const int marked = mark.empty() ? ALL_ERROR_CATEGORIES
                                        : to_category_mask(mark, "Span.ErrorMark");
        const int excluded = to_category_mask(exclude, "Span.ErrorMarkExclude");
        // kUnknown survives every exclusion. It is the category of a failure
        // whose cause was not classified, so excluding it would amount to
        // "never fail a transaction" — which is not what either key is for.
        return (marked & ~excluded) | static_cast<int>(ErrorCategory::kUnknown);
    }

    // Drops rules that match everything (both fields empty): silencing every
    // error is never what an operator meant by an ignore list, and a typo in
    // the key names would otherwise produce exactly that.
    static std::vector<IgnoreErrorRule> drop_empty_rules(std::vector<IgnoreErrorRule> rules) {
        const auto end = std::remove_if(rules.begin(), rules.end(), [](const IgnoreErrorRule& r) {
            return r.name.empty() && r.message_contains.empty();
        });
        if (end != rules.end()) {
            LOG_WARN("ignoring {} Span.IgnoreErrors rule(s) without a name or a message substring",
                     std::distance(end, rules.end()));
            rules.erase(end, rules.end());
        }
        return rules;
    }

    // Returns the effective env var prefix for the options: the configured
    // one, or the default when unset.
    static std::string effective_env_prefix(const AgentOptions& options) {
        return options.env_prefix.empty() ? std::string(env::DEFAULT_PREFIX)
                                          : options.env_prefix;
    }

    // Result of looking up a prefix-resolved env var: the fully resolved name
    // (for accurate logging) and the value (null when unset).
    struct ResolvedEnv {
        std::string name;
        const char* value;
        explicit operator bool() const { return value != nullptr; }
    };

    static ResolvedEnv get_env(const std::string& prefix, const char* suffix) {
        // Full env var name: "<prefix>_<suffix>" (e.g. "PINPOINT_CPP_APPLICATION_NAME").
        std::string name = prefix + "_" + suffix;
        const char* value = std::getenv(name.c_str());
        return {std::move(name), value};
    }

    // Stop signal for one watcher generation. Each watcher captures its own
    // signal by shared_ptr, so a stop issued to one generation can never be
    // undone by a later start: with a single shared signal, a start() racing
    // stop() could reset it before the old watcher — possibly still waiting
    // out its poll tick — observed it, leaving that watcher running forever
    // and the stopper blocked in join().
    //
    // A condition variable rather than sleep+atomic so a stop wakes the
    // watcher immediately; an uninterruptible poll-tick sleep would block
    // stop() — and therefore Shutdown() — for up to a full tick.
    struct ConfigFileWatcher::StopSignal {
        std::mutex mutex;
        std::condition_variable cv;
        bool requested{false};

        void request() {
            {
                std::lock_guard<std::mutex> lock(mutex);
                requested = true;
            }
            cv.notify_all();
        }

        bool stop_requested() {
            std::lock_guard<std::mutex> lock(mutex);
            return requested;
        }

        // Waits out one poll tick; returns true when a stop was requested
        // (either already pending or arriving during the wait).
        bool wait(std::chrono::milliseconds tick) {
            std::unique_lock<std::mutex> lock(mutex);
            return cv.wait_for(lock, tick, [this] { return requested; });
        }
    };

    constexpr auto kDefaultConfigWatcherPollInterval = std::chrono::milliseconds(1000);

    // Poll interval applied to the NEXT started watcher; each watcher thread
    // captures its value at start, so a running watcher is unaffected.
    // Constant-initialized and trivially destructible, so it is safe to touch
    // during process teardown.
    static std::atomic<std::chrono::milliseconds::rep> config_watcher_poll_interval_ms{
        kDefaultConfigWatcherPollInterval.count()};

    // Reads the whole config file; empty (with an error log) when unreadable.
    static std::string read_config_file(const std::string& config_file_path) {
        if (std::ifstream file(config_file_path); file.is_open()) {
            std::stringstream buffer;
            buffer << file.rdbuf();
            return buffer.str();
        }
        LOG_ERROR("can't open config file = {}", config_file_path);
        return {};
    }

    void set_config_watcher_poll_interval(std::chrono::milliseconds interval) {
        config_watcher_poll_interval_ms.store(
            (interval.count() > 0 ? interval : kDefaultConfigWatcherPollInterval).count());
    }

    ConfigFileWatcher::ConfigFileWatcher(std::string file_path, std::function<void()> reload)
        : file_path_(std::move(file_path)), reload_(std::move(reload)) {}

    ConfigFileWatcher::~ConfigFileWatcher() {
        // stop() joins (or abandons, in a forked child) so the member thread
        // is never destroyed joinable. Failures degrade to abandoning the
        // handle: throwing from a destructor would terminate the host.
        try {
            stop();
        } catch (...) {
            abandon_thread(thread_);
        }
    }

    void ConfigFileWatcher::start() {
        std::lock_guard<std::mutex> lock(mutex_);
        // Non-throwing exists(): a transient filesystem error here must degrade
        // to "no watcher", not propagate into StartAgent()'s catch and leave
        // the whole agent offline.
        std::error_code exists_ec;
        if (file_path_.empty() || !std::filesystem::exists(file_path_, exists_ec)) {
            return;
        }

        if (thread_.joinable()) {
            // A joinable handle from THIS process means the watcher is already
            // running. A joinable handle inherited across fork() references a
            // thread that does not exist in this child — abandon it (never
            // join or detach; see abandon_thread()) and fall through to start
            // a fresh watcher for this process.
            if (owner_pid_ == getpid()) {
                return;
            }
            abandon_thread(thread_);
        }
        auto stop = std::make_shared<StopSignal>();
        stop_ = stop;
        owner_pid_ = getpid();
        // Captured once: the watcher keeps this tick for its lifetime, so a
        // later set_config_watcher_poll_interval() cannot race the running
        // thread.
        const auto tick = std::chrono::milliseconds(config_watcher_poll_interval_ms.load());

        // running_ is published before the thread exists and cleared as the
        // body exits (see running()); if thread creation throws, the rollback
        // clears it again. The body captures `this` only for that store:
        // stop() joins the thread before this object is destroyed, and an
        // inherited (fork) handle never runs here at all.
        running_.store(true, std::memory_order_relaxed);
        struct ClearOnExit {
            std::atomic<bool>& flag;
            bool armed{true};
            ~ClearOnExit() { if (armed) flag.store(false, std::memory_order_relaxed); }
        };
        ClearOnExit rollback_if_spawn_throws{running_};
        thread_ = std::thread([this, path = file_path_, reload = reload_, stop, tick]() {
            ClearOnExit clear_running{running_};
            // Non-throwing overload: the throwing form could escape this thread
            // function (the file may have been removed since the exists() check
            // above), and an exception leaving a std::thread calls
            // std::terminate(). On error last_write_time stays default-
            // constructed, so the first iteration treats the file as changed.
            std::error_code seed_ec;
            auto last_write_time = std::filesystem::last_write_time(path, seed_ec);

            // A missing file is a state, not an error: a ConfigMap update
            // replaces the file rather than rewriting it, so the path is briefly
            // absent on every rollout. Reported at most once per reporter window
            // rather than once per tick, and polling continues so the
            // replacement is picked up.
            QueueDropReporter missing_reporter{};
            bool missing = false;

            // wait() covers a stop pending before the tick and one arriving
            // mid-tick, so shutdown need not wait out the polling interval.
            // The check below avoids starting reload work after an observed
            // stop; a stop can still race it, which is why stop() joins this
            // thread — the owning agent stops the watcher before tearing
            // anything down, so an in-flight reload always sees a live agent.
            while (!stop->wait(tick)) {
                try {
                    // Non-throwing overload: the throwing one turns every tick
                    // of an absent file into an exception, and the handler below
                    // into an unthrottled per-tick WARN.
                    std::error_code ec;
                    auto current = std::filesystem::last_write_time(path, ec);
                    if (ec) {
                        if (const auto suppressed = missing_reporter.acquire()) {
                            LOG_WARN("config file is missing: {} ({}); "
                                     "still watching, occurrences: {}",
                                     path, ec.message(), suppressed);
                        }
                        missing = true;
                        continue;
                    }
                    if (missing) {
                        // Reload on the transition rather than on the mtime
                        // comparison: a replacement file can carry any
                        // timestamp, including the one we last saw.
                        missing = false;
                        LOG_INFO("config file is back: {}; reloading", path);
                    } else if (current == last_write_time) {
                        continue;
                    }
                    last_write_time = current;
                    if (!stop->stop_requested()) {
                        reload();
                    }
                } catch (const std::exception& e) {
                    // reload() is host-supplied and may still throw; an
                    // exception leaving a std::thread calls std::terminate().
                    LOG_WARN("failed to watch config file: {}", e.what());
                } catch (...) {
                    LOG_WARN("failed to watch config file: unknown exception");
                }
            }
        });
        // Spawned: clearing the flag is now the thread's job.
        rollback_if_spawn_throws.armed = false;
    }

    void ConfigFileWatcher::requestStop() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stop_) {
            stop_->request();
        }
    }

    void ConfigFileWatcher::stop() {
        std::thread watcher_to_join;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!thread_.joinable()) {
                return;
            }
            // Inherited across fork(): the thread does not exist here, so
            // abandon the dead handle rather than joining it (which would
            // abort) or detaching it (which segfaults on glibc — see
            // abandon_thread()).
            if (owner_pid_ != getpid()) {
                abandon_thread(thread_);
                return;
            }
            if (stop_) {
                stop_->request();
            }
            watcher_to_join = std::move(thread_);
        }
        try {
            watcher_to_join.join();
        } catch (...) {
            // join() throws only for resource_deadlock_would_occur (stop()
            // called from the watcher thread itself) or a dead handle.
            // Destroying a joinable std::thread during the unwind would
            // std::terminate the host, so drop the handle instead.
            abandon_thread(watcher_to_join);
        }
    }

    // yaml-cpp resolves map keys case-sensitively; users may write them in any
    // case ("collector"/"Collector"/"COLLECTOR"), so try an exact match first
    // and fall back to a case-insensitive scan. Returns an undefined node when
    // `yaml` is not a map or nothing matches — undefined is falsy, so callers'
    // `if (node)` / default handling is unchanged.
    static YAML::Node find_node(const YAML::Node& yaml, std::string_view cname) {
        if (!yaml || !yaml.IsMap()) {
            return YAML::Node(YAML::NodeType::Undefined);
        }
        // Fast path: an exact match avoids scanning when the key is already
        // cased correctly (the common case).
        if (auto exact = yaml[std::string(cname)]) {
            return exact;
        }
        for (const auto& kv : yaml) {
            if (kv.first.IsScalar() && absl::EqualsIgnoreCase(kv.first.Scalar(), cname)) {
                return kv.second;
            }
        }
        return YAML::Node(YAML::NodeType::Undefined);
    }

    // Resolves a dotted path ("Collector.Grpc.SslEnable") one case-insensitive
    // segment at a time. Undefined (falsy) when any segment is missing.
    // Iterative: the path can come from the environment (ActiveProfile), and
    // a recursion per segment would let a long dotted value overflow the stack.
    static YAML::Node find_path(const YAML::Node& yaml, std::string_view path) {
        YAML::Node node = yaml;
        for (;;) {
            const auto dot = path.find('.');
            if (dot == std::string_view::npos) {
                return find_node(node, path);
            }
            // reset(), not operator=: assigning to a YAML::Node writes the
            // value into the document it aliases; reset re-seats the handle.
            node.reset(find_node(node, path.substr(0, dot)));
            if (!node.IsDefined()) {
                return node;
            }
            path.remove_prefix(dot + 1);
        }
    }

    // Values the yaml loader could not convert, one description each. Only
    // make_reload_config() collects them, to refuse the reload; every other
    // load passes null and degrades to the current value with a warning.
    using YamlErrors = std::vector<std::string>;

    // The getter guards the whole lookup, not just the conversion: yaml-cpp
    // throws from the subscript itself (BadSubscript on scalar nodes) and from
    // element-level conversions (TypedBadConversion<Element> inside vector
    // decoding), all of which derive from YAML::Exception. A malformed config
    // must degrade to defaults, never throw into the embedding application.
    template <typename T>
    static T get_yaml(const YAML::Node& yaml, std::string_view cname, T default_value,
                      const char* type_name, YamlErrors* errors) {
        try {
            if (auto node = find_path(yaml, cname)) {
                return node.as<T>();
            }
        } catch (const YAML::Exception& e) {
            if (errors) {
                errors->push_back(absl::StrCat("'", cname, "' is not a valid ", type_name,
                                               " (", e.what(), ")"));
            } else {
                LOG_WARN("Failed to read '{}' as {}: {}. Using default value",
                         std::string(cname), type_name, e.what());
            }
        }

        return default_value;
    }

    // Typed yaml readers keyed by the member's own type, so the field table
    // below can dispatch through std::visit. Every reader falls back to the
    // current member value, never a hardcoded default: `config` arrives
    // pre-seeded with the defaults (first load) or the running config (reload).
    // size_t members parse through int so a negative value survives to the
    // range checks in make_config() instead of wrapping.
    static void get_into(const YAML::Node& y, std::string_view key, bool& v, YamlErrors* e) {
        v = get_yaml(y, key, v, "boolean", e);
    }
    static void get_into(const YAML::Node& y, std::string_view key, int& v, YamlErrors* e) {
        v = get_yaml(y, key, v, "int", e);
    }
    static void get_into(const YAML::Node& y, std::string_view key, double& v, YamlErrors* e) {
        v = get_yaml(y, key, v, "double", e);
    }
    static void get_into(const YAML::Node& y, std::string_view key, std::string& v, YamlErrors* e) {
        v = get_yaml(y, key, v, "string", e);
    }
    static void get_into(const YAML::Node& y, std::string_view key, std::vector<std::string>& v,
                         YamlErrors* e) {
        v = get_yaml(y, key, v, "string vector", e);
    }
    static void get_into(const YAML::Node& y, std::string_view key, size_t& v, YamlErrors* e) {
        v = static_cast<size_t>(get_yaml(y, key, static_cast<int>(v), "int", e));
    }
    static void get_into(const YAML::Node& y, std::string_view key, std::vector<IgnoreErrorRule>& v,
                         YamlErrors* e) {
        v = drop_empty_rules(get_yaml(y, key, v, "ignore error rule vector", e));
    }

    // ---- Configuration field table ------------------------------------
    //
    // Every configuration field is declared exactly once here; the YAML
    // loader, the environment loader, to_config_string() and the reload
    // policy all iterate this table. `path` is the dotted YAML location and
    // also fixes the serialization order. `alias`/`env_alias` are deprecated
    // fallbacks, read first so the preferred name wins when both are set.

    template <typename T>
    using FieldGetter = const T& (*)(const Config&);
    using FieldRef = std::variant<FieldGetter<bool>, FieldGetter<int>, FieldGetter<double>,
                                  FieldGetter<size_t>, FieldGetter<std::string>,
                                  FieldGetter<std::vector<std::string>>,
                                  FieldGetter<std::vector<IgnoreErrorRule>>>;

    struct ConfigField {
        std::string_view path;
        FieldRef ref;
        bool reloadable;
        const char* env;
        std::string_view alias{};
        const char* env_alias = nullptr;
    };

    // The table hands out const references so to_config_string() can read
    // through it; the loaders (which own a non-const Config) cast back.
    template <typename T>
    static T& mut(const T& v) { return const_cast<T&>(v); }

#define REF(member) +[](const Config& c) -> const auto& { return c.member; }
    constexpr bool RELOAD = true;   // applied by a config-file reload
    constexpr bool FIXED = false;   // retained from the running config on reload

    static const ConfigField kConfigFields[] = {
        {"ApplicationName", REF(app_name_), FIXED, env::APPLICATION_NAME},
        {"AgentName", REF(agent_name_), FIXED, env::AGENT_NAME},
        {"UidVersion", REF(uid_version_), FIXED, env::UID_VERSION},
        {"ServiceName", REF(service_name_), FIXED, env::SERVICE_NAME},
        {"ApiKey", REF(api_key_), FIXED, env::API_KEY},
        {"ClusterNamespace", REF(cluster_namespace_), FIXED, env::CLUSTER_NAMESPACE},
        {"TraceIdVersion", REF(trace_id_version_), FIXED, env::TRACE_ID_VERSION},
        // FIXED, not RELOAD: make_agent() is the only consumer and it reads
        // this once, when the agent is constructed, so a reload can never start
        // or stop tracing. Tagged FIXED the running value is retained and the
        // non-reloadable warning names the attempt; tagged RELOAD the value
        // would change silently under a running agent that ignores it.
        // IsContainer below is genuinely reloadable — build_agent_info()
        // re-reads it for each periodic re-registration.
        {"Enable", REF(enable), FIXED, env::ENABLE},
        {"IsContainer", REF(is_container), RELOAD, env::IS_CONTAINER},
        {"Log.Level", REF(log.level), RELOAD, env::LOG_LEVEL, "LogLevel"},
        {"Log.FilePath", REF(log.file_path), RELOAD, env::LOG_FILE_PATH},
        {"Log.MaxFileSize", REF(log.max_file_size), RELOAD, env::LOG_MAX_FILE_SIZE},
        {"Log.MaxBackups", REF(log.max_backups), RELOAD, env::LOG_MAX_BACKUPS},
        {"Collector.Host", REF(collector.host), FIXED, env::COLLECTOR_HOST, "Collector.GrpcHost", env::GRPC_HOST},
        {"Collector.AgentPort", REF(collector.agent_port), FIXED, env::COLLECTOR_AGENT_PORT, "Collector.GrpcAgentPort", env::GRPC_AGENT_PORT},
        {"Collector.SpanPort", REF(collector.span_port), FIXED, env::COLLECTOR_SPAN_PORT, "Collector.GrpcSpanPort", env::GRPC_SPAN_PORT},
        {"Collector.StatPort", REF(collector.stat_port), FIXED, env::COLLECTOR_STAT_PORT, "Collector.GrpcStatPort", env::GRPC_STAT_PORT},
        {"Collector.Grpc.SslEnable", REF(collector.grpc.ssl.enable), FIXED, env::GRPC_SSL_ENABLE},
        {"Collector.Grpc.TrustCertFilePath", REF(collector.grpc.ssl.trust_cert_file_path), FIXED, env::GRPC_SSL_TRUST_CERT_FILE_PATH},
        {"Collector.Grpc.RootCertFilePath", REF(collector.grpc.ssl.root_cert_file_path), FIXED, env::GRPC_SSL_ROOT_CERT_FILE_PATH},
        {"Collector.Grpc.KeepAliveTimeMs", REF(collector.grpc.channel.keepalive_time_ms), FIXED, env::GRPC_KEEPALIVE_TIME_MS},
        {"Collector.Grpc.KeepAliveTimeoutMs", REF(collector.grpc.channel.keepalive_timeout_ms), FIXED, env::GRPC_KEEPALIVE_TIMEOUT_MS},
        {"Collector.Grpc.KeepAlivePermitWithoutCalls", REF(collector.grpc.channel.keepalive_permit_without_calls), FIXED, env::GRPC_KEEPALIVE_PERMIT_WITHOUT_CALLS},
        {"Collector.Grpc.MaxSendMessageSize", REF(collector.grpc.channel.max_send_message_size), FIXED, env::GRPC_MAX_SEND_MESSAGE_SIZE},
        {"Collector.Grpc.MaxReceiveMessageSize", REF(collector.grpc.channel.max_receive_message_size), FIXED, env::GRPC_MAX_RECEIVE_MESSAGE_SIZE},
        {"Collector.Grpc.SenderQueueSize", REF(collector.grpc.channel.sender_queue_size), FIXED, env::GRPC_SENDER_QUEUE_SIZE},
        {"Collector.Grpc.ChannelMaxAgeMs", REF(collector.grpc.channel.channel_max_age_ms), FIXED, env::GRPC_CHANNEL_MAX_AGE_MS},
        {"Collector.Grpc.StreamMaxAgeMs", REF(collector.grpc.channel.stream_max_age_ms), FIXED, env::GRPC_STREAM_MAX_AGE_MS},
        {"Collector.Grpc.IdleTimeoutMs", REF(collector.grpc.channel.idle_timeout_ms), FIXED, env::GRPC_IDLE_TIMEOUT_MS},
        {"Collector.Grpc.Compression", REF(collector.grpc.compression), FIXED, env::GRPC_COMPRESSION},
        {"Collector.AgentInfo.RefreshIntervalMs", REF(collector.agent_info.refresh_interval_ms), FIXED, env::AGENT_INFO_REFRESH_INTERVAL_MS},
        {"Collector.AgentInfo.SendRetryIntervalMs", REF(collector.agent_info.send_retry_interval_ms), FIXED, env::AGENT_INFO_SEND_RETRY_INTERVAL_MS},
        {"Collector.AgentInfo.MaxTryPerAttempt", REF(collector.agent_info.max_try_per_attempt), FIXED, env::AGENT_INFO_MAX_TRY_PER_ATTEMPT},
        {"Collector.SpanBatch.Size", REF(collector.span_batch.size), FIXED, env::SPAN_BATCH_SIZE},
        {"Collector.SpanBatch.FlushIntervalMs", REF(collector.span_batch.flush_interval_ms), FIXED, env::SPAN_BATCH_FLUSH_INTERVAL_MS},
        {"Collector.SpanBatch.CollectDeadlineMs", REF(collector.span_batch.collect_deadline_ms), FIXED, env::SPAN_BATCH_COLLECT_DEADLINE_MS},
        {"Collector.SpanBatch.MaxConcurrentRequests", REF(collector.span_batch.max_concurrent_requests), FIXED, env::SPAN_BATCH_MAX_CONCURRENT_REQUESTS},
        {"Stat.Enable", REF(stat.enable), FIXED, env::STAT_ENABLE},
        {"Stat.BatchCount", REF(stat.batch_count), FIXED, env::STAT_BATCH_COUNT},
        {"Stat.BatchInterval", REF(stat.collect_interval), FIXED, env::STAT_BATCH_INTERVAL},
        {"Sampling.Type", REF(sampling.type), RELOAD, env::SAMPLING_TYPE},
        {"Sampling.CounterRate", REF(sampling.counter_rate), RELOAD, env::SAMPLING_COUNTER_RATE},
        {"Sampling.PercentRate", REF(sampling.percent_rate), RELOAD, env::SAMPLING_PERCENT_RATE},
        {"Sampling.NewThroughput", REF(sampling.new_throughput), RELOAD, env::SAMPLING_NEW_THROUGHPUT},
        {"Sampling.ContinueThroughput", REF(sampling.cont_throughput), RELOAD, env::SAMPLING_CONTINUE_THROUGHPUT},
        {"Span.QueueSize", REF(span.queue_size), FIXED, env::SPAN_QUEUE_SIZE},
        {"Span.MaxEventDepth", REF(span.max_event_depth), RELOAD, env::SPAN_MAX_EVENT_DEPTH},
        {"Span.MaxEventSequence", REF(span.max_event_sequence), RELOAD, env::SPAN_MAX_EVENT_SEQUENCE},
        {"Span.EventChunkSize", REF(span.event_chunk_size), RELOAD, env::SPAN_EVENT_CHUNK_SIZE},
        {"Span.IgnoreErrors", REF(span.ignore_errors), RELOAD, env::SPAN_IGNORE_ERRORS},
        {"Span.ErrorMark", REF(span.error_mark), RELOAD, env::SPAN_ERROR_MARK},
        {"Span.ErrorMarkExclude", REF(span.error_mark_exclude), RELOAD, env::SPAN_ERROR_MARK_EXCLUDE},
        {"Http.CollectUrlStat", REF(http.url_stat.enable), FIXED, env::HTTP_COLLECT_URL_STAT},
        {"Http.UrlStatLimit", REF(http.url_stat.limit), FIXED, env::HTTP_URL_STAT_LIMIT},
        {"Http.UrlStatQueueSize", REF(http.url_stat.queue_size), FIXED, env::HTTP_URL_STAT_QUEUE_SIZE},
        {"Http.UrlStatEnableTrimPath", REF(http.url_stat.enable_trim_path), FIXED, env::HTTP_URL_STAT_ENABLE_TRIM_PATH},
        {"Http.UrlStatTrimPathDepth", REF(http.url_stat.trim_path_depth), FIXED, env::HTTP_URL_STAT_TRIM_PATH_DEPTH},
        {"Http.UrlStatMethodPrefix", REF(http.url_stat.method_prefix), FIXED, env::HTTP_URL_STAT_METHOD_PREFIX},
        {"Http.Server.StatusCodeErrors", REF(http.server.status_errors), RELOAD, env::HTTP_SERVER_STATUS_CODE_ERRORS},
        {"Http.Server.ExcludeUrl", REF(http.server.exclude_url), RELOAD, env::HTTP_SERVER_EXCLUDE_URL},
        {"Http.Server.ExcludeMethod", REF(http.server.exclude_method), RELOAD, env::HTTP_SERVER_EXCLUDE_METHOD},
        {"Http.Server.RecordRequestHeader", REF(http.server.rec_request_header), RELOAD, env::HTTP_SERVER_RECORD_REQUEST_HEADER},
        {"Http.Server.RecordRequestCookie", REF(http.server.rec_request_cookie), RELOAD, env::HTTP_SERVER_RECORD_REQUEST_COOKIE},
        {"Http.Server.RecordResponseHeader", REF(http.server.rec_response_header), RELOAD, env::HTTP_SERVER_RECORD_RESPONSE_HEADER},
        {"Http.Server.ProxyUserHeaderNames", REF(http.server.proxy_user_header_names), RELOAD, env::HTTP_SERVER_PROXY_USER_HEADER_NAMES},
        {"Http.Server.ProxyHeaderEnable", REF(http.server.proxy_header_enable), RELOAD, env::HTTP_SERVER_PROXY_HEADER_ENABLE},
        {"Http.Server.RecordRequestParam", REF(http.server.record_request_param), RELOAD, env::HTTP_SERVER_RECORD_REQUEST_PARAM},
        {"Http.Server.RealIpHeader", REF(http.server.real_ip_header), RELOAD, env::HTTP_SERVER_REAL_IP_HEADER},
        {"Http.Server.RealIpEmptyValue", REF(http.server.real_ip_empty_value), RELOAD, env::HTTP_SERVER_REAL_IP_EMPTY_VALUE},
        {"Http.Client.RecordRequestHeader", REF(http.client.rec_request_header), RELOAD, env::HTTP_CLIENT_RECORD_REQUEST_HEADER},
        {"Http.Client.RecordRequestCookie", REF(http.client.rec_request_cookie), RELOAD, env::HTTP_CLIENT_RECORD_REQUEST_COOKIE},
        {"Http.Client.RecordResponseHeader", REF(http.client.rec_response_header), RELOAD, env::HTTP_CLIENT_RECORD_RESPONSE_HEADER},
        {"Http.Client.RecordUrlQuery", REF(http.client.record_url_query), RELOAD, env::HTTP_CLIENT_RECORD_URL_QUERY},
        {"Sql.MaxBindArgsSize", REF(sql.max_bind_args_size), RELOAD, env::SQL_MAX_BIND_ARGS_SIZE},
        {"Sql.EnableSqlStats", REF(sql.enable_sql_stats), RELOAD, env::SQL_ENABLE_SQL_STATS},
        {"Sql.EnableRawSqlCache", REF(sql.enable_raw_sql_cache), RELOAD, env::SQL_ENABLE_RAW_SQL_CACHE},
        {"Sql.TraceBindValue", REF(sql.trace_bind_value), RELOAD, env::SQL_TRACE_BIND_VALUE},
        {"Sql.RemoveComments", REF(sql.remove_comments), FIXED, env::SQL_REMOVE_COMMENTS},
        {"Sql.CacheSize", REF(sql.cache_size), FIXED, env::SQL_CACHE_SIZE},
        {"Sql.CacheLengthLimit", REF(sql.cache_length_limit), FIXED, env::SQL_CACHE_LENGTH_LIMIT},
        {"Sql.CacheExpireHours", REF(sql.cache_expire_hours), FIXED, env::SQL_CACHE_EXPIRE_HOURS},
        {"Sql.ErrorCount", REF(sql.error_count), RELOAD, env::SQL_ERROR_COUNT},
        {"EnableCallstackTrace", REF(enable_callstack_trace), RELOAD, env::ENABLE_CALLSTACK_TRACE},
        {"CallstackTraceNewThroughput", REF(callstack_trace_new_throughput), RELOAD, env::CALLSTACK_TRACE_NEW_THROUGHPUT},
        {"EnableConfigFileWatcher", REF(enable_config_file_watcher), FIXED, env::ENABLE_CONFIG_FILE_WATCHER},
        // RELOAD: a reload re-reads the file's ActiveProfile and applies that
        // profile.
        {"ActiveProfile", REF(active_profile), RELOAD, env::ACTIVE_PROFILE},
    };
#undef REF

    // The `Profile.<name>` subtree selected by ActiveProfile, or an undefined
    // node when no profile applies. The name comes from the environment first
    // (it outranks the file everywhere else too), then the file's own
    // ActiveProfile key, then the running/default value. A name that the file
    // has no subtree for is warned about and ignored.
    // find_path() makes both "Profile" and the name case-insensitive and lets a
    // dotted name select a nested subtree, matching viper's `profile.<name>`.
    static YAML::Node select_profile(const YAML::Node& yaml, const std::string& prefix,
                                     std::string& active_profile, YamlErrors* errors) {
        get_into(yaml, "ActiveProfile", active_profile, errors);
        if (auto e = get_env(prefix, env::ACTIVE_PROFILE)) {
            active_profile = e.value;
        }
        if (active_profile.empty()) {
            return YAML::Node(YAML::NodeType::Undefined);
        }
        auto profile = find_path(yaml, "Profile." + active_profile);
        if (!profile || !profile.IsMap()) {
            LOG_WARN("config file doesn't have the profile: {}", active_profile);
            return YAML::Node(YAML::NodeType::Undefined);
        }
        return profile;
    }

    static void load_yaml_config(const YAML::Node& yaml, Config& config, bool& is_container_set,
                                 YamlErrors* errors) {
        if (yaml.size() < 1) {
            return;
        }
        for (const auto& f : kConfigFields) {
            std::visit([&](auto ref) {
                auto& value = mut(ref(config));
                // Deprecated key first: the preferred name then overrides it.
                if (!f.alias.empty()) {
                    get_into(yaml, f.alias, value, errors);
                }
                get_into(yaml, f.path, value, errors);
            }, f.ref);
        }
        // The IsContainer key being present (even malformed) means the user
        // decided containerness explicitly, so auto-detection is skipped.
        if (find_path(yaml, "IsContainer")) {
            is_container_set = true;
        }
    }

    // Whether a dotted file path names a table field (or a deprecated alias),
    // or is a strict prefix of one ("Collector", "Collector.Grpc").
    static bool is_known_path(std::string_view path) {
        for (const auto& f : kConfigFields) {
            if (absl::EqualsIgnoreCase(f.path, path) ||
                (!f.alias.empty() && absl::EqualsIgnoreCase(f.alias, path))) {
                return true;
            }
        }
        return false;
    }
    static bool is_known_prefix(std::string_view path) {
        for (const auto& f : kConfigFields) {
            if (f.path.size() > path.size() && f.path[path.size()] == '.' &&
                absl::EqualsIgnoreCase(f.path.substr(0, path.size()), path)) {
                return true;
            }
        }
        return false;
    }

    // The reverse of the table-driven loader: walks the file's map tree and
    // warns about every key the table does not know. The loader only ever looks
    // up known paths, so without this a misspelled key ("Sampling.CounterRte")
    // is silently ignored and, being unknown, never appears in the "config:"
    // dump either — the one place the documentation sends an operator whose
    // setting seems to have no effect. `Profile.<name>` subtrees are checked
    // against the same table as the top level, since the loader reads them
    // with it. Depth-bounded: the tree comes from a file the host controls,
    // but a stack overflow is still the wrong failure for a deep document.
    static void warn_unknown_keys(const YAML::Node& node, const std::string& prefix, int depth) {
        if (!node || !node.IsMap() || depth > 8) {
            return;
        }
        for (const auto& kv : node) {
            if (!kv.first.IsScalar()) {
                continue;
            }
            const std::string path = prefix.empty() ? kv.first.Scalar() : prefix + "." + kv.first.Scalar();
            if (prefix.empty() && absl::EqualsIgnoreCase(path, "Profile")) {
                if (kv.second.IsMap()) {
                    for (const auto& profile : kv.second) {
                        warn_unknown_keys(profile.second, "", depth + 1);
                    }
                }
                continue;
            }
            if (is_known_path(path)) {
                continue;
            }
            if (kv.second.IsMap() && is_known_prefix(path)) {
                warn_unknown_keys(kv.second, path, depth + 1);
                continue;
            }
            LOG_WARN("unknown config key '{}' is ignored (check the spelling against doc/config.md)", path);
        }
    }

    template <typename T, typename Parse>
    static T safe_env_parse(Parse parse, const char* desc, const char* env_name,
                            const char* env_value, T default_value) {
        if (auto result = parse(env_value)) {
            return result.value();
        }
        LOG_WARN("{} value '{}' for environment variable '{}'. Using default value: {}",
                 desc, env_value, env_name, default_value);
        return default_value;
    }

    // Typed env readers keyed by the member's own type, mirroring get_into().
    // Like the yaml getters, every parse failure falls back to the CURRENT
    // member value — which at this point carries the yaml-loaded (or default)
    // setting — never a hardcoded default. A malformed env var must degrade to
    // "env override ignored", not silently clobber a value the user set in the
    // config file.
    static void env_into(const ResolvedEnv& e, bool& v) {
        v = safe_env_parse(stob_, "Failed to parse boolean", e.name.c_str(), e.value, v);
    }
    static void env_into(const ResolvedEnv& e, int& v) {
        v = safe_env_parse(stoi_, "Invalid integer", e.name.c_str(), e.value, v);
    }
    static void env_into(const ResolvedEnv& e, double& v) {
        v = safe_env_parse(stod_, "Invalid double", e.name.c_str(), e.value, v);
    }
    static void env_into(const ResolvedEnv& e, std::string& v) { v = e.value; }
    static void env_into(const ResolvedEnv& e, size_t& v) {
        v = static_cast<size_t>(
            safe_env_parse(stoi_, "Invalid integer", e.name.c_str(), e.value, static_cast<int>(v)));
    }
    static void env_into(const ResolvedEnv& e, std::vector<IgnoreErrorRule>& v) {
        // Flat spelling of the YAML list of maps: comma separated
        // "<name>[@<message substring>]" entries, so "@timeout" is a
        // message-only rule. SkipEmpty for the same reason as below.
        std::vector<IgnoreErrorRule> rules;
        for (const std::string_view entry : absl::StrSplit(e.value, ',', absl::SkipEmpty())) {
            const auto at = entry.find('@');
            if (at == std::string_view::npos) {
                rules.push_back({std::string(entry), {}});
            } else {
                rules.push_back({std::string(entry.substr(0, at)), std::string(entry.substr(at + 1))});
            }
        }
        v = drop_empty_rules(std::move(rules));
    }
    static void env_into(const ResolvedEnv& e, std::vector<std::string>& v) {
        // SkipEmpty keeps an empty (or all-commas) variable from producing
        // phantom "" entries: e.g. HTTP_SERVER_EXCLUDE_URL="" must clear the
        // list, not build a URL filter around a single empty pattern.
        v = absl::StrSplit(e.value, ',', absl::SkipEmpty());
    }

    // `reloadable_only` skips the non-reloadable fields on a reload: they are
    // overwritten with the running values by retainNonReloadableFrom() anyway,
    // so re-applying the environment there changes nothing except to mask the
    // warning that fires when the file tries to change one of them.
    static void load_env_config(const std::string& prefix, Config& config, bool& is_container_set,
                                bool reloadable_only) {
        for (const auto& f : kConfigFields) {
            if (reloadable_only && !f.reloadable) {
                continue;
            }
            // Deprecated variable first: the preferred name then overrides it.
            for (const char* suffix : {f.env_alias, f.env}) {
                if (!suffix) {
                    continue;
                }
                if (auto e = get_env(prefix, suffix)) {
                    std::visit([&](auto ref) { env_into(e, mut(ref(config))); }, f.ref);
                    if (f.path == "IsContainer") {
                        is_container_set = true;
                    }
                }
            }
        }
    }

    static bool is_container_env() {
        std::error_code ec;
        const char* k = std::getenv("KUBERNETES_SERVICE_HOST");
        return std::filesystem::exists("/.dockerenv", ec) || (k && *k);
    }

    std::string resolve_config_file_path(const AgentOptions& options) {
        if (auto e = get_env(effective_env_prefix(options), env::CONFIG_FILE)) {
            return e.value;
        }
        return options.config_file_path;
    }

    constexpr int MIN_PORT = 1;
    constexpr int MAX_PORT = 65535;
    // Not a floor the config clamps to — the smallest rate that survives
    // PercentSampler's truncation. Below it, percent sampling is off.
    constexpr double MIN_SAMPLING_PERCENT_RATE = 0.01;
    constexpr double MAX_SAMPLING_PERCENT_RATE = 100.0;
    constexpr int MIN_SPAN_QUEUE_SIZE = 1;
    constexpr int MAX_SPAN_QUEUE_SIZE = 65536;
    constexpr int UNLIMITED_SIZE = -1;
    constexpr int MIN_SPAN_EVENT_DEPTH = 2;
    constexpr int MIN_SPAN_EVENT_SEQUENCE = 4;
    constexpr int MAX_SPAN_EVENT_DEPTH = INT32_MAX;
    constexpr int MAX_SPAN_EVENT_SEQUENCE = INT32_MAX;
    constexpr int MIN_STAT_BATCH_COUNT = 1;
    constexpr int MAX_STAT_BATCH_COUNT = 100;
    constexpr int MIN_STAT_INTERVAL_MS = 1000;
    // Keep collection batches bounded even when the configuration is invalid.
    constexpr int MAX_STAT_INTERVAL_MS = 10000;
    constexpr int MIN_GRPC_QUEUE_SIZE = 1;
    constexpr int MAX_GRPC_QUEUE_SIZE = 65536;
    // Documented minimum of GRPC_ARG_CLIENT_IDLE_TIMEOUT_MS (channel_arg_names.h).
    constexpr int MIN_GRPC_IDLE_TIMEOUT_MS = 1000;
    constexpr int MIN_URL_STAT_QUEUE_SIZE = 1;
    constexpr int MAX_URL_STAT_QUEUE_SIZE = 65536;
    // Keys per tick, and up to six ticks are held at once (the one in
    // progress and five completed), so this bounds the URL-stat tables
    // themselves: ten times the default, around tens of MB at the ceiling.
    constexpr int MAX_URL_STAT_LIMIT = 10000;
    // Per SQL cache; three caches, each bounded by this x Sql.CacheLengthLimit
    // (the id cache by the largest statement seen), so the cap keeps a typo
    // from committing gigabytes at startup.
    constexpr int MIN_SQL_CACHE_SIZE = 1;
    constexpr int MAX_SQL_CACHE_SIZE = 65536;

    // Range/validity checks shared by every clamp site in make_config().
    // in_range: outside [lo, hi] warns and falls back. at_least: below min
    // warns and falls back. clamp_min: below min warns and clamps to min.
    template <typename T>
    static void in_range(T& v, T lo, T hi, T fallback, const char* what) {
        if (v < lo || v > hi) {
            LOG_WARN("{} {} is out of range ({}-{}), using default: {}", what, v, lo, hi, fallback);
            v = fallback;
        }
    }

    template <typename T>
    static void at_least(T& v, T min, T fallback, const char* what) {
        if (v < min) {
            LOG_WARN("{} {} is invalid, using default: {}", what, v, fallback);
            v = fallback;
        }
    }

    template <typename T>
    static void clamp_min(T& v, T min, const char* what) {
        if (v < min) {
            LOG_WARN("{} {} is below minimum, clamping to: {}", what, v, min);
            v = min;
        }
    }

    // Expands %pid% in the log file path at sink-application time (Config keeps
    // the raw value, so reload comparisons and to_config_string() round-trips
    // stay stable). Lets sibling pre-fork workers write separate log files —
    // the built-in size rotation is not multi-process safe on a shared file.
    static std::string expand_log_file_path(const std::string& path) {
        const std::string pid = std::to_string(static_cast<long>(getpid()));
        return absl::StrReplaceAll(path, {{"%pid%", pid}});
    }

    static void apply_log_config(const Config& cfg, const Config* old) {
        // Skip the file logger when its settings are unchanged: setFileLogger()
        // closes and reopens the stream, and a reload triggered by an unrelated
        // setting should not churn the log file. An empty path is applied too —
        // that is how removing FilePath at runtime switches back to stdout.
        // Comparing raw (unexpanded) paths is equivalent: the expansion is
        // constant within one process.
        if (!old || old->log.file_path != cfg.log.file_path ||
            old->log.max_file_size != cfg.log.max_file_size ||
            old->log.max_backups != cfg.log.max_backups) {
            Logger::getInstance().setFileLogger(
                expand_log_file_path(cfg.log.file_path), cfg.log.max_file_size,
                cfg.log.max_backups);
        }
        if (!old || old->log.level != cfg.log.level) {
            Logger::getInstance().setLogLevel(cfg.log.level);
        }
    }

    // The shared body of make_config() and make_reload_config() (see their
    // contracts in config.h). `replace` selects the latter: @p old is then
    // non-null, the config is resolved from the defaults instead of seeded
    // from @p old, and every input error is reported through `replace` and
    // returns nullptr instead of degrading. Callers own exception handling.
    static std::shared_ptr<Config> build_config(const AgentOptions& options,
                                                const std::shared_ptr<const Config>& old,
                                                ConfigReloadResult* replace) {
        // Seed the config with the running values on a watcher reload so every
        // setting absent from the file keeps its current value (including
        // env-sourced ones applied at first load) instead of reverting to its
        // default. On a first load and a replacement the Config member
        // initializers are the defaults.
        const bool seed_from_old = old && !replace;
        auto config = seed_from_old ? std::make_shared<Config>(*old) : std::make_shared<Config>();
        // Each generation gets a distinguishable revision (see Config::revision).
        config->revision = old ? old->revision + 1 : 1;
        if (replace) {
            // Not a configuration input: resolving against the running id keeps
            // it, where a freshly minted id would read as an identity change.
            config->agent_id_ = old->agent_id_;
        }
        bool is_container_set = false;
        const auto prefix = effective_env_prefix(options);

        const auto fail = [replace](ConfigReloadResult::Status status,
                                    std::string message) -> std::shared_ptr<Config> {
            replace->status = status;
            replace->message = std::move(message);
            return nullptr;
        };

        // File-over-string precedence, documented at AgentOptions: the file's
        // content replaces options.config_yaml wholesale (the sources are
        // never merged), and the path may come from the CONFIG_FILE env var
        // rather than from the embedder itself. A replacement reads the YAML
        // only; its caller refuses while a file is the source.
        const auto config_path = replace ? std::string() : resolve_config_file_path(options);
        const std::string user_config =
            !config_path.empty() ? read_config_file(config_path) : options.config_yaml;

        YAML::Node yaml;
        if (!user_config.empty()) {
            try {
                yaml = YAML::Load(user_config);
            } catch (const YAML::Exception& e) {
                if (replace) {
                    return fail(ConfigReloadResult::Status::kInvalidYaml,
                                absl::StrCat("yaml parsing exception = ", e.what()));
                }
                LOG_ERROR("yaml parsing exception = {} - continuing with defaults", e.what());
            }
        }
        // A scalar or sequence document names no setting; the loader would
        // silently find nothing in it. Null is an empty document.
        if (replace && !yaml.IsNull() && !yaml.IsMap()) {
            return fail(ConfigReloadResult::Status::kInvalidYaml,
                        "the yaml document is not a mapping of config keys");
        }

        YamlErrors yaml_errors;
        YamlErrors* const errors = replace ? &yaml_errors : nullptr;
        try {
            // Precedence: defaults < file top level < file profile < env.
            // The profile is selected before the file is loaded so its own
            // keys can be read with the same table-driven loader.
            const auto profile = select_profile(yaml, prefix, config->active_profile, errors);
            load_yaml_config(yaml, *config, is_container_set, errors);
            if (profile) {
                load_yaml_config(profile, *config, is_container_set, errors);
            }
            warn_unknown_keys(yaml, "", 0);
        } catch (const std::exception& e) {
            // E.g. a section node of the wrong shape (BadSubscript) that the
            // per-key getters cannot intercept. Keep whatever was parsed so
            // far and continue with defaults plus environment overrides.
            if (replace) {
                return fail(ConfigReloadResult::Status::kInvalidConfig,
                            absl::StrCat("failed to load yaml config: ", e.what()));
            }
            LOG_ERROR("failed to load yaml config: {} - continuing with defaults", e.what());
        }
        if (!yaml_errors.empty()) {
            return fail(ConfigReloadResult::Status::kInvalidConfig,
                        absl::StrJoin(yaml_errors, "; "));
        }
        // Environment variables outrank the config file (doc/config.md) and keep
        // doing so across a reload, so they are re-applied on top of the file on
        // every load: seeding from the running config alone would let the file
        // take an env-sourced key over the moment it starts naming it. Only
        // variables actually present in the process environment are applied, so
        // a file-only key still reloads normally. A replacement applies them to
        // every field, as a start would: its non-reloadable values are compared
        // against the running ones, and a value the environment pins is not a
        // change a restart would make.
        load_env_config(prefix, *config, is_container_set, /*reloadable_only=*/seed_from_old);

        // Configure the logger immediately on the first load so the rest of
        // make_config() (identity resolution, range checks) already logs to
        // the configured sink and level. On a reload the logger is applied at
        // the end instead, once this config is complete and can no longer be
        // rejected.
        if (!old) {
            apply_log_config(*config, nullptr);
        }

        // Resolve agent self-identity (ObjectName) according to the configured
        // uid version. The resolver owns version-aware validation (e.g.
        // applicationName <=24 for v1 vs <=254 for v3, which check() cannot
        // distinguish since both map to version 1).
        {
            const auto name_version = parse_name_version(config->uid_version_);
            config->object_name_version_ =
                (name_version == NameVersion::kV4) ? object_name::VERSION_V4
                                                   : object_name::VERSION_V1;

            ObjectNameInput in;
            // The agent id is not a configuration input: it is empty on the
            // first load (the resolver auto-generates one) and carries the
            // running agent's id on a reload so identity resolution keeps it
            // stable instead of minting a new id.
            in.agent_id = config->agent_id_;
            in.agent_name = config->agent_name_;
            in.application_name = config->app_name_;
            in.service_name = config->service_name_;
            in.api_key = config->api_key_;

            if (auto object_name = resolve_object_name(name_version, in)) {
                config->agent_id_ = object_name->agent_id;
                config->agent_name_ = object_name->agent_name;
                config->app_name_ = object_name->application_name;
                config->service_name_ = object_name->service_name;
                config->api_key_ = object_name->api_key;
                config->identity_resolved_ = true;
            } else {
                // A required identity value is missing/invalid. Keep returning a
                // populated config (callers may inspect it); Config::check() fails
                // and StartAgent() degrades to a noop agent. Ensure agent_id is
                // populated for diagnostic logging.
                LOG_ERROR("failed to resolve agent identity (uid.version='{}')",
                          config->uid_version_.empty() ? "v4" : config->uid_version_);
                if (config->agent_id_.empty()) {
                    config->agent_id_ = base64_encode_uuid(generate_uuid_v7());
                }
                config->identity_resolved_ = false;
            }
        }

        in_range(config->trace_id_version_, 1, 2, defaults::TRACE_ID_VERSION, "trace id version");

        in_range(config->collector.agent_port, MIN_PORT, MAX_PORT, defaults::AGENT_PORT, "collector agent port");
        in_range(config->collector.span_port, MIN_PORT, MAX_PORT, defaults::SPAN_PORT, "collector span port");
        in_range(config->collector.stat_port, MIN_PORT, MAX_PORT, defaults::STAT_PORT, "collector stat port");

        in_range(config->stat.batch_count, MIN_STAT_BATCH_COUNT, MAX_STAT_BATCH_COUNT,
                 defaults::STAT_BATCH_COUNT, "stat batch count");
        in_range(config->stat.collect_interval, MIN_STAT_INTERVAL_MS, MAX_STAT_INTERVAL_MS,
                 defaults::STAT_INTERVAL_MS, "stat collect interval");

        // COUNTING is accepted as an alias and canonicalised here — the rest of the
        // agent only ever compares against COUNTER/PERCENT. Trimmed first, like
        // UidVersion and Collector.Grpc.Compression, so a stray space from a
        // shell or a template cannot turn PERCENT into the COUNTER fallback. An
        // unrecognised value falls back to the default.
        absl::StripAsciiWhitespace(&config->sampling.type);
        if (absl::EqualsIgnoreCase(config->sampling.type, COUNTING_SAMPLING)) {
            config->sampling.type = std::string(COUNTER_SAMPLING);
        } else if (!absl::EqualsIgnoreCase(config->sampling.type, COUNTER_SAMPLING) &&
                   !absl::EqualsIgnoreCase(config->sampling.type, PERCENT_SAMPLING)) {
            LOG_WARN("sampling type '{}' is unknown, using default: {}",
                     config->sampling.type, COUNTER_SAMPLING);
            config->sampling.type = std::string(COUNTER_SAMPLING);
        }

        at_least(config->sampling.counter_rate, 0, 0, "sampling counter rate");
        // Three outcomes: <= 0 never samples, >= 100 always samples, and
        // everything between runs the percent sampler on the truncated rate.
        // Nothing is raised to a minimum here: PercentSampler's truncation is
        // the first branch, and isSampled()'s `rate_ <= 0` /
        // `rate_ >= MAX_PERCENT_RATE` guards are the other two.
        //
        // Log level differs by intent. A rate of 0 or below is a deliberate
        // "off" switch, so it is INFO, not a warning about a mistake. A
        // positive rate below 0.01 is different: the operator asked for
        // sampling and truncation silently gives them none, so that one keeps
        // the warning.
        if (!std::isfinite(config->sampling.percent_rate)) {
            // NaN passes every ordered comparison below and inf would clamp
            // to the maximum silently; both are operator mistakes, not rates.
            LOG_WARN("sampling percent rate {} is not a finite number, disabling percent sampling",
                     config->sampling.percent_rate);
            config->sampling.percent_rate = 0.0;
        } else if (config->sampling.percent_rate < 0.0) {
            LOG_INFO("sampling percent rate {} is not positive, disabling percent sampling",
                     config->sampling.percent_rate);
            config->sampling.percent_rate = 0.0;
        } else if (config->sampling.percent_rate == 0.0) {
            LOG_INFO("sampling percent rate is 0, percent sampling is disabled");
        } else if (config->sampling.percent_rate < MIN_SAMPLING_PERCENT_RATE) {
            LOG_WARN("sampling percent rate {} is below {} and truncates to 0, "
                     "so no new transaction will be sampled",
                     config->sampling.percent_rate, MIN_SAMPLING_PERCENT_RATE);
        } else if (config->sampling.percent_rate > MAX_SAMPLING_PERCENT_RATE) {
            LOG_WARN("sampling percent rate {} exceeds maximum, clamping to: {}",
                     config->sampling.percent_rate, MAX_SAMPLING_PERCENT_RATE);
            config->sampling.percent_rate = MAX_SAMPLING_PERCENT_RATE;
        }
        at_least(config->sampling.new_throughput, 0, 0, "sampling new throughput");
        at_least(config->sampling.cont_throughput, 0, 0, "sampling continue throughput");

        in_range<size_t>(config->span.queue_size, MIN_SPAN_QUEUE_SIZE, MAX_SPAN_QUEUE_SIZE,
                         defaults::SPAN_QUEUE_SIZE, "span queue size");
        if (config->span.max_event_depth == UNLIMITED_SIZE) {
            config->span.max_event_depth = MAX_SPAN_EVENT_DEPTH;
        } else {
            clamp_min(config->span.max_event_depth, MIN_SPAN_EVENT_DEPTH, "span max event depth");
        }
        if (config->span.max_event_sequence == UNLIMITED_SIZE) {
            config->span.max_event_sequence = MAX_SPAN_EVENT_SEQUENCE;
        } else {
            clamp_min(config->span.max_event_sequence, MIN_SPAN_EVENT_SEQUENCE, "span max event sequence");
        }
        at_least(config->span.event_chunk_size, 1, defaults::SPAN_EVENT_CHUNK_SIZE, "span event chunk size");
        // Resolve the two category lists into the mask SpanImpl::markSpanError
        // consults. Safe to do here rather than after retainNonReloadableFrom()
        // below: both source keys are RELOAD, so that pass never rewrites them.
        config->span.error_mark_mask = error_mark_mask(config->span.error_mark,
                                                       config->span.error_mark_exclude);

        // At least one backup: 0 would read as either "keep none" or "keep
        // all" depending on which agent the reader knows, and neither is worth
        // the ambiguity when rotation with no backup is just MaxFileSize with
        // the history thrown away.
        at_least(config->log.max_backups, 1, defaults::LOG_MAX_BACKUPS, "log max backups");

        at_least(config->collector.span_batch.size, 1, defaults::SPAN_BATCH_SIZE, "span batch size");
        at_least(config->collector.span_batch.flush_interval_ms, 1,
                 defaults::SPAN_BATCH_FLUSH_INTERVAL_MS, "span batch flush interval");
        at_least(config->collector.span_batch.collect_deadline_ms, 0,
                 defaults::SPAN_BATCH_COLLECT_DEADLINE_MS, "span batch collect deadline");
        at_least(config->collector.span_batch.max_concurrent_requests, 1,
                 defaults::SPAN_BATCH_MAX_CONCURRENT_REQUESTS, "span batch max concurrent requests");
        at_least(config->collector.agent_info.refresh_interval_ms, 1,
                 defaults::AGENT_INFO_REFRESH_INTERVAL_MS, "agent info refresh interval");
        at_least(config->collector.agent_info.send_retry_interval_ms, 1,
                 defaults::AGENT_INFO_SEND_RETRY_INTERVAL_MS, "agent info send retry interval");
        at_least(config->collector.agent_info.max_try_per_attempt, 1,
                 defaults::AGENT_INFO_MAX_TRY_PER_ATTEMPT, "agent info max try per attempt");

        at_least(config->callstack_trace_new_throughput, 0,
                 defaults::CALLSTACK_TRACE_NEW_THROUGHPUT, "callstack trace new throughput");

        at_least(config->sql.max_bind_args_size, 0, 0, "sql max bind args size");
        // A negative count means "off", not "use the default": restoring 100
        // would turn counting back on for an operator who asked to disable it.
        at_least(config->sql.error_count, 0, 0, "sql error count");
        // 0 or a negative would cast to an empty or absurd size_t at the use
        // site (AgentImpl's ctor); see MAX_SQL_CACHE_SIZE for the upper bound.
        in_range(config->sql.cache_size, MIN_SQL_CACHE_SIZE, MAX_SQL_CACHE_SIZE,
                 defaults::SQL_CACHE_SIZE, "sql cache size");
        // UNLIMITED_SIZE (-1) is the only valid negative: anything below it
        // would cast to a huge size_t at the use site (AgentImpl's ctor) and
        // silently disable the bypass.
        at_least(config->sql.cache_length_limit, UNLIMITED_SIZE,
                 defaults::SQL_CACHE_LENGTH_LIMIT, "sql cache length limit");
        // 0 already spells "never expire" (see AgentImpl's ctor), so a
        // negative carries no extra meaning and is a typo — reset it rather
        // than silently disabling the re-publication it was meant to tune.
        at_least(config->sql.cache_expire_hours, 0,
                 defaults::SQL_CACHE_EXPIRE_HOURS, "sql cache expire hours");

        // A negative limit would cast to a huge size_t at the use site
        // (UrlStatSnapshot::add), disabling the cap and letting the URL map grow
        // unbounded with cardinality, and an unbounded positive one does the
        // same in effect. Reject both. Likewise a negative queue size would
        // wrap into a huge size_t, so the range check rejects it too.
        in_range(config->http.url_stat.limit, 0, MAX_URL_STAT_LIMIT, defaults::HTTP_URL_STAT_LIMIT,
                 "http url stat limit");
        in_range<size_t>(config->http.url_stat.queue_size, MIN_URL_STAT_QUEUE_SIZE, MAX_URL_STAT_QUEUE_SIZE,
                         defaults::HTTP_URL_STAT_QUEUE_SIZE, "http url stat queue size");

        auto& channel = config->collector.grpc.channel;
        at_least(channel.keepalive_time_ms, 0, defaults::GRPC_KEEPALIVE_TIME_MS, "grpc keepalive time");
        at_least(channel.keepalive_timeout_ms, 0, defaults::GRPC_KEEPALIVE_TIMEOUT_MS, "grpc keepalive timeout");
        at_least(channel.max_send_message_size, UNLIMITED_SIZE,
                 defaults::GRPC_MAX_MESSAGE_SIZE, "grpc max send message size");
        at_least(channel.max_receive_message_size, UNLIMITED_SIZE,
                 defaults::GRPC_MAX_MESSAGE_SIZE, "grpc max receive message size");
        in_range(channel.sender_queue_size, MIN_GRPC_QUEUE_SIZE, MAX_GRPC_QUEUE_SIZE,
                 defaults::GRPC_SENDER_QUEUE_SIZE, "grpc sender queue size");
        // 0 disables; a negative value means the same thing, normalized so
        // the effective value shows in the config dump. No lower bound: any
        // positive age is honored (tests run rotation in milliseconds).
        at_least(channel.channel_max_age_ms, 0, defaults::GRPC_CHANNEL_MAX_AGE_MS, "grpc channel max age");
        at_least(channel.stream_max_age_ms, 0, defaults::GRPC_STREAM_MAX_AGE_MS, "grpc stream max age");
        // 0 disables, negative normalizes to 0. gRPC's documented minimum for
        // GRPC_ARG_CLIENT_IDLE_TIMEOUT_MS is 1s, so a positive value below it
        // is raised rather than handed to gRPC.
        at_least(channel.idle_timeout_ms, 0, defaults::GRPC_IDLE_TIMEOUT_MS, "grpc idle timeout");
        if (channel.idle_timeout_ms > 0) {
            clamp_min(channel.idle_timeout_ms, MIN_GRPC_IDLE_TIMEOUT_MS, "grpc idle timeout");
        }
        // "gzip" or "none", read as the Java agent reads its
        // *.sender.compression keys (GrpcSenderCompression.fromValue):
        // case-insensitive and trimmed, so a stray space from a shell or a
        // template cannot turn "none" back into gzip, and a blank value is the
        // default. An unknown value falls back to the default with a warning:
        // compression is an optimization, not a reason to refuse to start.
        auto& compression = config->collector.grpc.compression;
        absl::StripAsciiWhitespace(&compression);
        absl::AsciiStrToLower(&compression);
        if (compression.empty()) {
            compression = defaults::GRPC_COMPRESSION;
        } else if (compression != "gzip" && compression != "none") {
            LOG_WARN("grpc compression '{}' is unknown, using default: {}",
                     compression, defaults::GRPC_COMPRESSION);
            compression = defaults::GRPC_COMPRESSION;
        }

        // Auto-detect only when the config was not seeded. On a watcher reload
        // the value is already seeded from the running config (env- or
        // file-sourced) at the top; re-running is_container_env() there would
        // clobber an env-set value that the file does not explicitly override.
        // is_container is reloadable and is NOT restored by
        // retainNonReloadableFrom(), so that clobber would otherwise persist
        // across the reload. A replacement resolves it like a first load.
        if (!seed_from_old && !is_container_set) {
            config->is_container = is_container_env();
        }

        // Refuse what StartAgent() would refuse, while nothing has been
        // retained or applied yet.
        if (replace) {
            if (auto error = config->validationError(); !error.empty()) {
                return fail(ConfigReloadResult::Status::kInvalidConfig, std::move(error));
            }
        }

        if (old) {
            // Finalize the reload config: non-reloadable fields cannot change
            // on a live agent, so retain the running values (with a warning on
            // any attempted change), then reconfigure the logger for the log
            // settings that actually changed. The "config:" line below already
            // goes to the new sink/level and shows the final merged config.
            auto discarded = config->retainNonReloadableFrom(old);
            if (replace) {
                replace->restart_required = std::move(discarded);
            }
            apply_log_config(*config, old.get());
        }

        LOG_INFO("config: {}", "\n" + to_config_string(*config));
        return config;
    }

    // Reached from the public StartAgent() entry point, so a parsing problem
    // must never escape into the host: yaml errors degrade to defaults and the
    // function-level handler below is the last-resort backstop. See the
    // contract in config.h for `old` and the finality of the result.
    std::shared_ptr<Config> make_config(const AgentOptions& options,
                                        const std::shared_ptr<const Config>& old) try {
        return build_config(options, old, nullptr);
    } catch (const std::exception& e) {
        try { LOG_ERROR("make config exception = {}", e.what()); } catch (...) {}
        return nullptr;
    } catch (...) {
        try { LOG_ERROR("make config unknown exception"); } catch (...) {}
        return nullptr;
    }

    // Reached from the public ReloadAgentConfig() entry point: an exception is
    // reported as kError, never thrown into the host.
    std::shared_ptr<Config> make_reload_config(const AgentOptions& options,
                                               const std::shared_ptr<const Config>& old,
                                               ConfigReloadResult& result) try {
        if (!old) {
            result.status = ConfigReloadResult::Status::kError;
            result.message = "no running config to reload";
            return nullptr;
        }
        return build_config(options, old, &result);
    } catch (const std::exception& e) {
        result.status = ConfigReloadResult::Status::kError;
        result.restart_required.clear();
        try { result.message = absl::StrCat("make config exception = ", e.what()); } catch (...) {}
        return nullptr;
    } catch (...) {
        result.status = ConfigReloadResult::Status::kError;
        result.restart_required.clear();
        try { result.message = "make config unknown exception"; } catch (...) {}
        return nullptr;
    }

    std::string to_config_string(const Config& config) {
        // Built as a node tree rather than emitted directly: yaml-cpp keeps map
        // entries in insertion order, so the table order still defines the
        // document structure, and nested maps are created by subscripting the
        // dotted path instead of tracking an open-map stack by hand.
        YAML::Node root(YAML::NodeType::Map);

        for (const auto& f : kConfigFields) {
            // ServiceName/ApiKey are v4-only inputs.
            if ((f.path == "ServiceName" || f.path == "ApiKey") && !config.is_v4()) {
                continue;
            }

            YAML::Node value;
            if (f.path == "AgentName" && config.agent_name_ == default_agent_name()) {
                // AgentId is runtime-generated state, not a configuration
                // input, and is never serialized. A defaulted AgentName
                // (<hostname>-<pid>) serializes as empty so loading this YAML
                // in a new process falls back to that process's own name
                // instead of pinning the previous process's pid as a label.
                value = std::string();
            } else if (f.path == "ApiKey") {
                // ApiKey is intentionally masked and never serialized in plaintext.
                value = std::string(config.api_key_.empty() ? "" : "****");
            } else {
                std::visit([&](auto ref) { value = ref(config); }, f.ref);
            }

            // reset() rebinds this handle to the child; plain assignment would
            // write the child's content into the parent instead.
            const std::vector<std::string_view> segs = absl::StrSplit(f.path, '.');
            YAML::Node node(root);
            for (size_t i = 0; i + 1 < segs.size(); ++i) {
                node.reset(node[std::string(segs[i])]);
            }
            node[std::string(segs.back())] = value;
        }

        return YAML::Dump(root);
    }

    bool Config::check() const {
        const auto error = validationError();
        if (!error.empty()) {
            LOG_ERROR("agent not started: {}", error);
            return false;
        }
        return true;
    }

    std::string Config::validationError() const {
        if (collector.host.empty()) {
            return "Collector.Host is required";
        }
        if (app_name_.empty()) {
            return "ApplicationName is required";
        }
        // Identity fields (agent_id_/agent_name_/app_name_ and, for v4,
        // service_name_) are validated and length-checked per uid version
        // by make_config()'s resolve_object_name() — version-aware (e.g. the v1 vs
        // v3 applicationName limit) in a way check() cannot reproduce here. A failed
        // resolution sets identity_resolved_ = false and aborts startup.
        if (!identity_resolved_) {
            return "agent identity resolution failed (invalid ApplicationName or ServiceName)";
        }
        return {};
    }

    // The reload policy is the table's `reloadable` column. The runtime
    // identity fields (agent_id_, object_name_version_, identity_resolved_)
    // are not configuration inputs, so they sit outside the table but are
    // pinned alongside the FIXED fields here.
    bool Config::isReloadable(const std::shared_ptr<const Config>& old) const {
        if (!old) return true;
        for (const auto& f : kConfigFields) {
            if (f.reloadable) {
                continue;
            }
            if (!std::visit([&](auto ref) { return ref(*this) == ref(*old); }, f.ref)) {
                return false;
            }
        }
        return agent_id_ == old->agent_id_ && object_name_version_ == old->object_name_version_;
    }

    std::vector<std::string> Config::retainNonReloadableFrom(const std::shared_ptr<const Config>& old) {
        std::vector<std::string> changed;
        if (!old) {
            return changed;
        }

        // A differing non-reloadable field means the incoming config tried to
        // change it. We cannot honor that on a live agent, so name it and
        // overwrite it with the running value. The identity pair below sits
        // outside the table (see isReloadable()) and is named as a whole.
        for (const auto& f : kConfigFields) {
            if (f.reloadable) {
                continue;
            }
            std::visit([&](auto ref) {
                if (!(ref(*this) == ref(*old))) {
                    changed.emplace_back(f.path);
                    mut(ref(*this)) = ref(*old);
                }
            }, f.ref);
        }
        if (!changed.empty() || agent_id_ != old->agent_id_ ||
            object_name_version_ != old->object_name_version_) {
            LOG_WARN("non-reloadable config fields changed at runtime: {}; retaining the "
                     "existing values and reloading the rest (a restart applies them)",
                     changed.empty() ? std::string("agent identity") : absl::StrJoin(changed, ", "));
        }

        agent_id_ = old->agent_id_;
        object_name_version_ = old->object_name_version_;
        // Identity was resolved for the running agent; keep that outcome so a
        // reload whose new identity failed resolution still passes check().
        identity_resolved_ = old->identity_resolved_;
        return changed;
    }
}
