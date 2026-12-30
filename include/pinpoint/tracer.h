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

#ifndef PINPOINT_TRACER_H
#define PINPOINT_TRACER_H

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace pinpoint {

    /// @brief Fixed-size binary UID for a normalized SQL statement
    /// (128-bit MurmurHash3 output). Trivially copyable — no heap allocation.
    using SqlUid = std::array<unsigned char, 16>;

    /// @brief Scalar value accepted as a SQL bind argument.
    ///
    /// String views are consumed during SetSqlQuery and need only remain valid
    /// for the duration of that call. nullptr is recorded as "null" and bool
    /// values are recorded as "true" or "false".
    using SqlBindValue = std::variant<
        std::nullptr_t,
        std::string_view,
        bool,
        int32_t,
        uint32_t,
        int64_t,
        uint64_t,
        float,
        double>;

    /// @brief HTTP header names used to propagate Pinpoint trace context.
    inline constexpr std::string_view HEADER_TRACE_ID = "Pinpoint-TraceID";
    inline constexpr std::string_view HEADER_SPAN_ID = "Pinpoint-SpanID";
    inline constexpr std::string_view HEADER_PARENT_SPAN_ID = "Pinpoint-pSpanID";
    inline constexpr std::string_view HEADER_SAMPLED = "Pinpoint-Sampled";
    inline constexpr std::string_view HEADER_FLAG = "Pinpoint-Flags";
    inline constexpr std::string_view HEADER_PARENT_APP_NAME = "Pinpoint-pAppName";
    inline constexpr std::string_view HEADER_PARENT_APP_TYPE = "Pinpoint-pAppType";
    inline constexpr std::string_view HEADER_PARENT_APP_NAMESPACE = "Pinpoint-pAppNamespace";
    inline constexpr std::string_view HEADER_PARENT_SERVICE_NAME = "Pinpoint-pServiceName";
    inline constexpr std::string_view HEADER_HOST = "Pinpoint-Host";

    constexpr int32_t ANNOTATION_API = 12;
    constexpr int32_t ANNOTATION_SQL_ID = 20;
    constexpr int32_t ANNOTATION_SQL_UID = 25;
    constexpr int32_t ANNOTATION_EXCEPTION_ID = -52;
    constexpr int32_t ANNOTATION_HTTP_URL = 40;
    constexpr int32_t ANNOTATION_HTTP_PARAM = 41;
    constexpr int32_t ANNOTATION_HTTP_STATUS_CODE = 46;
    constexpr int32_t ANNOTATION_HTTP_COOKIE = 45;
    constexpr int32_t ANNOTATION_HTTP_REQUEST_HEADER = 47;
    constexpr int32_t ANNOTATION_HTTP_RESPONSE_HEADER = 55;
    constexpr int32_t ANNOTATION_HTTP_PROXY_HEADER = 300;

    constexpr int32_t APP_TYPE_CPP = 1300;
    constexpr int32_t SERVICE_TYPE_CPP = APP_TYPE_CPP;
    constexpr int32_t SERVICE_TYPE_CPP_FUNC = 1301;
    constexpr int32_t SERVICE_TYPE_CPP_HTTP_CLIENT = 9800;
    constexpr int32_t SERVICE_TYPE_ASYNC = 100;

    constexpr int32_t SERVICE_TYPE_MYSQL_QUERY = 2101;
    constexpr int32_t SERVICE_TYPE_MSSQL_QUERY = 2201;
    constexpr int32_t SERVICE_TYPE_ORACLE_QUERY = 2301;
    constexpr int32_t SERVICE_TYPE_PGSQL_QUERY = 2501;
    constexpr int32_t SERVICE_TYPE_CASSANDRA_QUERY = 2601;
    constexpr int32_t SERVICE_TYPE_MONGODB_QUERY = 2651;

    constexpr int32_t SERVICE_TYPE_MEMCACHED = 8050;
    constexpr int32_t SERVICE_TYPE_REDIS = 8203;
    constexpr int32_t SERVICE_TYPE_KAFKA = 8660;
    constexpr int32_t SERVICE_TYPE_HBASE = 8800;

    constexpr int32_t SERVICE_TYPE_GRPC_CLIENT = 9160;
    constexpr int32_t SERVICE_TYPE_GRPC_SERVER = 1130;

    constexpr int32_t API_TYPE_DEFAULT = 0;
    constexpr int32_t API_TYPE_WEB_REQUEST = 100;
    constexpr int32_t API_TYPE_INVOCATION = 200;

    constexpr int32_t NONE_ASYNC_ID = 0;

    /// @brief Read-only accessor for inbound propagation carriers.
    class TraceContextReader {
    public:
        virtual ~TraceContextReader() = default;
        /**
         * @brief Reads a key value from the propagation carrier.
         *
         * Returning a view lets implementations avoid a per-lookup value copy;
         * for example, a reader can point into its backing header map.
         *
         * @param key Header name or key to look up. Built-in HTTP headers are
         *        queried with mixed-case constants ("Pinpoint-TraceID",
         *        "X-Forwarded-For", ...); configured recorded-header names are
         *        passed through as configured. HTTP field names are
         *        case-insensitive and HTTP/2/3 deliver them lowercase, so an
         *        HTTP-backed implementation MUST match case-insensitively.
         *        Only non-HTTP carriers with genuinely case-sensitive keys
         *        should use exact matching.
         * @return View of the value if present. The view must remain valid
         *         until the next call on the same reader or until the reader
         *         is destroyed, whichever comes first. Implementations that
         *         build the value on the fly must keep the backing storage
         *         alive accordingly (e.g. in a member buffer).
         */
        virtual std::optional<std::string_view> Get(std::string_view key) const = 0;
    };

    /// @brief Write-only accessor for outbound propagation carriers.
    class TraceContextWriter {
    public:
        virtual ~TraceContextWriter() = default;
        /**
         * @brief Writes a key/value pair into the propagation carrier.
         *
         * @warning @p key and @p value are borrowed views that remain valid only
         *          for the duration of this call. Implementations must consume or
         *          copy their contents before returning and must not retain the
         *          views or pointers into their backing storage.
         *
         * @param key Case-insensitive header name or key.
         * @param value Value to set.
         */
        virtual void Set(std::string_view key, std::string_view value) = 0;
    };

    /// @brief Enumerates logical header groups that can be recorded on spans.
    enum HeaderType {
        HTTP_REQUEST = 0, HTTP_RESPONSE, HTTP_COOKIE
    };

    /// @brief Interface used to iterate through headers without exposing container details.
    class HeaderReader : public TraceContextReader {
    public:
        virtual ~HeaderReader() override = default;
        /// @brief See TraceContextReader::Get for the returned view's lifetime.
        virtual std::optional<std::string_view> Get(std::string_view key) const override = 0;
        /// @brief Iterates all headers; return false from @p callback to stop early.
        virtual void ForEach(std::function<bool(std::string_view key, std::string_view val)> callback) const = 0;
    };

    /// @brief Carrier that both reads and writes, for an in-place header map.
    ///        Each method keeps the contract of the base it overrides.
    class HeaderReaderWriter : public HeaderReader, public TraceContextWriter {
    public:
        virtual ~HeaderReaderWriter() override = default;
        virtual std::optional<std::string_view> Get(std::string_view key) const override = 0;
        virtual void ForEach(std::function<bool(std::string_view key, std::string_view val)> callback) const override = 0;
        virtual void Set(std::string_view key, std::string_view value) override = 0;
    };

    /// @brief Interface used to enumerate the frames stored inside a call stack.
    class CallStackReader {
    public:
        virtual ~CallStackReader() = default;
        /// @brief Invokes @p callback with module, function, file and line for
        ///        each frame in the call stack.
        virtual void ForEach(std::function<void(std::string_view module, std::string_view function, std::string_view file, int line)> callback) const = 0;
    };

    /// @brief One pre-collected call stack frame for the frame-list SetError
    ///        overload. The views are consumed during that call and copied
    ///        only when the event is recording.
    struct CallStackFrame {
        std::string_view module;
        std::string_view function;
        std::string_view file;
        int line;
    };

    /// @brief One cause in an exception chain for the chained SetError
    ///        overload: the same (name, message, frames) as a call-stack
    ///        SetError, consumed during that call.
    struct ExceptionChainEntry {
        std::string_view name;
        std::string_view message;
        std::vector<CallStackFrame> frames;
    };
    
    class SpanImpl;
    class Span;
    using SpanPtr = std::shared_ptr<Span>;

    /// @brief Interface describing a span event recorded within a span.
    class SpanEvent {
    public:
        virtual ~SpanEvent() = default;

        /// @brief Sets the service type for the span event.
        virtual void SetServiceType(int32_t type) = 0;
        /// @brief Replaces the operation given to NewSpanEvent(); the last
        /// call wins. Interned like that operation, so keep it
        /// low-cardinality (see doc/api_contracts.md section 8). An empty
        /// name is ignored.
        virtual void SetOperationName(std::string_view operation) = 0;
        /// @brief Records the event's start timestamp.
        virtual void SetStartTime(std::chrono::system_clock::time_point start_time) = 0;
        /// @brief Records the destination identifier (for RPCs).
        virtual void SetDestination(std::string_view dest) = 0;
        /// @brief Records the remote endpoint.
        virtual void SetEndPoint(std::string_view end_point) = 0;
        /// @brief Stores an error message.
        virtual void SetError(std::string_view error_message) = 0;
        /// @brief Stores a named error message.
        virtual void SetError(std::string_view error_name, std::string_view error_message) = 0;
        /// @brief Stores an error message along with call stack details.
        virtual void SetError(std::string_view error_name, std::string_view error_message, CallStackReader& reader) = 0;
        /// @brief Stores an error message along with a pre-collected call
        ///        stack (innermost-last, the order a reader would emit).
        virtual void SetError(std::string_view error_name, std::string_view error_message,
                              const std::vector<CallStackFrame>& frames) = 0;
        /// @brief Stores an error with its pre-collected call stack and the
        ///        chain of causes behind it, outermost first. All entries share
        ///        one exception id with depth 0, 1, 2, ... so the UI shows the
        ///        root cause. The default drops the causes, keeping third-party
        ///        SpanEvent implementations source compatible.
        virtual void SetError(std::string_view error_name, std::string_view error_message,
                              const std::vector<CallStackFrame>& frames,
                              const std::vector<ExceptionChainEntry>& causes) {
            SetError(error_name, error_message, frames);
        }
        /// @brief Like the chained SetError, but never marks the transaction
        ///        failed: for an exception the caller has already matched
        ///        against an ignore rule the agent cannot evaluate itself
        ///        (subclass or cause matching). The default records it as an
        ///        ordinary error.
        virtual void SetIgnoredError(std::string_view error_name, std::string_view error_message,
                                     const std::vector<CallStackFrame>& frames,
                                     const std::vector<ExceptionChainEntry>& causes) {
            SetError(error_name, error_message, frames, causes);
        }
        /// @brief Records a SQL query and its bound parameters, joined with
        ///        ", " up to the configured bind-value size limit.
        virtual void SetSqlQuery(std::string_view sql_query,
                                 const std::vector<SqlBindValue>& bind_args) = 0;
        /// @brief Records HTTP headers into the event.
        virtual void RecordHeader(HeaderType which, HeaderReader& reader) = 0;
        /// @brief Injects the trace context for the outbound call represented
        ///        by this span event into an outbound carrier.
        virtual void InjectContext(TraceContextWriter& writer) = 0;
        /// @brief Records the child span id propagated downstream as the
        ///        Pinpoint-SpanID header, for callers that build the outbound
        ///        propagation headers themselves instead of using
        ///        InjectContext (which generates and records one internally).
        virtual void SetNextSpanId(int64_t next_span_id) = 0;

        /// @brief Records a 32-bit integer annotation on this span event.
        virtual void SetAnnotation(int32_t key, int32_t value) = 0;
        /// @brief Records a 64-bit integer annotation on this span event.
        virtual void SetAnnotation(int32_t key, int64_t value) = 0;
        /// @brief Records a string annotation. The view is consumed during
        ///        this call and is copied only when the event is recording.
        virtual void SetAnnotation(int32_t key, std::string_view value) = 0;
        /// @brief Records a string-string annotation. Both views are consumed
        ///        during this call and copied only when the event is recording.
        virtual void SetAnnotation(int32_t key,
                                   std::string_view value1,
                                   std::string_view value2) = 0;
        /// @brief Finalizes this span event through its parent span.
        ///        Guarded against duplicate calls: ending an already-ended
        ///        event is a warning no-op, like Span::EndSpan.
        virtual void EndEvent() = 0;

        /// @brief Internal: the recording span this event belongs to, or
        ///        nullptr for every other implementation (noop, third-party)
        ///        and once the span is gone. Same contract as
        ///        Span::recordingSpanImpl(); never override outside the agent.
        virtual SpanImpl* recordingSpanImpl() noexcept { return nullptr; }
    };

    /// @brief Non-owning span-event pointer.
    ///
    /// Span events are owned by their parent span. Ending an event retains its
    /// storage so a duplicate EndEvent() can be a warning no-op while the parent
    /// span remains alive, but this pointer does not extend that lifetime. Do not
    /// retain it for work that can outlive the span. It also inherits the span's
    /// single-thread contract: concurrent use, including ending it from another
    /// thread, is unsupported and can race with event mutation or span teardown.
    using SpanEventPtr = SpanEvent*;

    /// @brief Final resolved configuration captured by one span at creation.
    ///
    /// Binding layers that manage propagation, header annotations or event
    /// positions outside this library use this snapshot instead of re-parsing
    /// the agent's input configuration. Header arrays are indexed by
    /// HeaderType (HTTP_REQUEST / HTTP_RESPONSE / HTTP_COOKIE).
    struct SpanConfigSnapshot {
        std::string application_name;
        int32_t application_type = APP_TYPE_CPP;
        std::string service_name;
        /// Resolved Span.MaxEventDepth. A binding layer computing event
        /// positions itself must remember that the allowance is
        /// max_event_depth + 1 nesting levels: the limit is compared against
        /// the events already on the stack.
        int32_t max_event_depth = 0;
        /// Resolved Span.MaxEventSequence, and here the count is exact:
        /// max_event_sequence events are recorded per span.
        int32_t max_event_sequence = 0;
        std::array<std::vector<std::string>, 3> http_server_headers;
        std::array<std::vector<std::string>, 3> http_client_headers;
        /// Resolved Sql.TraceBindValue. A binding layer that formats bind
        /// arguments itself needs this: the agent gates its own bind-value
        /// formatting on the same setting, so without it the binding would have
        /// to guess, and passing values it should not have collected is a
        /// privacy leak rather than a cosmetic mismatch.
        ///
        /// Defaults to false, unlike Config::sql::trace_bind_value, which
        /// defaults to true: a default-constructed snapshot means "no resolved
        /// config" (see revision), and for a capture flag the no-information
        /// answer has to be "do not capture".
        bool sql_trace_bind_value = false;
        /// Config generation this snapshot was built from: 1 for the initial
        /// load, incremented by each config-file hot reload and each applied
        /// ReloadAgentConfig(). 0 means the
        /// snapshot carries no resolved config (default-constructed). Binding
        /// layers cache the agent snapshot and compare this against
        /// Span::GetConfigRevision() to refresh only when a reload happened.
        int64_t revision = 0;
        /// Resolved user proxy header names for this config generation.
        std::vector<std::string> http_server_proxy_user_header_names;
        /// Resolved EnableCallstackTrace. Defaults off because a
        /// default-constructed snapshot carries no resolved configuration and
        /// binding layers must not capture stack frames on incomplete data.
        bool enable_callstack_trace = false;
        /// Resolved Http.Client.RecordUrlQuery: false strips the URL at its
        /// first '?' before recording ANNOTATION_HTTP_URL.
        bool http_client_record_url_query = false;
        /// Resolved Http.Server.RecordRequestParam: true records the query
        /// string as ANNOTATION_HTTP_PARAM (see helper::FormatRequestParams).
        bool http_server_record_request_param = false;
        /// Resolved Http.Server.RealIpHeader: the ordered headers the client
        /// address is resolved from; empty trusts none.
        std::vector<std::string> http_server_real_ip_header;
        /// Resolved Http.Server.RealIpEmptyValue: a header value equal to this
        /// (case-insensitive) is skipped.
        std::string http_server_real_ip_empty_value;
        /// Resolved ClusterNamespace; empty when unset. A binding layer that
        /// builds outbound headers itself sends it as Pinpoint-pAppNamespace
        /// only when non-empty, as InjectContext() does: a receiver with a
        /// namespace reads an empty one as a mismatch and restarts the trace.
        std::string cluster_namespace;
    };

    /**
     * @brief Interface implemented by concrete spans managed by the Pinpoint agent.
     *
     * @warning Thread-safety contract: a single `Span` instance is NOT safe for
     *          concurrent use. All methods on one span — including those of the
     *          `SpanEvent`s it hands out — must be called from a single thread
     *          for the lifetime of that span. Sharing one `SpanPtr` across
     *          threads and calling into it concurrently is undefined behaviour
     *          and can crash the process (use-after-free of span events,
     *          heap corruption of the internal string/annotation/exception
     *          buffers), independent of any data-consistency concerns.
     *
     *          To trace work that runs on another thread, do NOT share this span.
     *          Instead call NewAsyncSpan() on the owning thread to obtain a
     *          separate child span, then use that child exclusively on the other
     *          thread. Each span instance thus remains single-threaded.
     */
    class Span {
    public:
        virtual ~Span() = default;

        /// @brief Creates a new span event using the default service type.
        virtual SpanEventPtr NewSpanEvent(std::string_view operation) = 0;
        /// @brief Creates a new span event using the specified service type.
        virtual SpanEventPtr NewSpanEvent(std::string_view operation, int32_t service_type) = 0;
        /// @brief Returns the active (top-of-stack) span event, or a shared
        /// no-op event (never null) when the span is finished or has no
        /// active event.
        virtual SpanEventPtr GetSpanEvent() = 0;
        /// @brief Finalizes the span and submits its recorded data for
        ///        asynchronous delivery. Span events are finalized individually
        ///        via SpanEvent::EndEvent on the event handle.
        virtual void EndSpan() = 0;
        /// @brief Creates an asynchronous child span for background work.
        ///
        /// Use this to continue the trace on another thread without sharing the
        /// parent span. Call it on the thread that owns this span; the returned
        /// child is a distinct instance that the other thread then uses
        /// exclusively. See the Span thread-safety contract above.
        ///
        /// The child of an unsampled span is unsampled too, from both
        /// overloads: it records nothing, but its events still write
        /// `Pinpoint-Sampled: s0` on InjectContext, so keep injecting on its
        /// outbound calls (doc/api_contracts.md section 11).
        virtual SpanPtr NewAsyncSpan(std::string_view async_operation) = 0;
        /// @brief Creates an asynchronous child span linked by caller-supplied
        ///        async ids, for wrappers that manage span events outside this
        ///        library (see RecordSpanEvent).
        ///
        /// The single-argument overload reads the async link from this span's
        /// active native span event; a wrapper that records its events itself
        /// has none, so it assigns `async_id` to its own parent event (flushed
        /// later with that event) and passes the per-event `async_sequence`
        /// here instead.
        ///
        /// Unlike the single-argument overload, this one does not enforce
        /// the owner-thread contract: the calling binding is expected to
        /// serialize access to the span itself.
        virtual SpanPtr NewAsyncSpan(std::string_view async_operation,
                                     int32_t async_id, int32_t async_sequence) = 0;
        /// @brief Records one already-completed span event (batch replay).
        ///
        /// For wrappers that create, position and time their span events
        /// themselves and flush them in one batch at span end: sequence,
        /// depth and both timestamps (epoch milliseconds) come from the
        /// caller instead of this span's own counters and clock. The returned
        /// event is open so the caller can apply annotations and the other
        /// SpanEvent setters; it MUST be finalized with EndEvent() before the
        /// next RecordSpanEvent or EndSpan call. `async_id` marks an event
        /// that spawned async children (NONE_ASYNC_ID otherwise). Events
        /// beyond the configured max depth/sequence are dropped (a shared
        /// no-op event is returned). The owner-thread contract is not
        /// enforced here (see the three-argument NewAsyncSpan); the binding
        /// serializes access to the span itself.
        virtual SpanEventPtr RecordSpanEvent(std::string_view operation,
                                             int32_t service_type,
                                             int32_t sequence, int32_t depth,
                                             int64_t start_time_ms,
                                             int64_t end_time_ms,
                                             int32_t async_id) = 0;

        /// @brief Returns the distributed trace identifier for the span in its
        ///        wire form (`agentId^startTime^sequence`), or an empty string
        ///        when the span carries no trace (e.g. a noop/unsampled span).
        ///
        /// A 16-byte id (V2) has the form `<base64url 22 chars>^2^0`: its first
        /// field is not an agent id and its second is a version, not a time. A
        /// caller can send one whatever `TraceIdVersion` this agent uses.
        ///
        /// Subject to the span's single-thread contract like every other
        /// method: call it on the thread that uses the span and hand the
        /// returned string to other threads (a logger, a metrics tag). A call
        /// from another thread is reported as a contract violation.
        virtual std::string GetTraceId() = 0;
        /// @brief Returns the span identifier.
        virtual int64_t GetSpanId() = 0;
        /// @brief Indicates whether the span is sampled.
        virtual bool IsSampled() = 0;
        /// @brief Returns the final config generation captured by this span.
        ///
        /// The default keeps third-party Span implementations source-compatible;
        /// production sampled spans override it with their native snapshot.
        virtual SpanConfigSnapshot GetConfigSnapshot() const { return {}; }
        /// @brief Returns the revision of the config generation captured by
        ///        this span (SpanConfigSnapshot::revision) without building
        ///        the snapshot. Binding layers compare it against their cached
        ///        Agent::GetConfigSnapshot() revision on every span creation
        ///        and re-fetch the snapshot only when a reload bumped it. The
        ///        default (0, "no resolved config") keeps third-party Span
        ///        implementations source-compatible.
        virtual int64_t GetConfigRevision() const { return 0; }
        /// @brief Internal: the agent's own recording span, or nullptr for
        ///        every other implementation (noop, unsampled, third-party).
        ///        The agent's hot paths use this instead of RTTI to reach the
        ///        recording span; IsSampled() is a public predicate any Span
        ///        may answer true to, so it is not a safe downcast gate.
        ///        Never override this outside the agent.
        virtual SpanImpl* recordingSpanImpl() noexcept { return nullptr; }

        /// @brief Sets the span service type.
        virtual void SetServiceType(int32_t service_type) = 0;
        /// @brief Records the span start time.
        virtual void SetStartTime(std::chrono::system_clock::time_point start_time) = 0;
        /// @brief Records the remote address.
        virtual void SetRemoteAddress(std::string_view address) = 0;
        /// @brief Records the endpoint served by the span.
        virtual void SetEndPoint(std::string_view end_point) = 0;
        /// @brief Records the host of acceptor.
        virtual void SetAcceptorHost(std::string_view host) = 0;
        /// @brief Records an error message at the span level.
        virtual void SetError(std::string_view error_message) = 0;
        /// @brief Records a named error message at the span level.
        virtual void SetError(std::string_view error_name, std::string_view error_message) = 0;
        /// @brief Records a span-level error without marking the transaction
        ///        failed; see SpanEvent::SetIgnoredError.
        ///
        /// The default records it as an ordinary error, which keeps
        /// third-party Span implementations source compatible; the native
        /// spans override it.
        virtual void SetIgnoredError(std::string_view error_name, std::string_view error_message) {
            SetError(error_name, error_message);
        }
        /// @brief Applies an exception to the transaction error policy without
        ///        recording span/event error fields or exception metadata.
        ///
        /// Binding layers that discard profiling detail before reaching the
        /// native event API (for example, batched overflow placeholders) use
        /// this to preserve the verdict of DisabledSpanEvent::SetError. The
        /// default no-op keeps third-party Span implementations source
        /// compatible; recording and unsampled native spans override it.
        virtual void MarkError(std::string_view error_name,
                               std::string_view error_message) {}
        /// @brief Records the HTTP status code for the span.
        virtual void SetStatusCode(int status) = 0;
        /// @brief Records URL statistics for the span.
        ///
        /// The URL pattern is first-wins: once a non-empty pattern is
        /// recorded, later calls keep it and only refresh
        /// the method and status code. An empty pattern counts as "not yet
        /// recorded". Use ForceUrlStat() to replace a recorded pattern.
        virtual void SetUrlStat(std::string_view url_pattern, std::string_view method, int status_code) = 0;
        /// @brief Records URL statistics for the span, replacing any pattern
        ///        recorded before.
        ///
        /// For a host that has to correct an early, less precise guess with
        /// the route it eventually matched. The default forwards to
        /// SetUrlStat(), which keeps third-party Span implementations source
        /// compatible; the native spans override it.
        virtual void ForceUrlStat(std::string_view url_pattern, std::string_view method, int status_code) {
            SetUrlStat(url_pattern, method, status_code);
        }
        /// @brief Records the logging flag and injects the span context into a logger.
        virtual void SetLogging(TraceContextWriter& writer) = 0;
        /// @brief Records only the logging flag, marking the span as one whose
        ///        transaction id and span id were written to an application log.
        ///
        /// For hosts that inject the trace context (GetTraceId()/GetSpanId())
        /// into their logger themselves instead of through a
        /// TraceContextWriter — a language binding, or a logging framework
        /// with its own context carrier. The Pinpoint web UI lists a span's
        /// log lines only when this flag is set.
        virtual void SetLogging() = 0;
        /// @brief Records HTTP headers for the span.
        virtual void RecordHeader(HeaderType which, HeaderReader& reader) = 0;

        /// @brief Records a 32-bit integer annotation on the span.
        virtual void SetAnnotation(int32_t key, int32_t value) = 0;
        /// @brief Records a 64-bit integer annotation on the span.
        virtual void SetAnnotation(int32_t key, int64_t value) = 0;
        /// @brief Records a string annotation. The view is consumed during
        ///        this call and is copied only when the span is recording.
        virtual void SetAnnotation(int32_t key, std::string_view value) = 0;
        /// @brief Records a string-string annotation. Both views are consumed
        ///        during this call and copied only when the span is recording.
        virtual void SetAnnotation(int32_t key,
                                   std::string_view value1,
                                   std::string_view value2) = 0;
        /// @brief Records a composite long/int/int/byte/byte/string annotation
        ///        (the ANNOTATION_HTTP_PROXY_HEADER payload shape). The view is
        ///        consumed during this call and copied only when the span is
        ///        recording.
        virtual void SetAnnotation(int32_t key, int64_t long_value,
                                   int32_t int_value1, int32_t int_value2,
                                   int32_t byte_value1, int32_t byte_value2,
                                   std::string_view string_value) = 0;
    };

    /// @brief Interface exposed to application code for creating spans.
    class Agent {
    public:
        virtual ~Agent() = default;

        /// @brief Creates a new span for an outbound RPC/operation.
        virtual SpanPtr NewSpan(std::string_view operation, std::string_view rpc_point) = 0;
        /// @brief Creates a new span, extracting context from @p reader.
        virtual SpanPtr NewSpan(std::string_view operation, std::string_view rpc_point, TraceContextReader& reader) = 0;
        /// @brief Creates a new span, also recording the HTTP @p method.
        virtual SpanPtr NewSpan(std::string_view operation, std::string_view rpc_point, std::string_view method, TraceContextReader& reader) = 0;
        /// @brief Creates a new span, extracting context from a pre-extracted
        ///        map of Pinpoint propagation headers. Callers that already
        ///        dumped the Pinpoint-* headers (binding layers) pass them here
        ///        instead of implementing a TraceContextReader.
        ///        Keys are matched case-insensitively, as the
        ///        TraceContextReader contract requires of HTTP-backed readers:
        ///        the canonical names (e.g. HEADER_TRACE_ID), the lowercase
        ///        forms HTTP/2/3 deliver, and any other casing all work. The
        ///        canonical spelling is the fast path (an exact map lookup);
        ///        other spellings fall back to a linear scan of the map. A
        ///        non-empty map with no trace id under any spelling starts a
        ///        fresh transaction and logs a throttled warning.
        ///        @p method is the HTTP request method, needed for the
        ///        Http.Server.ExcludeMethod filter — that filter is skipped for
        ///        an empty method, which means "not HTTP" (messaging consumers,
        ///        gRPC) exactly as it does on the reader overload above.
        virtual SpanPtr NewSpan(std::string_view operation, std::string_view rpc_point,
                                std::string_view method,
                                const std::map<std::string, std::string>& pinpoint_headers) = 0;
        /// @brief Returns the agent's current resolved config snapshot.
        ///        Binding layers fetch it once after StartAgent() and again
        ///        whenever a created span reports a GetConfigRevision() newer
        ///        than the cached snapshot's revision. The default (an empty
        ///        snapshot with revision 0) keeps third-party Agent
        ///        implementations source-compatible.
        virtual SpanConfigSnapshot GetConfigSnapshot() const { return {}; }
        /// @brief Returns whether agent initialization succeeded and tracing is
        ///        enabled. Individual spans may still be rejected by sampling.
        ///        Always false for an agent handle inherited across fork() —
        ///        each process must obtain its own agent via StartAgent().
        ///        False until registration with the collector succeeds: see
        ///        StartAgent() for what is (not) recorded until then.
        virtual bool Enable() = 0;
        /// @brief Stops the agent and waits for its workers to finish. Pending
        ///        spans are submitted when a channel is available, but delivery
        ///        is not guaranteed.
        ///
        /// @warning Shutdown() is the ONLY path that delivers the tail of a
        /// run. The span worker sends whatever is still queued (its final
        /// flush) only while it exits, and it exits only when the agent is
        /// torn down; the ping stream that tells the collector the agent is
        /// alive is closed on the same path. A host that never tears the
        /// agent down therefore loses both:
        /// - every span still in the send queue is dropped, never sent — at
        ///   the default batching that is the last few hundred milliseconds
        ///   of traffic, more under a slow collector;
        /// - the collector is not told the agent stopped: it only finds out
        ///   if and when its own connection timeouts notice the dead ping
        ///   stream, so the Pinpoint UI keeps listing the agent as running
        ///   until then, with no end time of its own.
        /// Releasing the last AgentPtr (without Shutdown()) tears the agent
        /// down too, so it does flush. But when the process simply ends —
        /// main() returns without either, or exit() / a fatal signal ends it
        /// with the agent still installed — NEITHER happens: the library
        /// deliberately installs no exit hook or signal handler of its own
        /// (see AgentOptions::install_atexit_shutdown for the opt-in, and
        /// helper::ScopedAgent for a scope-bound alternative). Call
        /// Shutdown() before the process ends, on every exit path you
        /// control; signal handling stays the host's responsibility.
        ///
        /// The final flush sends only over a span channel that is already
        /// connected, so it stays inside the deadline below: a process that
        /// ends before its first span batch was ever sent (the channel is
        /// still idle) drops that tail with a WARN log line
        /// ("drop N remaining spans on shutdown: channel not ready").
        ///
        /// Bounded: Shutdown() returns within a 3-second deadline even if a
        /// worker is wedged in an RPC that ignores cancellation. Stragglers
        /// then keep draining on a background thread that holds the agent
        /// alive until they finish, so the final release of the object may
        /// happen after Shutdown() returns. Dropping the last AgentPtr
        /// without calling Shutdown() is bounded the same way — destruction
        /// is deferred until the workers finish (the object stays leaked if
        /// they never do) rather than blocking the release.
        ///
        /// Idempotent: a second call (from any thread) tears nothing down
        /// again, but it returns only once the first call's teardown has
        /// released the log sink, so the sink guarantee (see @ref LogSink)
        /// holds for every caller — say, a host thread shutting down an agent
        /// StartAgent() is replacing at the same time. Never call it from
        /// inside the log sink.
        ///
        /// Terminal for this instance: it can never be brought back online,
        /// Enable() stays false and NewSpan() only returns noop spans. When
        /// this is the global agent it is also removed from the singleton, so
        /// GlobalAgent() falls back to the noop agent until a new one is
        /// installed.
        ///
        /// To resume tracing in the same process, call StartAgent() again;
        /// GlobalAgent() then hands out the fresh agent. Note that each such
        /// cycle re-resolves the agent identity, so it registers a NEW agent
        /// instance with the collector.
        virtual void Shutdown() = 0;
    };

    using AgentPtr = std::shared_ptr<Agent>;

    /// @brief Default application type used by StartAgent().
    constexpr int32_t DEFAULT_APP_TYPE = APP_TYPE_CPP;
    /// @brief Default server metadata description used by StartAgent().
    constexpr std::string_view DEFAULT_SERVER_INFO = "C/C++ Application";

    /**
     * @brief Host-supplied destination for the agent's own log lines
     *        (see AgentOptions::log_sink).
     *
     * @param level   One of "debug", "info", "warning", "error".
     * @param message The formatted line, `[pinpoint][file:line] text`, with no
     *                trailing newline and no timestamp — the host's logger
     *                stamps its own.
     *
     * Both pointers are owned by the agent and valid only for the duration of
     * the call; copy anything the sink keeps.
     *
     * @warning Contract, enforced by nothing but this comment:
     * - **Must not start, stop or reload the agent.** Never call StartAgent(),
     *   Shutdown() (on any agent, including by destroying a ScopedAgent) or
     *   ReloadAgentConfig() from the sink. The sink can be called while the
     *   agent holds a lock those calls need, or while a shutdown or
     *   replacement waits for this very sink call to return, so such a call
     *   can deadlock or stall shutdown. A host that wants to react to a log
     *   line that way must hand the work to another thread.
     * - **Other reentrancy is tolerated, not useful.** The sink runs without
     *   the agent's logger mutex held, so the remaining pinpoint APIs
     *   (GlobalAgent(), spans) do not deadlock when called from it; any line
     *   the agent would log from inside the sink on that thread is dropped.
     * - **Cleared synchronously.** Once Shutdown() (or a failed StartAgent())
     *   returns, no call into the sink is in flight on any thread — also when
     *   another thread had already begun shutting the same agent down.
     * - **Must not block.** It is called inline on whichever thread logged,
     *   including host request threads and the gRPC workers.
     * - Exceptions escaping it are swallowed and the line is dropped.
     * - It is called concurrently from several threads; it must be
     *   thread-safe.
     */
    using LogSink = std::function<void(const char* level, const char* message)>;

    /**
     * @brief Inputs for StartAgent(): configuration sources, server metadata
     *        and per-worker naming.
     *
     * Configuration source precedence: when @ref config_file_path is set —
     * including via the `<env_prefix>_CONFIG_FILE` environment variable, which
     * overrides it — the file's content replaces @ref config_yaml wholesale on
     * every (re)load; the two sources are never merged. Environment variables
     * (`<env_prefix>_*`) still override individual settings from either source.
     */
    struct AgentOptions {
        /// YAML configuration file path. When set, the file's content replaces
        /// config_yaml wholesale. With `EnableConfigFileWatcher: true`
        /// (default: false) the config-file watcher re-reads the file on
        /// change and hot-reloads the reloadable settings.
        std::string config_file_path;
        /// Raw YAML configuration used when no config file is configured.
        std::string config_yaml;
        /// Prefix of the environment variable names the agent reads (e.g.
        /// `MYAPP` makes it read `MYAPP_APPLICATION_NAME`). Empty selects the
        /// default `PINPOINT_CPP`.
        std::string env_prefix;

        /// Application type reported to the collector.
        int32_t app_type = DEFAULT_APP_TYPE;
        /// Server runtime description included in AgentInfo.
        std::string server_info = std::string(DEFAULT_SERVER_INFO);
        /// Agent version reported in AgentInfo. Empty (the default) reports
        /// this library's own version.
        std::string agent_version;
        /// Process command line arguments included in AgentInfo.
        std::vector<std::string> args;
        /// Loaded service libraries included in AgentInfo.
        std::vector<std::string> libs;

        /// Register a std::atexit hook that calls Shutdown() on the global
        /// agent when the process exits normally (main() returns or exit()
        /// is called). Default: false — the library never tears itself down
        /// during process exit unless asked: for a library embedded in a
        /// host application, joining threads and closing gRPC channels
        /// during static destruction is only safe when the host has decided
        /// it is. Enable this for a plain executable that owns its process
        /// and cannot wrap main() in a helper::ScopedAgent; prefer the guard
        /// (or an explicit Shutdown() call) whenever you can. Notes:
        /// - Installed once per process, by the first successful StartAgent()
        ///   that asks for it; later StartAgent() cycles reuse it. At exit
        ///   the hook shuts down whichever agent is the global agent then.
        /// - atexit hooks run in reverse registration order, so a host
        ///   object created AFTER StartAgent() (its logger behind @ref
        ///   log_sink, for example) is destroyed BEFORE the hook runs. Keep
        ///   anything the sink touches alive from before StartAgent().
        /// - It runs only on normal exit. A fatal signal, _exit(),
        ///   std::quick_exit() or abort() skips it — like every other atexit
        ///   hook — so the queued spans are lost then (see Agent::Shutdown()).
        ///   The library installs no signal handler: Shutdown() is not
        ///   async-signal-safe (it joins threads and tears down gRPC), and a
        ///   library must not take over the host's signal dispositions. The
        ///   host's handler should stop the application and let the normal
        ///   exit path (or the guard) call Shutdown().
        /// - The hook shuts the agent down within the usual 3-second bound,
        ///   which adds that much to a slow exit in the worst case. Unlike an
        ///   explicit Shutdown(), a worker that is still wedged when the
        ///   bound expires is then waited for rather than left draining in
        ///   the background: a detached teardown running while static
        ///   destruction proceeds could crash the exiting process, so the
        ///   hook prefers a slower exit to that.
        bool install_atexit_shutdown = false;

        /// Optional host log sink, for embedders that already own a log
        /// pipeline (nginx `error_log`, an application logger). When set it
        /// REPLACES the built-in sinks: nothing goes to `Log.FilePath` or to
        /// stdout, so the lines are not duplicated. Installed by StartAgent()
        /// before the configuration is parsed, so config errors reach it too,
        /// and dropped again by Shutdown() — the host's logger is free to die
        /// after that. Read the callback contract at @ref LogSink before
        /// writing one: it must not block, must be thread-safe, and must not
        /// call StartAgent(), Shutdown() or ReloadAgentConfig().
        LogSink log_sink;
    };

    /**
     * @brief Creates, configures and starts the agent in the CURRENT process,
     *        and installs it as the global agent.
     *
     * This is the only way to bring an agent online. Call it in the process
     * that will record spans — for pre-fork servers (nginx, Apache prefork,
     * uWSGI, ...) that means each worker calls StartAgent() after fork(), from
     * its post-fork/worker-init hook, and the master process makes NO agent
     * API calls at all. Each worker registers as its own agent instance with a
     * process-unique agent id and its own start time.
     *
     * The call returns as soon as initialization is launched: the config-file
     * watcher is installed (only when enabled via `EnableConfigFileWatcher`,
     * which defaults to false) and an initialization thread opens the gRPC
     * channels, registers with the collector and starts the workers. It does
     * NOT wait for collector connection or registration; Enable() flips to
     * true once registration succeeds.
     *
     * @warning Nothing is recorded before that first registration succeeds:
     * NewSpan() returns noop spans and no agent, URL or system statistics are
     * collected, so a collector whose agent port (9991) alone is unreachable
     * yields zero spans even though the span and stat ports are open. The
     * registration is retried indefinitely, and the agent logs a WARN line
     * every 30 seconds while it waits, naming this consequence.
     *
     * @return true when the agent was launched and installed as the global
     * agent — obtain the handle with GlobalAgent(). false on a configuration
     * or setup failure (never an exception); check the agent log for the
     * cause. Nothing is installed as the global agent then — GlobalAgent()
     * keeps returning the noop agent — and a later StartAgent() call retries
     * from scratch.
     *
     * Calling StartAgent() again in the same process leaves the already
     * running agent untouched and returns true (with a warning); use
     * ReloadAgentConfig() to change its configuration. After Shutdown() a new
     * StartAgent() call builds a fresh agent; one that finds the global agent
     * failed to initialize shuts that one down first and replaces it.
     * Concurrent calls are serialized. Never call it from inside the log sink
     * (see @ref LogSink).
     *
     * @warning Pair every StartAgent() with a Shutdown() before the process
     * ends — through helper::ScopedAgent, an explicit call, or the opt-in
     * AgentOptions::install_atexit_shutdown. Nothing is flushed when the
     * process just ends: see Agent::Shutdown() for what is lost.
     *
     * @warning An agent handle (or the global agent) inherited across fork()
     * is unusable in the child and is refused: its threads and gRPC runtime
     * do not exist there, and gRPC cannot be re-initialized in a process that
     * forked after `grpc_init`. An inherited agent reports Enable() == false
     * and hands out noop spans, and a StartAgent() call in such a child is
     * refused (returns false) and evicts the inherited global agent, so
     * GlobalAgent() degrades to the noop agent. The child must be a fresh
     * process that calls StartAgent() itself before any other agent use.
     */
    bool StartAgent(const AgentOptions& options = {});

    /// @brief Returns the singleton global agent instance installed by
    ///        StartAgent(), or the noop agent when none is installed.
    AgentPtr GlobalAgent();

    /// @brief Outcome of ReloadAgentConfig().
    struct ConfigReloadResult {
        enum class Status {
            /// The reloadable settings were applied: spans created from now
            /// on use them, spans already in flight keep the generation they
            /// started with. Settings listed in restart_required were not.
            kApplied,
            /// No running agent in this process: StartAgent() was never
            /// called or failed, the agent was shut down, its initialization
            /// failed, or it was inherited across fork().
            kNoAgent,
            /// The running agent reads its configuration from a file
            /// (AgentOptions::config_file_path or `<env_prefix>_CONFIG_FILE`),
            /// which outranks YAML exactly as it does in StartAgent(), so the
            /// YAML would not be used.
            kConfigFileActive,
            /// The text is not a YAML mapping: a syntax error, or a document
            /// that is a scalar or a sequence.
            kInvalidYaml,
            /// The YAML parses, but a value cannot be read as its setting's
            /// type, or the configuration fails the validation StartAgent()
            /// applies (ApplicationName and Collector.Host are required, the
            /// agent identity must resolve).
            kInvalidConfig,
            /// Unexpected internal failure (e.g. out of memory), or a call
            /// from the log sink while a reload runs on the same thread.
            kError,
        };

        Status status = Status::kError;
        /// Non-reloadable settings whose value in the new configuration
        /// differs from the running one, by their YAML path as documented in
        /// doc/config.md ("ApplicationName", "Collector.Host", ...), in
        /// that document's order. They were NOT applied: the running values
        /// are kept until the process restarts. Empty unless kApplied.
        std::vector<std::string> restart_required;
        /// Why the reload was refused, for the host's own log. Empty when
        /// kApplied.
        std::string message;

        /// @brief True when status is kApplied.
        bool ok() const { return status == Status::kApplied; }
    };

    /**
     * @brief Re-resolves the running global agent's configuration from
     *        @p config_yaml and applies the settings that can change at
     *        runtime.
     *
     * The configuration is resolved the way StartAgent() resolves it, with
     * the running agent's own AgentOptions and only `config_yaml` replaced:
     * defaults, then the YAML (with its ActiveProfile), then the
     * `<env_prefix>_*` environment variables, which keep outranking the YAML.
     * The YAML is the complete configuration — a setting it omits takes its
     * default (or environment) value, not the value it had before the call.
     * Out-of-range values and unknown keys are handled as at startup:
     * clamped or ignored, with a warning in the agent log.
     *
     * Reloadable settings (sampling, span limits and error policy, HTTP
     * recording and filters, SQL recording, logging, ... — see the table in
     * doc/config.md) take effect for spans created after the call. The other
     * settings (identity, collector, stat, URL statistics, queue and cache
     * sizes, `Enable`, `EnableConfigFileWatcher`) keep their running values;
     * those the YAML would change are returned in
     * ConfigReloadResult::restart_required and logged with a warning.
     *
     * Every refusal (any status but kApplied) leaves the agent exactly as it
     * was: no setting, logger or config revision changes.
     *
     * Thread-safe: may be called from any thread while request threads
     * create spans, and is serialized with StartAgent(), Shutdown() and the
     * config-file watcher. It parses YAML and may reopen the log file, so
     * call it from a control thread, not per request. StartAgent() itself
     * stays one-shot: calling it again never reloads anything.
     */
    ConfigReloadResult ReloadAgentConfig(std::string_view config_yaml);

    namespace helper {
        /// @brief Records an inbound request on @p span: the endpoint, the
        ///        remote address (taken from the first usable
        ///        Http.Server.RealIpHeader — X-Forwarded-For / X-Real-Ip by
        ///        default — else @p remote_addr), the Pinpoint proxy headers,
        ///        and the request headers named in the configuration.
        ///        A null @p span is ignored.
        void TraceHttpServerRequest(SpanPtr span, std::string_view remote_addr, std::string_view endpoint, HeaderReader& request_reader);

        /// @brief As above, additionally recording the configured cookies.
        void TraceHttpServerRequest(SpanPtr span, std::string_view remote_addr, std::string_view endpoint, HeaderReader& request_reader, HeaderReader& cookie_reader);

        /// @brief As the two above, additionally recording @p query_string
        ///        (the raw part after '?', without the '?') as
        ///        ANNOTATION_HTTP_PARAM in FormatRequestParams() form when the
        ///        span's Http.Server.RecordRequestParam is on. Off by
        ///        default; an empty query records nothing.
        void TraceHttpServerRequest(SpanPtr span, std::string_view remote_addr, std::string_view endpoint, HeaderReader& request_reader, std::string_view query_string);
        void TraceHttpServerRequest(SpanPtr span, std::string_view remote_addr, std::string_view endpoint, HeaderReader& request_reader, HeaderReader& cookie_reader, std::string_view query_string);

        /// @brief Formats a raw query string as `k=v&k=v`, keys and values
        ///        percent-decoded (`+` is a space), each cut to 64 chars plus
        ///        "...", the whole capped at 512 chars — an item that would
        ///        cross the cap is replaced by a final "...". Malformed
        ///        escapes are kept verbatim. Never throws.
        std::string FormatRequestParams(std::string_view query_string);

        /// @brief Records the response on @p span: the status code, URL stats
        ///        for @p url_pattern / @p method, and the configured response
        ///        headers. A null @p span is ignored.
        void TraceHttpServerResponse(SpanPtr span, std::string_view url_pattern, std::string_view method, int32_t status_code, HeaderReader& response_reader);

        /// @brief Records an outbound call on @p span_event: service type
        ///        SERVICE_TYPE_CPP_HTTP_CLIENT, @p host as both endpoint and
        ///        destination, @p url as ANNOTATION_HTTP_URL (cut at its first
        ///        '?' unless Http.Client.RecordUrlQuery is on), and the
        ///        configured request headers. A null @p span_event is ignored.
         void TraceHttpClientRequest(SpanEventPtr span_event, std::string_view host, std::string_view url, HeaderReader& request_reader);

         /// @brief As above, additionally recording the configured cookies.
         void TraceHttpClientRequest(SpanEventPtr span_event, std::string_view host, std::string_view url, HeaderReader& request_reader, HeaderReader& cookie_reader);

        /// @brief Records the client response on @p span_event: the status code
        ///        as ANNOTATION_HTTP_STATUS_CODE and the configured response
        ///        headers. A null @p span_event is ignored.
        void TraceHttpClientResponse(SpanEventPtr span_event, int32_t status_code, HeaderReader& response_reader);

        // RAII helper to manage span events.
        class ScopedSpanEvent {
        public:
            explicit ScopedSpanEvent(const SpanPtr& span, std::string_view operation) : span_(span) {
                if (span_) {
                    event_ = span_->NewSpanEvent(operation, SERVICE_TYPE_CPP_FUNC);
                }
            }
            explicit ScopedSpanEvent(const SpanPtr& span, std::string_view operation, int32_t service_type) : span_(span) {
                if (span_) {
                    event_ = span_->NewSpanEvent(operation, service_type);
                }
            }

            // Non-copyable (and thereby non-movable) scope guard: a copy
            // would call EndEvent() once per instance on the same raw event
            // — a warn no-op while the span lives, a dangling access after
            // it. C++17 guaranteed elision keeps direct initialization from
            // a prvalue (auto guard = ScopedSpanEvent(span, "op")) working.
            ScopedSpanEvent(const ScopedSpanEvent&) = delete;
            ScopedSpanEvent& operator=(const ScopedSpanEvent&) = delete;

            ~ScopedSpanEvent() {
                if (event_) {
                    // A destructor is implicitly noexcept, so anything escaping
                    // EndEvent() would std::terminate the host process.
                    // EndEvent() already catches, but this header is compiled
                    // into the host and may run against an older library.
                    try {
                        event_->EndEvent();
                    } catch (...) {
                    }
                }
            }
        
            SpanEventPtr operator->() const { return event_; }
            SpanEventPtr value() const { return event_; }
        
        private:
            SpanPtr span_;
            SpanEventPtr event_{nullptr};
        };

        /// @brief Scope guard that starts the global agent and shuts it down
        ///        when the guard goes out of scope.
        ///
        /// The recommended way to make sure Agent::Shutdown() runs for a
        /// program that owns its main(): the last queued spans and the
        /// agent's end time are only delivered by Shutdown() (see there), and
        /// nothing runs it when main() returns without calling it.
        ///
        /// @code
        /// int main() {
        ///     pinpoint::helper::ScopedAgent agent_guard;   // StartAgent()
        ///     if (!agent_guard.started()) { /* untraced; check the agent log */ }
        ///     serve();                                     // blocks until stopped
        /// }                                                // Shutdown() here
        /// @endcode
        ///
        /// The guard shuts down the agent it started (the one GlobalAgent()
        /// returned right after StartAgent()), not whatever is global at
        /// scope exit, so a later StartAgent() cycle owned elsewhere is left
        /// alone. Shutdown() may be called through the guard early; the
        /// destructor is then a no-op, as is destroying a guard whose
        /// StartAgent() failed (it holds the noop agent). Like every scope
        /// guard it needs the scope to end: exit(), a fatal signal or
        /// std::quick_exit() skips destructors, so a host that stops on
        /// SIGTERM must have its handler unblock main() (stop the server
        /// loop) rather than exit from the handler — see
        /// AgentOptions::install_atexit_shutdown for why the library does not
        /// install a handler itself.
        class ScopedAgent {
        public:
            explicit ScopedAgent(const AgentOptions& options = {})
                : started_(StartAgent(options)), agent_(GlobalAgent()) {}

            // Non-copyable (and thereby non-movable): two guards for one
            // agent would call Shutdown() twice, which is harmless, but a
            // copy would also silently split ownership of the scope.
            ScopedAgent(const ScopedAgent&) = delete;
            ScopedAgent& operator=(const ScopedAgent&) = delete;

            ~ScopedAgent() {
                // Shutdown() is noexcept in the library; swallow anyway, an
                // exception escaping a destructor terminates the host.
                try {
                    Shutdown();
                } catch (...) {
                }
            }

            /// @brief What StartAgent() returned: false means tracing is off
            ///        (deliberately or through a setup failure) and the guard
            ///        holds the noop agent.
            bool started() const { return started_; }

            /// @brief The agent this guard started (the noop agent when
            ///        StartAgent() failed). Never null; after Shutdown() it
            ///        is the same handle, which then serves noop spans.
            AgentPtr agent() const { return agent_; }
            Agent* operator->() const { return agent_.get(); }

            /// @brief Shuts the agent down now instead of at scope exit.
            ///        Idempotent; the destructor then does nothing.
            void Shutdown() {
                if (!shut_down_) {
                    shut_down_ = true;
                    agent_->Shutdown();
                }
            }

        private:
            bool started_{false};
            AgentPtr agent_;
            bool shut_down_{false};
        };

    };
    
}  // namespace pinpoint

#endif //PINPOINT_TRACER_H
