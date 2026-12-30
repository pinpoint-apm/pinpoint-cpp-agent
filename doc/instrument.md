# Pinpoint C++ Agent — Instrumentation Guide

This document is the consolidated reference for instrumenting C++ applications with the Pinpoint C++ agent (`pinpoint-cpp-agent`). It covers the full tracer API declared in `include/pinpoint/tracer.h`, from bootstrapping through production best practices.

For a first end-to-end example, start with the [Getting Started Guide](getting_started.md); the rules this API enforces are collected in [API Contracts](api_contracts.md).

**Target readers**: C++ service owners and library authors who want to add Pinpoint tracing.

> **The span, span event and annotation contracts — threading, end-exactly-once,
> nesting order, overflow, noop spans — are documented in
> [API Contracts](api_contracts.md).** Breaking them is the most common cause of
> broken or missing traces; read it before shipping instrumentation.

---

## 1. Core Concepts

Pinpoint models each transaction as a collection of **spans**.

| Type | Description |
|---|---|
| `Agent` | Entry point that manages configuration, span creation, and shutdown lifecycle. |
| `Span` | A top-level operation — HTTP request, gRPC method, scheduled job, worker iteration. Records timing, status and metadata, carries a trace ID and span ID, and holds a stack of span events. |
| `SpanEvent` | An operation *inside* a span (DB query, HTTP client call, function block). Multiple events form the call-stack view in the Pinpoint UI. |
| Annotation | Key/value metadata on a span or span event: URLs, status codes, customer IDs, sanitized SQL parameters. |
| `SqlBindValue` | Variant scalar accepted as a SQL bind argument. |
| `TraceContextReader` / `TraceContextWriter` | Context propagation adapters. Trace context (trace ID, span ID, sampling decision) travels between services in transport-specific headers. |
| `HeaderReader` | Structured access to HTTP headers for recording request/response metadata. Derives from `TraceContextReader`, so one implementation covers both roles. |
| `HeaderReaderWriter` | `HeaderReader` plus `TraceContextWriter`, for carriers you both read and write. |
| `CallStackReader` | Optional stack trace provider for enriched error reporting. |

Free helpers (`StartAgent`, `GlobalAgent`) and the `AgentOptions` struct make configuration and agent bootstrapping convenient.

---

## 2. Bootstrapping the Agent

Before you can create spans, you must start an `Agent` instance with `StartAgent()`. Configuration sources and identity inputs are collected in an `AgentOptions` struct: a config file path, an inline YAML string, and environment variables (which override individual settings from either source).

`StartAgent()` creates, configures and starts the agent in the **current process** and installs it as the global agent. Call it in the process that records spans — for pre-fork servers (nginx, Apache prefork, uWSGI) that means each worker calls it after `fork()`, and the master makes no agent API calls at all; see the [Pre-fork Integration Guide](prefork.md).

> **The startup contract — asynchronous registration, what a `false` return means,
> why `Enable()` is not a startup check, and how `Enable: false` takes the same
> return path — is documented once in
> [Verifying Agent Startup](troubleshooting.md#verifying-agent-startup).** Read it
> before wiring `StartAgent()` into your application's error handling.

### Starting an Agent

```cpp
#include "pinpoint/tracer.h"

int main() {
    pinpoint::AgentOptions options;
    options.config_file_path = "/path/to/pinpoint-config.yaml";
    // Or supply inline YAML via options.config_yaml, or rely on
    // environment variables alone (StartAgent() with no arguments).

    // options.app_type defaults to APP_TYPE_CPP.
    if (!pinpoint::StartAgent(options)) {
        std::cerr << "failed to start the pinpoint agent: check the agent log" << std::endl;
    }
    auto agent = pinpoint::GlobalAgent();

    // Your application logic ...

    agent->Shutdown();  // flush pending data and stop worker threads
    return 0;
}
```

`Shutdown()` is terminal for that agent instance: the same handle can never come
back online and only produces noop spans from then on. To stop and later resume
tracing in a long-running process, build a new agent with `StartAgent()` for each
cycle — see
[Stopping and Resuming the Agent](troubleshooting.md#stopping-and-resuming-the-agent).

### Sending AgentInfo Metadata

`AgentOptions` can include server runtime metadata that is sent with AgentInfo.
All fields are optional: `app_type` defaults to `APP_TYPE_CPP` and `server_info`
to `"C/C++ Application"`.

```cpp
pinpoint::AgentOptions options;
options.server_info = "my-service-runtime";
options.args = {"--port=8080"};
options.libs = {"my-http-framework/1.2.3"};

pinpoint::StartAgent(options);
```

### Using the Global Agent

For convenience, you can access a global agent instance:

```cpp
void someFunction() {
    auto agent = pinpoint::GlobalAgent();
    auto span = agent->NewSpan("operation", "/endpoint");
    // ...
    span->EndSpan();
}
```

### Checking Agent Status

`Enable()` is **not** a startup success check — see
[Verifying Agent Startup](troubleshooting.md#verifying-agent-startup). Use it for
one purpose only: as a **fast-fail guard before creating a span**, to skip
instrumentation work (span creation, header capture, context extraction) while
tracing is off. The request itself is served normally either way:

```cpp
void handleRequest(const Request& req) {
    auto agent = pinpoint::GlobalAgent();
    if (!agent->Enable()) {
        process(req);   // tracing is off — skip the instrumentation, serve as usual
        return;
    }

    auto span = agent->NewSpan("MyOperation", "/api/endpoint");
    process(req);
    span->EndSpan();
}
```

### Environment Variable Configuration

You can also configure via environment variables before calling `StartAgent()`:

```cpp
setenv("PINPOINT_CPP_CONFIG_FILE", "/tmp/pinpoint-config.yaml", 0);
setenv("PINPOINT_CPP_APPLICATION_NAME", "cpp-web-demo", 0);
setenv("PINPOINT_CPP_HTTP_COLLECT_URL_STAT", "true", 0);

pinpoint::StartAgent();
auto agent = pinpoint::GlobalAgent();
```

### Reloading the Configuration at Runtime

`StartAgent()` is one-shot: calling it again leaves the running agent and its
configuration untouched. A host that owns the configuration — a control plane,
a proxy that receives it dynamically — applies a new one with
`ReloadAgentConfig()`:

```cpp
const auto result = pinpoint::ReloadAgentConfig(new_yaml);
if (!result.ok()) {
    log_warn("pinpoint config not reloaded: " + result.message);  // nothing changed
}
// e.g. "ApplicationName", "Collector.Host": kept until the process restarts
for (const auto& setting : result.restart_required) {
    log_warn("pinpoint setting needs a restart to change: " + setting);
}
```

The YAML is resolved the way `StartAgent()` resolves it — the running agent's
own `AgentOptions` with only `config_yaml` replaced, so environment variables
still outrank it — and the [reloadable settings](config.md#reloadable-vs-non-reloadable-options)
take effect for spans created afterwards. It is the complete configuration: a
key it omits takes its default, not its previous value. Non-reloadable settings
keep their running values and are listed in `restart_required` when the YAML
would change them. A refusal (`kNoAgent`, `kConfigFileActive`, `kInvalidYaml`,
`kInvalidConfig`, `kError`) changes nothing. The call is thread-safe but parses
YAML, so make it from a control thread, not per request. Details and the
comparison with the config-file watcher are in
[Configuration Guide § Reloading from YAML](config.md#reloading-from-yaml-reloadagentconfig).

---

## 3. Creating Spans for Incoming Work

Create a span at the **entry point** of each transaction: HTTP/gRPC server handler, message consumer callback, scheduled job, or worker loop iteration.

### Span Creation Methods

There are four overloads:

- `Agent::NewSpan(operation, rpc_point)` — starts a **new** transaction.
- `Agent::NewSpan(operation, rpc_point, TraceContextReader& reader)` — continues a transaction when the upstream trace headers are present. Continuing needs all three of `Pinpoint-TraceID` (parseable), `Pinpoint-SpanID` and `Pinpoint-pSpanID`; anything less starts a new transaction ([API Contracts §12](api_contracts.md#12-continuing-an-inbound-trace-requires-three-headers)).
- `Agent::NewSpan(operation, rpc_point, method, TraceContextReader& reader)` — same, plus the HTTP method, so the `Http.Server.ExcludeMethod` filter can apply. Prefer this one in HTTP servers.
- `Agent::NewSpan(operation, rpc_point, method, const std::map<std::string, std::string>& pinpoint_headers)` — same, for callers that have already extracted the `Pinpoint-*` headers into a map and would rather not implement a `TraceContextReader`. See [below](#passing-pre-extracted-headers-instead-of-a-reader).

A `HeaderReader` is also a `TraceContextReader`, so one object serves both the
context extraction and the header recording. See [§7](#7-http-request-tracing)
for a complete server handler.

An empty `method` means "not HTTP" (a messaging consumer, gRPC) on both
method-taking overloads, and the `Http.Server.ExcludeMethod` filter is skipped
for it.

#### Passing pre-extracted headers instead of a reader

Binding layers that already dumped the request's `Pinpoint-*` headers can hand
them over as a map and skip the adapter:

```cpp
std::map<std::string, std::string> headers = collect_pinpoint_headers(req);
auto span = agent->NewSpan("MyService", req.path, req.method, headers);
```

The agent wraps the map in its own reader, which keeps the contract
`tracer.h` places on HTTP-backed readers:

- **Keys are matched case-insensitively.** The canonical spellings
  (`Pinpoint-TraceID`, ...) are the fast path — an exact map lookup — and any
  other casing, including the all-lowercase form HTTP/2 and HTTP/3 deliver,
  falls back to a case-insensitive scan. Pass the headers as received; there is
  no need to re-case them.
- **Values are taken verbatim.** Only the key comparison ignores case.
- A **non-empty map carrying no trace id under any spelling** starts a fresh
  transaction exactly as an empty map does, and logs a throttled warning,
  `Pinpoint headers present but unrecognized`, so a binding bug that turns
  every request into its own trace is visible in the agent log.

The three-header rule is unchanged ([API Contracts §12](api_contracts.md#key-rules-for-the-header-map-newspan-overload)).

### Setting Span Properties

```cpp
span->SetRemoteAddress("192.168.1.100");                 // client IP
span->SetEndPoint("localhost:8080");                     // logical endpoint
span->SetAcceptorHost("api.example.com");                // Host header of the accepted request
span->SetServiceType(pinpoint::SERVICE_TYPE_CPP);        // service type
span->SetStatusCode(200);                                // HTTP status code

auto start_time = std::chrono::system_clock::now();
span->SetStartTime(start_time);                          // override start time
```

`SetRemoteAddress` and `SetEndPoint` both default to the acceptor host when you
do not call them. With no acceptor host either, the span reaches the collector
with `remoteAddr` and `endPoint` set to `"UNKNOWN"`
rather than an empty string.

### Inspecting Span State

```cpp
std::string trace_id = span->GetTraceId();  // "<agent_id>^<start_time>^<sequence>"
std::cout << "Trace: " << trace_id << std::endl;

int64_t span_id = span->GetSpanId();

bool sampled = span->IsSampled();
if (!sampled) {
    // This span will not be sent — skip expensive data collection
}
```

Treat the trace id as an opaque string. A 16-byte id (V2) is
`<base64url 22 chars>^2^0`, so code that splits it by `^` gets neither an agent
id nor a start time. A caller can send one even when this agent creates V1 ids.
See [Transaction Id Versions](config.md#transaction-id-versions).

### Linking Application Logs to the Trace

The Pinpoint Web UI can list the application log lines belonging to a
transaction, but only for spans that are **marked as logged**. `SetLogging()`
sets that mark (`PSpan.loggingTransactionInfo` on the wire); without it the UI
shows no log link for the transaction however many lines the application wrote.

Two overloads, differing only in who writes the identifiers into the logging
context:

```cpp
// 1. The agent writes them: PtxId (transaction id) and PspanId (span id) are
//    set through your TraceContextWriter, e.g. an MDC-style logger context.
MyLoggerContextWriter writer(logger_ctx);
span->SetLogging(writer);

// 2. You write them yourself, from GetTraceId()/GetSpanId(), and only need
//    the span marked. For a logging framework with its own context carrier,
//    or a language binding that already owns the log plumbing.
logger_ctx.put("PtxId", span->GetTraceId());
logger_ctx.put("PspanId", std::to_string(span->GetSpanId()));
span->SetLogging();
```

Call it before `EndSpan()`, like every other recording method
([Contracts §2](api_contracts.md#2-end-exactly-once-and-record-before-ending)).
On a noop or unsampled span both overloads record nothing, and the writer
overload writes no keys — an unsampled transaction has no log view to link to.

### Reading the Resolved Configuration

`Agent::GetConfigSnapshot()` returns a `SpanConfigSnapshot`: the configuration
values the agent actually resolved (application name and type, the resolved
`Span.MaxEventDepth` / `MaxEventSequence`, the recorded-header lists,
`Sql.TraceBindValue`, `EnableCallstackTrace`, the HTTP query/real-IP settings,
`ClusterNamespace`), plus a `revision` counter.

This is for **binding layers** that reimplement part of the recording path —
computing event positions, formatting bind values, capturing stack frames,
building outbound headers — and
must gate that work on the same settings the agent uses. Application
instrumentation does not need it: the agent applies every one of these itself.

Because a [hot reload](config.md#configuration-hot-reload) or
`ReloadAgentConfig()` can change them,
cache the snapshot and re-fetch it only when a span reports a newer revision:

```cpp
auto snapshot = agent->GetConfigSnapshot();          // once, after StartAgent()

// ... per span ...
if (span->GetConfigRevision() > snapshot.revision) {
    snapshot = agent->GetConfigSnapshot();           // a reload happened
}
```

`Span::GetConfigSnapshot()` returns the snapshot that span was created with,
which is what its own recording obeys for its whole lifetime. A `revision` of
`0` means "no resolved configuration" (a noop agent, or a third-party `Agent`
implementation that does not override these); treat every capture flag in such
a snapshot as off rather than guessing.

### Key Rules

- Always call `EndSpan()` on **all** code paths (success, error, exception).
- Prefer RAII or `try`/`catch` to guarantee `EndSpan()` is executed — see the guard in [Contracts §2](api_contracts.md#2-end-exactly-once-and-record-before-ending).
- Use descriptive `operation` and `rpc_point` names (e.g., `"C++ Web Demo"`, `"/users/:id"`).

### Thread-Local Storage for Span Context

A `thread_local pinpoint::SpanPtr` lets nested helpers reach the span without
threading it through every signature. A span is single-threaded
([Contracts §1](api_contracts.md#1-a-span-is-single-threaded)), so a thread-local is a natural fit —
but clear it when the request ends (see the wrapper in [§7](#7-http-request-tracing)).

---

## 4. Recording Span Events

Span events describe important operations inside a span: HTTP/RPC client calls, database queries, cache operations, and function blocks. They form the call-stack view in the Pinpoint UI.

### Basic Usage

```cpp
auto span = agent->NewSpan("MyService", "/api/endpoint", reader);

// Start a span event
auto se = span->NewSpanEvent("process_logic");

// ... execute logic ...

// End the span event on its own handle
se->EndEvent();

span->EndSpan();
```

### Nested Span Events

Nest events to reflect the call hierarchy:

```cpp
auto processRequest = span->NewSpanEvent("processRequest");   // level 1
{
    auto businessLogic = span->NewSpanEvent("businessLogic"); // level 2
    {
        auto query = span->NewSpanEvent("queryDatabase");     // level 3
        queryDatabase();
        query->EndEvent();
    }
    businessLogic->EndEvent();
}
processRequest->EndEvent();
```

### SpanEvent Properties

```cpp
auto span_event = span->NewSpanEvent("operation");

span_event->SetServiceType(pinpoint::SERVICE_TYPE_MYSQL_QUERY);
span_event->SetOperationName("UserRepository.findAll");  // a fixed name, not the SQL
span_event->SetSqlQuery("SELECT * FROM users", {});
span_event->SetDestination("user_database");
span_event->SetEndPoint("mysql-server:3306");

auto start_time = std::chrono::system_clock::now();
span_event->SetStartTime(start_time);

span_event->EndEvent();
```

`SetOperationName()` replaces the name given to `NewSpanEvent()` (the last call
wins) and is interned the same way, so it must be low-cardinality too
([Contracts §8](api_contracts.md#8-keep-operation-and-error-names-low-cardinality)):
the statement itself goes in `SetSqlQuery()` (see [Tracing SQL Queries](#tracing-sql-queries)).

`span->GetSpanEvent()` returns the innermost active event when you need it
without threading the handle through — see [Contracts §6](api_contracts.md#6-getspanevent-returns-the-innermost-active-event).

### RAII Helper: `helper::ScopedSpanEvent`

`helper::ScopedSpanEvent` calls `EndEvent()` when it goes out of scope — including
on an exception — so events can never dangle. Access the underlying `SpanEvent`
through `operator->` or `value()`:

```cpp
void queryDatabase(pinpoint::SpanPtr span) {
    pinpoint::helper::ScopedSpanEvent guard(span, "SQL_SELECT", pinpoint::SERVICE_TYPE_MYSQL_QUERY);
    guard->SetEndPoint("mysql-server:3306");
    guard->SetDestination("user_database");

    database->execute("SELECT * FROM users");   // no EndEvent() needed
}
```

### Recommendations

- Create **one span event per major logical step**; avoid an event per trivial
  function — it costs overhead and clutters the UI.
- Always pair `NewSpanEvent()` with `EndEvent()` on the returned event — prefer `helper::ScopedSpanEvent` for automatic cleanup.
- Use appropriate `SERVICE_TYPE_*` constants for downstream services: correct
  values improve UI rendering and filtering.
- Call `EndEvent()` in the same scope or via RAII wrappers to avoid dangling events. Ending an already-ended event is a warning no-op.

---

## 5. Annotations

Annotations enrich spans and span events with contextual metadata such as URLs, status codes, query parameters, and custom identifiers.

### Predefined Annotation Keys

```cpp
pinpoint::ANNOTATION_API                    // API/method name
pinpoint::ANNOTATION_SQL_ID                 // SQL statement ID
pinpoint::ANNOTATION_SQL_UID                // SQL UID
pinpoint::ANNOTATION_EXCEPTION_ID           // Exception information
pinpoint::ANNOTATION_HTTP_URL               // HTTP URL
pinpoint::ANNOTATION_HTTP_PARAM             // HTTP query string
pinpoint::ANNOTATION_HTTP_STATUS_CODE       // HTTP status code
pinpoint::ANNOTATION_HTTP_COOKIE            // HTTP cookies
pinpoint::ANNOTATION_HTTP_REQUEST_HEADER    // HTTP request headers
pinpoint::ANNOTATION_HTTP_RESPONSE_HEADER   // HTTP response headers
pinpoint::ANNOTATION_HTTP_PROXY_HEADER      // Proxy header metadata
```

The agent records most of these itself — `ANNOTATION_HTTP_PARAM` through
`helper::TraceHttpServerRequest` when `Http.Server.RecordRequestParam` is on,
`ANNOTATION_HTTP_PROXY_HEADER` from the proxy headers, the header and cookie
keys through `RecordHeader()`. The constants are public so a host that does its
own HTTP recording lands on the same keys as every other Pinpoint agent.

### Annotation Values

`Span::SetAnnotation()` and `SpanEvent::SetAnnotation()` provide typed overloads for the four supported payload shapes:

| C++ value | Collector payload |
|---|---|
| `int32_t` | int |
| `int64_t` | long |
| `std::string_view` | string |
| two `std::string_view` values | string + string |

Richer collector-side formats (SQL ids, proxy-header metadata, ...) are recorded internally by the agent itself and are not part of the public API.

### Adding Annotations

```cpp
// On a span
span->SetAnnotation(pinpoint::ANNOTATION_API, "getUserById");
span->SetAnnotation(pinpoint::ANNOTATION_HTTP_STATUS_CODE, 200);
span->SetAnnotation(12345, int64_t{1234567890});   // long
span->SetAnnotation(100, "key", "value");          // string pair

// On a span event
auto se = span->NewSpanEvent("external_call");
se->SetServiceType(pinpoint::SERVICE_TYPE_CPP_HTTP_CLIENT);
se->SetEndPoint("localhost:9000");
se->SetAnnotation(pinpoint::ANNOTATION_HTTP_URL, url);
se->SetAnnotation(pinpoint::ANNOTATION_HTTP_STATUS_CODE, status_code);
se->EndEvent();
```

### Custom Annotations

Define your own keys using high integer values to avoid conflicts with predefined keys:

```cpp
constexpr int32_t CUSTOM_USER_ID    = 10000;
constexpr int32_t CUSTOM_SESSION_ID = 10001;
constexpr int32_t CUSTOM_CACHE_HIT  = 10002;

span->SetAnnotation(CUSTOM_USER_ID, "user-123");
span->SetAnnotation(CUSTOM_SESSION_ID, "session-456");
span->SetAnnotation(CUSTOM_CACHE_HIT, 1);  // 1 = hit, 0 = miss
```

**Guideline**: Carefully sanitize annotations so that sensitive data (passwords, secrets, PII) is never recorded. The same applies to SQL bind values — pass
`"[REDACTED]"` rather than the real value when it may be sensitive.

---

## 6. Distributed Tracing and Context Propagation

To connect traces across services, Pinpoint propagates context using transport-specific headers.

### Trace Context Headers

Pinpoint uses the following headers for trace propagation:

```cpp
pinpoint::HEADER_TRACE_ID          // "Pinpoint-TraceID"
pinpoint::HEADER_SPAN_ID           // "Pinpoint-SpanID"
pinpoint::HEADER_PARENT_SPAN_ID    // "Pinpoint-pSpanID"
pinpoint::HEADER_SAMPLED           // "Pinpoint-Sampled"
pinpoint::HEADER_FLAG              // "Pinpoint-Flags"
pinpoint::HEADER_PARENT_APP_NAME   // "Pinpoint-pAppName"
pinpoint::HEADER_PARENT_APP_TYPE   // "Pinpoint-pAppType"
pinpoint::HEADER_PARENT_APP_NAMESPACE // "Pinpoint-pAppNamespace"
pinpoint::HEADER_PARENT_SERVICE_NAME  // "Pinpoint-pServiceName"
pinpoint::HEADER_HOST              // "Pinpoint-Host"
```

**The injected header set is conditional — do not assume every header is present.**
`InjectContext()` omits a header whose value is unset rather than writing an empty
string. A receiver that gets
`Pinpoint-pAppNamespace: ""` instead of no header at all breaks the trace when it
has a cluster namespace configured. Omitted when unset:

| Header | Written when |
|---|---|
| `Pinpoint-pServiceName` | the agent has a service name (`uid.version=v4`; v1/v3 omit it) |
| `Pinpoint-Host` | the span event has a destination (`SetDestination()`) |
| `Pinpoint-pAppNamespace` | `ClusterNamespace` is set ([Configuration](config.md#agent-configuration)) |

An unsampled or dead-span event writes only `Pinpoint-Sampled: s0`. A
`TraceContextWriter` implementation must therefore tolerate any subset of these keys.

### Server Side: Extracting Context

When receiving a request, pass a `TraceContextReader` to `NewSpan()`; it extracts
the upstream context if present and starts a new trace otherwise:

```cpp
HttpHeaderReader reader(req.headers);
auto span = agent->NewSpan("Server", req.path, req.method, reader);
```

### Client Side: Injecting Context

When making an outgoing call, create a span event for the call and inject the
trace context into the request headers through that event:

```cpp
void sendRequest(pinpoint::SpanPtr span) {
    httplib::Client cli("localhost", 8080);
    httplib::Headers headers;

    auto se = span->NewSpanEvent("outgoing-call",
                                 pinpoint::SERVICE_TYPE_CPP_HTTP_CLIENT);
    HttpHeaderReaderWriter writer(headers);
    se->InjectContext(writer);  // adds Pinpoint-* headers

    auto res = cli.Get("/target", headers);
    se->EndEvent();
}
```

### Implementing Custom Adapters

The carriers above are your own adapters over your HTTP library's header map.
Working implementations for `cpp-httplib` ship with the repository — read and copy
[`example/http_trace_context.h`](../example/http_trace_context.h):

| Class | Implements | Used for |
|---|---|---|
| `HttpHeaderReader` | `pinpoint::HeaderReader` (⊃ `TraceContextReader`) | `NewSpan(...)` context extraction and `RecordHeader()` |
| `HttpHeaderReaderWriter` | `pinpoint::HeaderReaderWriter` | the above plus `InjectContext()` on outbound calls |

To support a different framework or protocol, implement the same three methods
over your own header type:

- `std::optional<std::string_view> Get(std::string_view key) const` — the returned
  view must stay valid until the next call on this reader, so point into storage
  you own, never into a temporary.
- `void ForEach(std::function<bool(std::string_view, std::string_view)>) const` —
  iterate all headers; stop when the callback returns `false`.
- `void Set(std::string_view key, std::string_view value)` — writers only.

The same pattern applies to message queues, custom RPC frameworks, and binary
protocols by mapping trace keys to your own metadata format.

> **Header lookup must be case-insensitive.** The agent asks for the canonical
> spellings (`Pinpoint-TraceID`, ...), but proxies and HTTP/2 clients re-case
> header names. A reader backed by a case-sensitive `std::map` silently finds
> nothing and every request looks like a new transaction.

---

## 7. HTTP Request Tracing

### Tracing a Server Handler

[`example/server.cpp`](../example/server.cpp) is a complete, compiling
single-handler variant (an inline `make_span()` helper instead of a wrapper);
the pattern below wraps every handler once, which keeps the tracing out of
the business logic:

```cpp
#include "pinpoint/tracer.h"
#include "http_trace_context.h"

thread_local pinpoint::SpanPtr current_span;

httplib::Server::Handler wrap_handler(httplib::Server::Handler handler) {
    return [handler](const httplib::Request& req, httplib::Response& res) {
        auto agent = pinpoint::GlobalAgent();
        HttpHeaderReader req_reader(req.headers);
        auto span = agent->NewSpan("C++ Web Server", req.path, req.method, req_reader);

        auto end_point = req.get_header_value("Host");
        if (end_point.empty()) {
            end_point = req.local_addr + ":" + std::to_string(req.local_port);
        }
        span->SetRemoteAddress(req.remote_addr);
        span->SetEndPoint(end_point);
        span->RecordHeader(pinpoint::HTTP_REQUEST, req_reader);

        current_span = span;   // handlers reach the span without a parameter

        try {
            handler(req, res);
        } catch (const std::exception& e) {
            span->SetError("HandlerError", e.what());
            res.status = 500;
        }

        HttpHeaderReader res_reader(res.headers);
        span->RecordHeader(pinpoint::HTTP_RESPONSE, res_reader);
        span->SetStatusCode(res.status);
        span->SetUrlStat(req.matched_route, req.method, res.status);
        span->EndSpan();
        current_span = nullptr;
    };
}
```

### HTTP Tracing Helpers

The `helper` namespace bundles the recording steps above into single calls:

```cpp
// Server request: remote address, endpoint, and request headers in one call
pinpoint::helper::TraceHttpServerRequest(span, req.remote_addr,
                                        req.get_header_value("Host"), req_reader);

// Server response: status code, URL stat, and response headers
pinpoint::helper::TraceHttpServerResponse(span, req.matched_route, req.method,
                                          res.status, res_reader);

// Client side, on the span event representing the outbound call
pinpoint::helper::TraceHttpClientRequest(se, "api.example.com", "/users", req_reader);
pinpoint::helper::TraceHttpClientResponse(se, res.status, res_reader);
```

| Function | Description |
|---|---|
| `TraceHttpServerRequest(span, remote_addr, endpoint, header_reader)` | Sets remote address, endpoint, and records request headers |
| `TraceHttpServerRequest(span, remote_addr, endpoint, header_reader, cookie_reader)` | Same as above, plus records cookies |
| `TraceHttpServerRequest(span, remote_addr, endpoint, header_reader[, cookie_reader], query_string)` | Same as above, plus records the query string as `ANNOTATION_HTTP_PARAM` when `Http.Server.RecordRequestParam` is on (default off) |
| `FormatRequestParams(query_string)` | The `k=v&k=v` formatter used above (64 chars per key/value, 512 total) |
| `TraceHttpServerResponse(span, url_pattern, method, status_code, response_reader)` | Sets status code, URL stat, and records response headers |
| `TraceHttpClientRequest(span_event, host, url, header_reader)` | Sets endpoint, destination, and records request headers; the URL annotation is cut at its first `?` unless `Http.Client.RecordUrlQuery` is on |
| `TraceHttpClientRequest(span_event, host, url, header_reader, cookie_reader)` | Same as above, plus records cookies |
| `TraceHttpClientResponse(span_event, status_code, response_reader)` | Records status code and response headers |

### URL Statistics

```cpp
span->SetUrlStat("/users/:id", "GET", 200);
```

This collects statistics normalized by URL pattern, HTTP method, and response status code. Enable it with `Http.CollectUrlStat`.

The URL pattern is first-wins: once a non-empty pattern has been recorded on a span, later `SetUrlStat()` calls keep it and only refresh the method and status code. To replace a pattern deliberately (for example, to correct an early guess with the route that was eventually matched), use `ForceUrlStat()`:

```cpp
span->ForceUrlStat("/users/{id}", "GET", 200);
```

---

## 8. Database and Backend Instrumentation

Database, cache, and other backend calls are represented as span events with appropriate service types and annotations.

### Tracing SQL Queries

```cpp
void executeQuery(pinpoint::SpanPtr span,
                  const std::string& sql,
                  const std::vector<std::string>& params) {
    auto db_event = span->NewSpanEvent("SQL_SELECT");
    db_event->SetServiceType(pinpoint::SERVICE_TYPE_MYSQL_QUERY);
    db_event->SetEndPoint("mysql-server:3306");
    db_event->SetDestination("user_database");

    try {
        auto stmt = session->sql(sql);
        for (const auto& param : params) {
            stmt.bind(param);
        }
        stmt.execute();

        // Pass {} to record the SQL text alone. Sanitize bind values first:
        // with Sql.TraceBindValue on, SetSqlQuery formats and joins them.
        std::vector<pinpoint::SqlBindValue> bind_values(params.begin(), params.end());
        db_event->SetSqlQuery(sql, bind_values);

    } catch (const std::exception& e) {
        db_event->SetError("SQL_ERROR", e.what());
    }

    db_event->EndEvent();
}
```

`SqlBindValue` accepts null, boolean, signed and unsigned integer, floating-point,
and `std::string_view` values. Values are converted to text and joined with `", "`
until the configured bind-value size limit is reached; the rest are replaced by a
`...(<number of bind values>)` marker.

There is no length limit on the `sql` argument itself: the statement is normalized
whole and the full normalized text keys the SQL id/UID, so only the copy sent as
SQL metadata is abbreviated (see
[SQL Length Handling](config.md#sql-length-handling)).

### Supported Database Service Types

```cpp
pinpoint::SERVICE_TYPE_MYSQL_QUERY      // MySQL
pinpoint::SERVICE_TYPE_PGSQL_QUERY      // PostgreSQL
pinpoint::SERVICE_TYPE_ORACLE_QUERY     // Oracle
pinpoint::SERVICE_TYPE_MSSQL_QUERY      // SQL Server
pinpoint::SERVICE_TYPE_MONGODB_QUERY    // MongoDB
pinpoint::SERVICE_TYPE_CASSANDRA_QUERY  // Cassandra
```

### Recommendations

- Wrap DB access in helper methods so every query is traced consistently.
- Use the correct `SERVICE_TYPE_*` constant for the backend.
- Sanitize SQL text and parameters before recording — never log passwords or secrets.

---

## 9. Error Reporting and Stack Traces

### Setting Error Messages

Call `SetError` on either `Span` or `SpanEvent` to capture failures:

```cpp
// Simple error message
span->SetError("Something went wrong");

// Error with name and message
span->SetError("DatabaseError", "Connection timeout after 30s");

// For span events
span_event->SetError("QueryError", "Invalid SQL syntax");
```

Every `SetError` marks the whole transaction as failed, including one recorded
on a span event ([Contracts §9](api_contracts.md#9-error-recording-and-exception-buffering)).

### Recording an Error Without Failing the Transaction

`Span.IgnoreErrors` ([config.md](config.md#ignoring-errors-spanignoreerrors))
keeps matched errors out of the failure statistics while still recording them,
but it matches on an exact error name and a message substring — it cannot
express subclass or cause matching. `SetIgnoredError()` is the escape
hatch for a caller that evaluated such a rule itself:

```cpp
if (my_ignore_policy.matches(e)) {           // e.g. "any subclass of AppFault"
    span->SetIgnoredError("AppFault", e.what());
} else {
    span->SetError("AppFault", e.what());
}
```

The error is recorded exactly as `SetError` records it — the error name is
interned, the message is abbreviated to 256 bytes, and it appears on the span
in the UI — but `PSpan.err` is not set and the URL statistics entry is not
flagged as failed. `SpanEvent` has the chained overload
`SetIgnoredError(name, message, frames, causes)` with the same meaning for an
exception chain the caller supplies.

Prefer `Span.IgnoreErrors` when the rule fits it: the configured list is
reloadable and applies to every recording path, while this call moves the
decision into the application binary.

### Recording Stack Traces

Implement `CallStackReader` to capture and record stack traces. The call-stack overload is available on `SpanEvent`; for a span-level failure, set the span error and record the stack on the span event that represents the failed operation.

```cpp
class CppTraceCallStackReader : public pinpoint::CallStackReader {
public:
    void ForEach(std::function<void(std::string_view module,
                                    std::string_view function,
                                    std::string_view file,
                                    int line)> callback) const override {
        // Use your preferred stack trace library (cpptrace, backward-cpp, etc.)
        auto stack_trace = cpptrace::generate_trace();
        for (const auto& frame : stack_trace.frames) {
            callback(
                frame.module.c_str(),
                frame.function.c_str(),
                frame.filename.c_str(),
                frame.line
            );
        }
    }
};

// Usage
try {
    dangerousOperation();
} catch (const std::exception& e) {
    CppTraceCallStackReader stack_reader;
    span_event->SetError("OperationFailed", e.what(), stack_reader);
}
```

Frames are recorded only when `EnableCallstackTrace: true`.

### Exception Handling Pattern

```cpp
void handleRequest() {
    auto agent = pinpoint::GlobalAgent();
    auto span = agent->NewSpan("MyService", "/api/endpoint");

    try {
        processRequest(span);
        span->SetStatusCode(200);

    } catch (const ValidationException& e) {
        span->SetError("ValidationError", e.what());
        span->SetStatusCode(400);

    } catch (const std::exception& e) {
        // Record the stack on a span event; SetError on the span marks the
        // transaction as failed.
        CppTraceCallStackReader stack_reader;
        span->SetError("UnexpectedError", e.what());
        auto error_event = span->NewSpanEvent("unexpected_error");
        error_event->SetError("UnexpectedError", e.what(), stack_reader);
        error_event->EndEvent();
        span->SetStatusCode(500);

    } catch (...) {
        // C++ also permits exceptions that do not derive from std::exception.
        span->SetError("UnknownError", "A non-standard exception was thrown");
        span->SetStatusCode(500);
    }

    span->EndSpan();   // on every path
}
```

Record errors at the granularity that is useful — often on the specific span
event representing the failed operation — and end that event and the span so the
failure lands at a precise point in the timeline.

---

## 10. Asynchronous and Background Work

Tracing asynchronous or background tasks requires careful span lifecycle management.

### Using Existing Spans with Threads

Since `SpanPtr` is a shared pointer, you can hand it off to a worker thread — as
long as the original thread never touches it again ([Contracts §1](api_contracts.md#1-a-span-is-single-threaded)):

```cpp
void asyncWithThread(const httplib::Request& req, httplib::Response& res) {
    auto agent = pinpoint::GlobalAgent();
    auto span = agent->NewSpan("AsyncHandler", req.path);

    std::thread t([span]() {          // thread B owns the span from here on
        auto se = span->NewSpanEvent("outgoingRequest_thread");
        se->SetServiceType(pinpoint::SERVICE_TYPE_CPP_FUNC);
        outgoingRequest();
        se->EndEvent();
        span->EndSpan();
    });
    t.detach();                       // thread A never touches the span again
}
```

### Async Spans (Fire-and-Forget Work)

Use `Span::NewAsyncSpan()` to trace background tasks that run **concurrently
with** or continue after the original request:

```cpp
void safeAsyncOperation() {
    auto agent = pinpoint::GlobalAgent();
    auto span = agent->NewSpan("Service", "/endpoint");

    // Create the async child on the parent's own thread, before the parent ends
    auto async_span = span->NewAsyncSpan("async_work");

    std::thread([async_span]() {
        try {
            auto event = async_span->NewSpanEvent("work");
            performWork();
            event->EndEvent();
        } catch (const std::exception& e) {
            async_span->SetError("AsyncError", e.what());
        }
        async_span->EndSpan();
    }).detach();

    span->EndSpan();  // main request finishes immediately
}
```

### Guidelines

- Each async span must be **ended exactly once**.
- Ensure the original span outlives any span events created on it.
- Create the async span whether or not the parent is sampled, and call
  `InjectContext()` on its outbound calls as usual. An unsampled parent hands
  out an unsampled async child whose events write `Pinpoint-Sampled: s0`, so
  the downstream service does not start a trace of its own. The child records
  nothing and is not counted as a request
  ([Contracts §11](api_contracts.md#11-noop-and-unsampled-spans-are-deliberately-silent)).
- For long-running worker loops, create a **new span per iteration** rather than keeping a single span open indefinitely.

---

## 11. Sampling Policy

Tracing every request of every service costs overhead, bandwidth and storage.
Sampling collects a representative subset instead.

The agent uses **head-based sampling**: the decision is made when the **root
span** is created and propagated to all downstream services in the trace context
headers, so a distributed trace is collected or discarded as a whole — never
partially. A **new transaction** has no parent context; a **continue
transaction** arrives with the full inbound header set — a parseable
`Pinpoint-TraceID` plus `Pinpoint-SpanID` and `Pinpoint-pSpanID` — and follows
the parent's decision. A partial header set is a new transaction, not a
continued one ([API Contracts §12](api_contracts.md#12-continuing-an-inbound-trace-requires-three-headers)).

### Sampling Decision Flow

`NewSpan()` decides in this order:

| Condition | Transaction Type | Result |
|---|---|---|
| Agent disabled | — | NoopSpan (no tracing) |
| URL excluded | — | NoopSpan (no tracing) |
| Method excluded | — | NoopSpan (no tracing) |
| Parent says `Pinpoint-Sampled: s0` | Continue | UnsampledSpan — the child's own configuration is ignored |
| No trace ID, an unparseable one, or either id header missing | New | Apply the configured sampler |
| Parseable trace ID **and** `Pinpoint-SpanID` **and** `Pinpoint-pSpanID` | Continue | Sampled by default, subject to `ContinueThroughput` |

### Sampler Types

All three are configured under `Sampling.*` — see the
[Configuration Guide](config.md#sampling-configuration) for keys and ranges.

- **CounterSampler** (`Type: COUNTER`; `COUNTING` is an accepted alias) —
  samples 1 out of every N transactions with an atomic counter, starting with
  the first one:
  `CounterRate: 10` admits transactions 1, 11, 21, … `CounterRate: 1` samples
  everything (development), `10` samples 10%, `0` samples nothing.
- **PercentSampler** (`Type: PERCENT`) — samples a configured percentage,
  deterministic for a given call sequence and also starting with the first
  transaction: `PercentRate: 50` admits transactions 1, 3, 5, … `PercentRate`
  is clamped to `[0, 100]`, `100` always samples, and `0` (or anything that
  truncates to it, i.e. below `0.01`) samples nothing.
- **Throughput limiting** — wraps whichever base sampler is configured with
  per-second caps, enabled automatically when `NewThroughput` or
  `ContinueThroughput` is greater than `0` (`0` = unlimited). New transactions
  pass the base sampler first and then the limiter; continue transactions face
  only the limiter. This is the production-friendly option: it caps trace volume
  regardless of traffic spikes.

  The limiter is a **token bucket** on a monotonic clock: it holds up to
  `Throughput` tokens and refills at `Throughput` tokens per second, so an idle
  period buys at most one second of burst. It is
  not a fixed wall-clock window, which would let a spike straddling a second
  boundary through at twice the configured rate.

  A freshly built limiter starts empty and **fills from the moment it is
  built**, not from its first call. So an agent that idles a second before its
  first request admits a full `Throughput` burst, while one whose traffic starts
  immediately admits a single transaction and paces the rest at the refill
  interval. Either
  way a burst may exceed the stored tokens by one: a caller that finds the
  bucket empty with its next token already due takes it, as Guava does.

### Sampling Best Practices

- **Let the root service control sampling** — continue transactions follow the
  parent, and a `s0` decision suppresses the entire downstream call chain.
- **Use throughput limiting in production** — it protects the collector and
  storage from traffic spikes.
- **Check `span->IsSampled()` before expensive work** — skip heavy data
  collection (large payloads, detailed annotations) on unsampled traces, but
  never skip `InjectContext()` ([Contracts §11](api_contracts.md#11-noop-and-unsampled-spans-are-deliberately-silent)).

---

## 12. HTTP Filtering and Header Recording

### URL Filtering

Exclude URL patterns (health checks, static files, etc.) from tracing. Patterns support Ant-style wildcards: `?` matches one character, `*` matches any run of characters, and `**` matches across path segments. Neither `?` nor `*` crosses a `/`:

```yaml
Http:
  Server:
    ExcludeUrl:
      - "/health"
      - "/static/**"
      - "/**/*.css"
```

> A pattern must match the **whole** path, so it has to account for the leading
> `/`. A bare suffix pattern like `"*.css"` never matches `/static/main.css` —
> `*` cannot consume the `/` separators. Use `"/**/*.css"` for "any `.css` at
> any depth".

### HTTP Method Filtering

Exclude specific HTTP methods from being traced. This applies only when the span is created with the `method` overload of `NewSpan()`:

```yaml
Http:
  Server:
    ExcludeMethod:
      - "OPTIONS"
      - "HEAD"
```

### Header Recording

Configure which headers to capture for server-side and client-side separately:

```yaml
Http:
  Server:
    RecordRequestHeader:
      - "User-Agent"
      - "Referer"
    RecordResponseHeader:
      - "Content-Type"
  Client:
    RecordRequestHeader:
      - "User-Agent"
```

Use `"HEADERS-ALL"` to record all headers (debug only — may produce large payloads). Never record sensitive headers (`Authorization`, `Cookie`) in production.

In code, use `RecordHeader` with a `HeaderReader` implementation:

```cpp
HttpHeaderReader request_headers(req.headers);
span->RecordHeader(pinpoint::HTTP_REQUEST, request_headers);

HttpHeaderReader response_headers(res.headers);
span->RecordHeader(pinpoint::HTTP_RESPONSE, response_headers);
```

---

## 13. Troubleshooting

The [Troubleshooting Guide](troubleshooting.md) owns the full diagnostic
procedure — agent startup, collector connectivity, memory and CPU, and the
commands to run. This section covers only the failure modes whose cause is in
**your instrumentation code**, and where to look for each.

| Symptom | Instrumentation causes to rule out first |
|---|---|
| Spans missing entirely | `EndSpan()` not reached on some path (an early `return`, an exception — use the RAII guard in [Contracts §2](api_contracts.md#2-end-exactly-once-and-record-before-ending)). A span released without it is never sent. |
| Span appears, data missing | Recorded *after* `EndSpan()`/`EndEvent()`; every setter is a no-op past that point ([Contracts §2](api_contracts.md#2-end-exactly-once-and-record-before-ending)). Check the agent log for `span (event) is already finished`. |
| Wrong durations, odd nesting | Events ended out of LIFO order, or not at all — the log says `span event ended out of order` / `N span event(s) not ended by user code` ([Contracts §3](api_contracts.md#3-end-span-events-in-nesting-lifo-order)). |
| Deep call trees truncated | Depth/count overflow: `span event maximum depth/sequence exceeded` ([Contracts §5](api_contracts.md#5-event-depth-and-count-limits-overflow)). Create coarser events or raise the limits. |
| Traces break at a service boundary | `InjectContext()` skipped on the outbound call — including on unsampled spans, where skipping it makes downstream agents start a brand-new trace ([Contracts §11](api_contracts.md#11-noop-and-unsampled-spans-are-deliberately-silent)). Both sides must be wired: inject on the client, extract on the server ([§6](#6-distributed-tracing-and-context-propagation)). |
| Collector flooded with metadata | High-cardinality `operation` / `error_name` strings; put the variable part in an annotation instead ([Contracts §8](api_contracts.md#8-keep-operation-and-error-names-low-cardinality)). |
| Crashes or corrupt traces under load | A span used from more than one thread — the log says `span accessed from another thread`. Hand off completely, or use `NewAsyncSpan()` ([Contracts §1](api_contracts.md#1-a-span-is-single-threaded)). |

Set `Log.Level: "debug"`: the contract violations above are all logged, so the
agent log usually names the bug before you have to reason about it.

---

## Related Documentation

- [API Contracts](api_contracts.md) — the span/event/annotation rules the agent enforces
- [Configuration Guide](config.md) — every configuration option
- [Troubleshooting Guide](troubleshooting.md) — startup contract and diagnostics
- [C API Guide](instrument_c.md) — the same API for plain C
- API header: [`include/pinpoint/tracer.h`](../include/pinpoint/tracer.h)
- Examples: [`example/`](../example/) (`proxy.cpp`, `server.cpp`)
