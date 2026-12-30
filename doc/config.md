# Pinpoint C++ Agent — Configuration Guide

This document is a consolidated reference for all configuration options available in the Pinpoint C++ Agent (`pinpoint-cpp-agent`). Every option is listed once, in the table for its section, with its YAML key, environment variable, type and default.

---

## Configuration Methods & Precedence

The agent merges configuration from four sources. **Later sources override earlier ones:**

1. **Default Values** (lowest priority) — built-in defaults.
2. **YAML Configuration File** — a config file path or an inline YAML string (its top-level keys).
3. **Active Profile** — the file's `Profile.<name>` subtree selected by `ActiveProfile`; see [Profiles](#profiles).
4. **Environment Variables** (highest priority) — `PINPOINT_CPP_*` variables applied last.

Values are normalised (clamped into range) after the merge.

> **A [hot reload](#configuration-hot-reload) — and a [`ReloadAgentConfig()`](#reloading-from-yaml-reloadagentconfig) — keeps this precedence.** Environment variables are re-read on every load, so a value set by a `PINPOINT_CPP_*` variable is never taken over by the config file — not even when the file starts naming that key after the agent has started. Only options whose value came from the config file or the built-in default are updated by a reload.

### Profiles

One config file can carry per-environment overrides: a `Profile` map whose
entries are named subtrees holding the same keys as the top level.
`ActiveProfile` (`PINPOINT_CPP_ACTIVE_PROFILE`) names the subtree to apply on
top of the top-level keys; it is read from the environment first, then from
the file, before the file is loaded.

```yaml
ApplicationName: "MyApplication"
ActiveProfile: release          # or PINPOINT_CPP_ACTIVE_PROFILE=release
Sampling:
  Type: "PERCENT"
  PercentRate: 100              # base value
Profile:
  release:
    Sampling:
      PercentRate: 1            # wins over the base value when ActiveProfile is release
  local:
    Log:
      Level: debug
```

Keys are matched case-insensitively, as everywhere else. A key the agent does
not recognise — at the top level, inside a section, or inside a profile — is
logged as `unknown config key '<path>' is ignored` and skipped, so a misspelled
key is caught while the file is read rather than by its absence from the
`config:` dump. A profile name the file has no subtree for is logged as a
warning and ignored. A profile is inert without `ActiveProfile`. A
[hot reload](#configuration-hot-reload) re-reads `ActiveProfile` from the file,
so both a changed profile value and a switch to another profile take effect;
environment variables keep outranking the profile on every load.

### Method 1: YAML Configuration File

Create a `pinpoint-config.yaml` file and set its path:

```cpp
pinpoint::AgentOptions options;
options.config_file_path = "/path/to/pinpoint-config.yaml";
pinpoint::StartAgent(options);
```

Or set the path via environment variable:

```bash
export PINPOINT_CPP_CONFIG_FILE="/path/to/pinpoint-config.yaml"
```

### Method 2: Environment Variables

```bash
export PINPOINT_CPP_APPLICATION_NAME="MyApplication"
export PINPOINT_CPP_COLLECTOR_HOST="localhost"
export PINPOINT_CPP_LOG_LEVEL="info"
```

Or programmatically, before `StartAgent()`:

```cpp
setenv("PINPOINT_CPP_APPLICATION_NAME", "MyApplication", 1);
setenv("PINPOINT_CPP_COLLECTOR_HOST", "localhost", 1);
```

List-typed options accept **comma-separated values** in an environment variable:

```bash
export PINPOINT_CPP_HTTP_SERVER_RECORD_REQUEST_HEADER="Content-Type,User-Agent,X-Request-Id"
```

#### Customizing the environment variable prefix

All environment variable names use the `PINPOINT_CPP` prefix by default. Set `AgentOptions::env_prefix` to change it — the agent then reads `<prefix>_<suffix>` (e.g. `MYAPP_APPLICATION_NAME`). An empty prefix selects the default.

```cpp
pinpoint::AgentOptions options;
options.env_prefix = "MYAPP";   // read MYAPP_* instead of PINPOINT_CPP_*
```

### Method 3: Configuration String (Inline YAML)

```cpp
pinpoint::AgentOptions options;
options.config_yaml = R"(
    ApplicationName: "MyApplication"
    Collector:
      Host: "localhost"
    Sampling:
      Type: "PERCENT"
      PercentRate: 1
)";
pinpoint::StartAgent(options);
```

---

## Agent Configuration

| YAML Key | Environment Variable | Type | Default | Notes |
|---|---|---|---|---|
| `ApplicationName` | `PINPOINT_CPP_APPLICATION_NAME` | string | `""` | **Required.** Name of the monitored application. Max 24 chars for `UidVersion: v1`, otherwise max 254 chars. |
| `AgentName` | `PINPOINT_CPP_AGENT_NAME` | string | `""` | Optional human-readable label (max 255 chars; 254 for v4). Auto-generated as `<hostname>-<pid>` when omitted. |
| `UidVersion` | `PINPOINT_CPP_UID_VERSION` | string | `v4` | Agent self-identity (ObjectName) version: `v1`, `v3`, or `v4` (case-insensitive; empty → `v4`, as in the Java agent; an unknown value also falls back to `v4` and logs a warning). See [Identity Versions](#identity-versions). |
| `ServiceName` | `PINPOINT_CPP_SERVICE_NAME` | string | `""` | **Required for `UidVersion: v4` (the default)** (3–254 chars, `[a-zA-Z0-9._-]`); a missing or invalid value aborts agent startup. Unused for v1/v3. |
| `ApiKey` | `PINPOINT_CPP_API_KEY` | string | `""` | Optional for `UidVersion: v4`; sent as the gRPC `apikey` header only when set. Unused for v1/v3. Never logged in plaintext. |
| `ClusterNamespace` | `PINPOINT_CPP_CLUSTER_NAMESPACE` | string | `""` | Keeps this agent's traces apart from another Pinpoint cluster's, as the Java agent's `profiler.cluster.namespace` does. When set, outbound calls send it as `Pinpoint-pAppNamespace`, and an inbound request whose `Pinpoint-pAppNamespace` is a different value (an empty one included) starts a new trace instead of continuing the caller's. An inbound request without the header still continues. Empty: no header is sent and none is checked. Compared exactly, not trimmed. |
| `TraceIdVersion` | `PINPOINT_CPP_TRACE_ID_VERSION` | int | `1` | Version of the transaction ids this agent creates, as the Java agent's `profiler.traceid.version`: `1` or `2`. Any other value logs a warning and uses `1`. See [Transaction Id Versions](#transaction-id-versions). |
| `ActiveProfile` | `PINPOINT_CPP_ACTIVE_PROFILE` | string | `""` | Name of the `Profile.<name>` subtree applied over the top-level keys. See [Profiles](#profiles). Reloadable. |
| `Enable` | `PINPOINT_CPP_ENABLE` | bool | `true` | Set `false` to disable tracing without code changes. **`StartAgent()` then returns `false`** and installs no agent — that is the success path for a deliberate disable, not a failure. See [Disabling the Agent](troubleshooting.md#disabling-the-agent). Startup-only: read once when the agent is constructed, so a reload cannot start or stop tracing. |

> **Note:** The Pinpoint service type (formerly the `ApplicationType` YAML key) is no longer a configuration option. It is passed in code as `AgentOptions::app_type` and defaults to `APP_TYPE_CPP` (`1300`).

> **Agent id:** the agent id is not configurable. It is always auto-generated at startup as a 22-char URL-safe Base64 UUIDv7, so every process — including sibling pre-fork workers — gets a unique id. Use `AgentName` for a stable, human-readable label; it need not be unique. See the [Pre-fork Integration Guide](prefork.md).

### Transaction Id Versions

| `TraceIdVersion` | Id of a new transaction |
|---|---|
| `1` (default) | `<agent id>^<agent start time>^<sequence>` |
| `2` | `<base64url 22 chars>^2^0`: 16 bytes, epoch milliseconds (48 bits) and random (80 bits) |

The option decides only the ids this agent creates. An inbound id of either version is continued unchanged.

> **Before setting `2`:** upgrade the Collector and the Web to a version that supports V2 ids ([pinpoint#14955](https://github.com/pinpoint-apm/pinpoint/issues/14955), milestone 4.1.0), and do not roll them back after that. An older Collector stores a V2 span as a V1 id.

The Web shows a V2 id as 32 hex characters, while `GetTraceId()` and the `PtxId` log field keep `<base64url 22 chars>^2^0`. The Web finds the transaction by either.

### Identity Versions

`UidVersion` selects how the agent identifies itself to the Collector:

| | v1 | v3 | v4 (default) |
|---|---|---|---|
| `ApplicationName` max length | 24 | 254 | 254 |
| Agent id | auto Base64(UUIDv7) | same as v1 | auto Base64(UUIDv7) |
| `ServiceName` | not used | not used | **required** (3–254 chars) |
| `ApiKey` | not used | not used | optional |
| gRPC `protocol.version` header | 100 | 100 | 400 |
| gRPC `servicename` header | not sent | not sent | sent |
| gRPC `apikey` header | not sent | not sent | sent only when `ApiKey` is set |

v1 and v3 are identical on the wire (both `protocol.version=100`); they differ only in the `ApplicationName` length limit. A missing/invalid required value (`ApplicationName`, or `ServiceName` for v4) aborts agent startup (the agent degrades to a no-op). v4 is the default, as in the Java agent, so a deployment that has no `ServiceName` must set `UidVersion: v3` (or `v1`) explicitly.

Leading and trailing whitespace in `ApplicationName`, `AgentName`, `ServiceName` and `ApiKey` is trimmed before validation, as the Java agent does, so `ServiceName: "svc "` resolves to `svc`. A whitespace-only `ApiKey` counts as unset.

**Collector compatibility (v4):**

- v4 needs a Pinpoint 4.0.0+ Collector. Against an older Collector, set `UidVersion: v3`.
- With the Collector's service lookup on (the 4.0.0 default), `ServiceName` must already be registered as a service in the Web. For an unregistered name the Collector rejects the AgentInfo, and the agent keeps retrying with a `failed to register the agent: collector rejected it` error. The Collector drops that agent's spans and stats without closing the stream.
- With service lookup off (`pinpoint.collector.service.lookup.enabled=false`), the Collector puts all data in the `DEFAULT` service and skips the check. Set `ServiceName: DEFAULT` to match.

> **Note:** because the agent id is generated afresh on every startup, it changes across restarts. Use `AgentName` for a stable label.

---

## Logging Configuration

| YAML Key | Environment Variable | Type | Default | Notes |
|---|---|---|---|---|
| `Log.Level` | `PINPOINT_CPP_LOG_LEVEL` | string | `"info"` | `debug`, `info`, `warning` (`warn` is accepted as an alias), `error` (case-insensitive, surrounding whitespace ignored). An unrecognized value keeps the current level and logs a warning. |
| `Log.FilePath` | `PINPOINT_CPP_LOG_FILE_PATH` | string | `""` | Empty = stdout (all levels, including errors). Non-empty enables file logging with rotation. Supports the per-worker placeholder `%pid%`, which expands to the process id. A path that cannot be opened at startup falls back to stdout. A path that cannot be **reopened after a rotation** does not: the remaining lines are **dropped** and a single notice is written to `stderr` — the only one there will be — so that a broken log directory never pours the agent's diagnostics into the host's stdout. After `Shutdown()` a configured file logger keeps writing: a line logged by a straggler reopens the file in append mode, so what an overrunning teardown records on its way out is still in the file. Only the stdout-only configuration goes silent after `Shutdown()`. |
| `Log.MaxFileSize` | `PINPOINT_CPP_LOG_MAX_FILE_SIZE` | int | `10` | Max log file size in MB before rotation. |
| `Log.MaxBackups` | `PINPOINT_CPP_LOG_MAX_BACKUPS` | int | `1` | Rotated files kept beside the live one, newest first: `<FilePath>.1` … `<FilePath>.MaxBackups`. Each rotation shifts them down one index and deletes the oldest, so the log costs at most `MaxFileSize x (MaxBackups + 1)` on disk. Values below 1 are clamped to 1. |

`LogLevel` is accepted as a legacy top-level YAML alias for `Log.Level`. Prefer `Log.Level`; when both are present, `Log.Level` wins.

> **Host log pipeline:** to send the agent's own log lines to a logger the host
> already owns (nginx `error_log`, an application logger) instead of
> `Log.FilePath`/stdout, set `AgentOptions::log_sink` (C++) or
> `pt_agent_options_set_log_sink()` (C) before starting the agent. A sink
> replaces the built-in sinks, so lines are not duplicated, and the settings
> above then apply to nothing. Read the callback contract in the header first:
> the sink must not block, must be thread-safe, and must not start, stop or
> reload the agent; a line the agent would log from inside the sink is
> dropped, and once shutdown returns no call into the sink is still in
> flight.

> **Multi-process hosts:** the built-in size rotation is not safe when several
> worker processes share one log file — use the `%pid%` placeholder to give
> each worker its own file (e.g.
> `FilePath: "/var/log/pinpoint/agent-%pid%.log"`). See the
> [Pre-fork Integration Guide](prefork.md).

---

## Collector Configuration

| YAML Key | Environment Variable | Type | Default | Notes |
|---|---|---|---|---|
| `Collector.Host` | `PINPOINT_CPP_COLLECTOR_HOST` | string | `""` | **Required.** Pinpoint Collector hostname or IP. |
| `Collector.AgentPort` | `PINPOINT_CPP_COLLECTOR_AGENT_PORT` | int | `9991` | gRPC port for agent metadata. Valid range: `1`-`65535`. |
| `Collector.SpanPort` | `PINPOINT_CPP_COLLECTOR_SPAN_PORT` | int | `9993` | gRPC port for span data. Valid range: `1`-`65535`. |
| `Collector.StatPort` | `PINPOINT_CPP_COLLECTOR_STAT_PORT` | int | `9992` | gRPC port for statistics data. Valid range: `1`-`65535`. |
| `Collector.SpanBatch.Size` | `PINPOINT_CPP_SPAN_BATCH_SIZE` | int | `20` | Min `1`. Max spans collected per send batch. |
| `Collector.SpanBatch.FlushIntervalMs` | `PINPOINT_CPP_SPAN_BATCH_FLUSH_INTERVAL_MS` | int | `1000` | Min `1`. Span batch flush interval in milliseconds. |
| `Collector.SpanBatch.CollectDeadlineMs` | `PINPOINT_CPP_SPAN_BATCH_COLLECT_DEADLINE_MS` | int | `500` | Min `0`. Deadline for collecting a batch before send. |
| `Collector.SpanBatch.MaxConcurrentRequests` | `PINPOINT_CPP_SPAN_BATCH_MAX_CONCURRENT_REQUESTS` | int | `10` | Min `1`. Max concurrent span-send requests. |
| `Collector.AgentInfo.RefreshIntervalMs` | `PINPOINT_CPP_AGENT_INFO_REFRESH_INTERVAL_MS` | int | `86400000` | AgentInfo refresh interval in milliseconds. |
| `Collector.AgentInfo.SendRetryIntervalMs` | `PINPOINT_CPP_AGENT_INFO_SEND_RETRY_INTERVAL_MS` | int | `3000` | Retry interval for sending AgentInfo. |
| `Collector.AgentInfo.MaxTryPerAttempt` | `PINPOINT_CPP_AGENT_INFO_MAX_TRY_PER_ATTEMPT` | int | `3` | Max send attempts per AgentInfo refresh. |

> **Deprecated aliases.** The earlier keys `Collector.GrpcHost`, `Collector.GrpcAgentPort`, `Collector.GrpcSpanPort`, `Collector.GrpcStatPort` (env `PINPOINT_CPP_GRPC_HOST`, `PINPOINT_CPP_GRPC_AGENT_PORT`, `PINPOINT_CPP_GRPC_SPAN_PORT`, `PINPOINT_CPP_GRPC_STAT_PORT`) are still honored as a fallback for backward compatibility, but are deprecated. Prefer the `Collector.Host` / `Collector.*Port` keys above; when both are set, the preferred key wins.

---

## gRPC Transport Configuration

The agent exposes gRPC transport options under `Grpc`. Defaults use plaintext channels, 30s/60s keepalive, and 4MiB message limits. gRPC request deadlines are not configurable: request-style calls use a fixed 5000ms deadline, and the stat stream has no deadline.

### TLS

| YAML Key | Environment Variable | Type | Default | Notes |
|---|---|---|---|---|
| `Collector.Grpc.SslEnable` | `PINPOINT_CPP_GRPC_SSL_ENABLE` | bool | `false` | Enables TLS credentials for all gRPC channels. |
| `Collector.Grpc.TrustCertFilePath` | `PINPOINT_CPP_GRPC_SSL_TRUST_CERT_FILE_PATH` | string | `""` | PEM trust certificate path used by TLS credentials. |
| `Collector.Grpc.RootCertFilePath` | `PINPOINT_CPP_GRPC_SSL_ROOT_CERT_FILE_PATH` | string | `""` | Alias for gRPC root certificate path. `TrustCertFilePath` takes precedence when both are set. |

### Channel Options

| YAML Key | Environment Variable | Type | Default | Notes |
|---|---|---|---|---|
| `Collector.Grpc.KeepAliveTimeMs` | `PINPOINT_CPP_GRPC_KEEPALIVE_TIME_MS` | int | `30000` | Maps to `GRPC_ARG_KEEPALIVE_TIME_MS`. |
| `Collector.Grpc.KeepAliveTimeoutMs` | `PINPOINT_CPP_GRPC_KEEPALIVE_TIMEOUT_MS` | int | `60000` | Maps to `GRPC_ARG_KEEPALIVE_TIMEOUT_MS`. |
| `Collector.Grpc.KeepAlivePermitWithoutCalls` | `PINPOINT_CPP_GRPC_KEEPALIVE_PERMIT_WITHOUT_CALLS` | bool | `false` | Maps to `GRPC_ARG_KEEPALIVE_PERMIT_WITHOUT_CALLS`. |
| `Collector.Grpc.MaxSendMessageSize` | `PINPOINT_CPP_GRPC_MAX_SEND_MESSAGE_SIZE` | int | `4194304` | Maps to `GRPC_ARG_MAX_SEND_MESSAGE_LENGTH`. `-1` means unlimited. Keep it at or below the collector's inbound limit: a request over either limit is refused whole, with every span in it. The span batch sender measures each batch against this option before sending it; a batch over the limit is sent as several requests, each within it, and a single span chunk over the limit on its own cannot be sent at all and is dropped, with a throttled `span dropped: ... exceeds Collector.Grpc.MaxSendMessageSize` warning naming its transaction id and span id. The stats stream measures its URL-stat messages the same way: a send over the limit (every tick retained through a stats outage goes out at once) is written as several messages, back to back, and the shutdown flush splits within its one 500 ms budget; an entry over the limit on its own is dropped with a throttled `url stat entry dropped: ... exceeds Collector.Grpc.MaxSendMessageSize` warning naming its URL. With `-1` nothing is measured. |
| `Collector.Grpc.MaxReceiveMessageSize` | `PINPOINT_CPP_GRPC_MAX_RECEIVE_MESSAGE_SIZE` | int | `4194304` | Maps to `GRPC_ARG_MAX_RECEIVE_MESSAGE_LENGTH`. `-1` means unlimited. |
| `Collector.Grpc.SenderQueueSize` | `PINPOINT_CPP_GRPC_SENDER_QUEUE_SIZE` | int | `1000` | Valid range: `1`-`65536`. Applied to metadata queue. Span still uses `Span.QueueSize`; agent/stat have no separate C++ sender queue. |
| `Collector.Grpc.ChannelMaxAgeMs` | `PINPOINT_CPP_GRPC_CHANNEL_MAX_AGE_MS` | int | `0` | Channel rotation. A channel older than this (jittered by ±10%) is replaced by a freshly connected one the next time its worker is about to send. Long-lived ping, stat and command streams close through their normal safe path when the channel becomes due, even when `StreamMaxAgeMs` is disabled, so the worker can rotate before reopening. The old channel is kept until every call still on it has finished, and it is kept as-is if the new one cannot become READY within 3s. Enabling it also gives every channel its own TCP connection (`GRPC_ARG_USE_LOCAL_SUBCHANNEL_POOL`), since gRPC's default connection sharing between channels to the same address would make the replacement reuse the old connection; the agent, metadata and command channels then no longer share one connection to the agent port. `0` (or negative) disables. |
| `Collector.Grpc.StreamMaxAgeMs` | `PINPOINT_CPP_GRPC_STREAM_MAX_AGE_MS` | int | `0` | Maximum lifetime (jittered by ±10%) of the long-lived ping, stat and command streams. An expired ping/stat stream is closed between writes and reopened; the command stream is given a deadline and reopened immediately when it expires. `0` (or negative) disables. |
| `Collector.Grpc.IdleTimeoutMs` | `PINPOINT_CPP_GRPC_IDLE_TIMEOUT_MS` | int | `0` | Maps to `GRPC_ARG_CLIENT_IDLE_TIMEOUT_MS`: how long a channel may go without an RPC before gRPC drops it to `IDLE`, closing its connection and stopping its keepalive pings. `0` (or negative) disables, which is the default: a quiet channel keeps its connection, so the next send neither reconnects nor waits out a backoff. A positive value below gRPC's 1s minimum is raised to `1000`. |
| `Collector.Grpc.Compression` | `PINPOINT_CPP_GRPC_COMPRESSION` | string | `gzip` | `gzip` or `none` (case-insensitive, surrounding whitespace ignored; a blank value means `gzip`, and anything else falls back to `gzip` with a warning). Compresses each `SendSpanBatch` request and the `SendAgentStat` stream; agent, metadata and command RPCs are never compressed. gRPC sends a message uncompressed when gzip does not shrink it. If the collector answers gzip with `UNIMPLEMENTED` (no gzip decompressor), the agent warns once and sends that data uncompressed from then on; what was already sent compressed (a few span batches, one stat message) is lost. Covers the Java agent's `profiler.transport.grpc.span.batch-sender.compression` and `profiler.transport.grpc.stat.sender.compression`. |

The same `Grpc` channel options are applied to the agent, metadata, span, and stat gRPC channels. Both renewal options exist for collectors behind an L4 load balancer or scaled out in Kubernetes: without them an agent stays pinned to the backend it first connected to and new collector instances receive no traffic from already-running agents. They can be enabled independently: channel renewal also cycles the long-lived ping, stat, and main command streams that would otherwise pin their old channels, while stream renewal can recycle those RPCs without replacing their channel. Each of the agent's channels rotates independently, and the jitter keeps a fleet of agents from reconnecting in lockstep. Independently of both settings, a ping or stat stream whose writes keep timing out while the channel itself stays healthy (an intermediary keeps HTTP/2 keepalive satisfied but the collector backend behind it has stopped reading) forces one rotation of that channel once several consecutive timeouts have accumulated over a sustained period; the replacement gets its own TCP connection even when `ChannelMaxAgeMs` is `0`, so the agent moves off the stalled backend instead of reopening the stream on it forever. A completed write resets the count.

---

## Stat Configuration

| YAML Key | Environment Variable | Type | Default | Notes |
|---|---|---|---|---|
| `Stat.Enable` | `PINPOINT_CPP_STAT_ENABLE` | bool | `true` | Enable/disable system statistics collection. |
| `Stat.BatchCount` | `PINPOINT_CPP_STAT_BATCH_COUNT` | int | `6` | Number of stat batches collected before sending. Valid range: `1`-`100`. |
| `Stat.BatchInterval` | `PINPOINT_CPP_STAT_BATCH_INTERVAL` | int | `5000` | Interval between collections in milliseconds. Valid range: `1000`-`10000`; a value outside it falls back to the default. Also the timer of the URL statistics send worker (see [HTTP configuration](#http-configuration)): a completed URL stat tick is sent immediately, and this is the ceiling on how late the last tick is closed once traffic stops. |

What the collector receives in each `PAgentStat` row, since the C++ agent has no JVM to report on:

- **Memory** is the process's **resident** memory, not a JVM heap: `jvmMemoryHeapUsed` is the current resident set (`VmRSS` on Linux, Mach `resident_size` on macOS) and `jvmMemoryHeapMax` is the resident **high-water mark** (`VmHWM` / `resident_size_max`). Both are process-wide totals — code, stacks and mapped files included — so the Inspector's "Heap Usage" chart reads as process memory growth, and `Max` is the largest resident set the process has ever held rather than a configured limit. Neither value counts address space that was only reserved.
- **Non-heap and GC** (`jvmMemoryNonHeapUsed`, `jvmMemoryNonHeapMax`, `jvmGcOldCount`, `jvmGcOldTime`) are **not collected** and travel as **`-1`**, the uncollected sentinel. `gcType` is always `JVM_GC_TYPE_UNKNOWN`. They cannot simply be omitted: they are proto3 implicit-presence scalars, so an unset field arrives at the collector as `0` and would be stored and plotted as a real measurement.
- **`collectInterval`** is the interval **actually measured** since the previous collection, not `Stat.BatchInterval` — a collect tick delayed by load reports the longer period it really covered. CPU load in the same row is computed over that same measured period.

---

## Sampling Configuration

| YAML Key | Environment Variable | Type | Default | Range / Notes |
|---|---|---|---|---|
| `Sampling.Type` | `PINPOINT_CPP_SAMPLING_TYPE` | string | `"COUNTER"` | `"COUNTER"` or `"PERCENT"` (case-insensitive, surrounding whitespace ignored). `"COUNTING"` is accepted as an alias for `"COUNTER"`. An unrecognised value logs a warning and falls back to `"COUNTER"`. |
| `Sampling.CounterRate` | `PINPOINT_CPP_SAMPLING_COUNTER_RATE` | int | `1` | Sample 1/N transactions, starting with the first one. `0` = disable. |
| `Sampling.PercentRate` | `PINPOINT_CPP_SAMPLING_PERCENT_RATE` | double | `100` | `0` or below = never sample (percent sampling off); values above `100` become `100` = always sample. A positive rate below `0.01` truncates to `0`, so it never samples either — the agent logs a warning for it. |
| `Sampling.NewThroughput` | `PINPOINT_CPP_SAMPLING_NEW_THROUGHPUT` | int | `0` | Target TPS for new transactions. `0` = unlimited. |
| `Sampling.ContinueThroughput` | `PINPOINT_CPP_SAMPLING_CONTINUE_THROUGHPUT` | int | `0` | Target TPS for continuing transactions. `0` = unlimited. |

Throughput limiting is not a separate `Sampling.Type`; it is enabled automatically when `NewThroughput` or `ContinueThroughput` is greater than `0`. How the samplers behave, and how the decision propagates across services, is described in [Instrumentation Guide §11](instrument.md#11-sampling-policy).

> Out-of-range values are automatically normalised (clamped) by the agent during `make_config()`.

### Counter sampling phase

The counter is tested **before** it is incremented, so the first transaction after startup — or after a config reload that changes `Sampling.*`, which rebuilds the sampler — is always sampled, then every Nth one after it: `CounterRate: 10` samples transactions 1, 11, 21, … Sampling the Nth transaction first instead would hide the very first request, which is what a low-traffic service or a manual smoke test usually looks at.

### PercentRate truncates

`PercentRate` is stored internally as hundredths of a percent, and the conversion **truncates**. A configured `0.29` therefore samples 0.28%.

The practical effect is nil for an integer rate (`1.0`, `10.0`, `100.0` are exact) and at most one hundredth of a percentage point otherwise — the resolution of the setting itself. `0.01` is the smallest rate that still samples; anything positive below it truncates to `0` and samples nothing. The agent logs a warning in that case, since an operator who typed a rate meant to get some sampling.

`PercentRate: 0` — or any negative value — means **never sample**, not "sample a little". Releases up to and including v2.0.0 raised `0` to `0.01`; see the [changelog](../CHANGELOG.md).

The *phase*: the sampler admits on a remainder in `(0, rate]`, so `PercentRate: 50` samples transactions 1, 3, 5, … and the first transaction after startup — or after a config reload that changes `Sampling.*` — is always sampled. `PercentRate: 100` is short-circuited to always-sample.

---

## Span Configuration

| YAML Key | Environment Variable | Type | Default | Range / Notes |
|---|---|---|---|---|
| `Span.QueueSize` | `PINPOINT_CPP_SPAN_QUEUE_SIZE` | int | `1024` | Valid range: `1`-`65536`. |
| `Span.MaxEventDepth` | `PINPOINT_CPP_SPAN_MAX_EVENT_DEPTH` | int | `64` | Min `2`. `-1` = unlimited. The allowance is **`MaxEventDepth + 1` nesting levels**, not `MaxEventDepth`: the limit is compared against the events already on the stack, so the event landing one level past it is still recorded and the next one overflows. |
| `Span.MaxEventSequence` | `PINPOINT_CPP_SPAN_MAX_EVENT_SEQUENCE` | int | `5000` | Min `4`. `-1` = unlimited — every ended event keeps a small handle object alive until the span ends (a few hundred bytes each), so a very long-lived span with unlimited events grows without bound. |
| `Span.EventChunkSize` | `PINPOINT_CPP_SPAN_EVENT_CHUNK_SIZE` | int | `20` | Min `1`. Events per transmission chunk. |
| `Span.IgnoreErrors` | `PINPOINT_CPP_SPAN_IGNORE_ERRORS` | list of `{ Name, MessageContains }` | empty | Errors matching a rule are still reported (`exceptionInfo`) but do not mark the transaction as failed. See below. |
| `Span.ErrorMark` | `PINPOINT_CPP_SPAN_ERROR_MARK` | list&lt;string&gt; | empty (= all) | Which error causes may fail a transaction: `exception`, `http-status`, `sql`. Empty means every cause. See below. |
| `Span.ErrorMarkExclude` | `PINPOINT_CPP_SPAN_ERROR_MARK_EXCLUDE` | list&lt;string&gt; | empty | Causes removed from `Span.ErrorMark`. Exclusion wins. See below. |

> Negative or invalid values are coerced to safe defaults during `make_config()`.

### Ignoring Errors (`Span.IgnoreErrors`)

Typical use is keeping 4xx-style business
exceptions out of the failure statistics while still recording them.

Each rule has two optional fields; an omitted field matches anything, and the
two are **ANDed** within a rule. Rules are ORed: an error is ignored when any
rule matches. A rule with neither field set is dropped at load time (it would
silence every error) with a warning.

| Field | Matching |
|---|---|
| `Name` | Exact match against the error name passed to `SetError(name, message)`. |
| `MessageContains` | Substring (case-sensitive) of the error message. |

```yaml
Span:
  IgnoreErrors:
    - Name: "NotFound"                        # any NotFound, whatever the message
    - MessageContains: "canceled by client"   # any error whose message contains it
    - Name: "HttpError"                       # both must match
      MessageContains: "404"
```

The environment variable takes the same list flattened to comma-separated
`<name>[@<message substring>]` entries; a leading `@` makes a message-only
rule:

```
PINPOINT_CPP_SPAN_IGNORE_ERRORS="NotFound,@canceled by client,HttpError@404"
```

Both `Span.SetError()` and `SpanEvent.SetError()` honour the list, so an
ignored error recorded on a span event neither sets `PSpan.err` nor flags the
URL statistics entry as failed. `Span.SetStatusCode()` is unaffected — it
carries no error name or message. Matching against a nested or causing error
is not supported.

### Error Causes (`Span.ErrorMark`, `Span.ErrorMarkExclude`)

`PSpan.err` is a **bitmask of error causes**, not a boolean, so the server can
tell *why* a transaction failed. The bit values are:

| Cause | Configuration name | Bit | Set by |
|---|---|---|---|
| `UNKNOWN` | *(not selectable)* | `1` | nothing in this agent — reserved for a failure with no cause attached |
| `EXCEPTION` | `exception` | `2` | `Span.SetError()`, `SpanEvent.SetError()` |
| `HTTP_STATUS` | `http-status` | `4` | `Span.SetStatusCode()` with a code matching `Http.Server.StatusCodeErrors` |
| `SQL` | `sql` | `8` | more than `Sql.ErrorCount` SQL statements in one transaction |

Causes accumulate: a request that threw *and* returned 503 reports `err = 6`.

These two keys select which causes are allowed to fail a transaction.
`Span.ErrorMark` is the allow-list — **empty means every cause** — and
`Span.ErrorMarkExclude` is then subtracted from it, so exclusion wins when
a cause appears in both. A cause that is not enabled records **nothing**: the
error is still reported as `exceptionInfo` and the status code is still
annotated, only the transaction is not marked failed (and its URL statistics
entry is not flagged). `UNKNOWN` is always enabled whatever the two lists say,
which is why it has no configuration name.

Names are trimmed and matched case-insensitively; an unrecognised name is
warned about and ignored, leaving the rest of the list in force.

```yaml
Span:
  ErrorMarkExclude: [http-status]   # a 5xx is not by itself a failed transaction
```

The environment variables take the same list comma-separated:

```
PINPOINT_CPP_SPAN_ERROR_MARK_EXCLUDE="http-status,sql"
```

Leaving both keys unset enables every cause. There is no single switch that
turns error marking off wholesale; exclude the causes individually instead.

---

## HTTP Configuration

### URL Statistics

| YAML Key | Environment Variable | Type | Default | Notes |
|---|---|---|---|---|
| `Http.CollectUrlStat` | `PINPOINT_CPP_HTTP_COLLECT_URL_STAT` | bool | `false` | Enable URL statistics collection. |
| `Http.UrlStatLimit` | `PINPOINT_CPP_HTTP_URL_STAT_LIMIT` | int | `1000` | Max unique URL stat keys tracked per 30-second tick. `0` records none; a value outside `0`-`10000` falls back to the default. A URL pattern longer than 1024 bytes is kept abbreviated (its first 1024 bytes plus `...(<length>)`). |
| `Http.UrlStatQueueSize` | `PINPOINT_CPP_HTTP_URL_STAT_QUEUE_SIZE` | int | `1024` | Max URL stat records buffered per request-thread queue shard (16 shards) while waiting for aggregation, which runs every 10 ms; records beyond it are dropped. Valid range `1`–`65536`; out-of-range values fall back to the default. The bound is per shard, so one thread can buffer 1024 and the process up to 16 × 1024. |
| `Http.UrlStatEnableTrimPath` | `PINPOINT_CPP_HTTP_URL_STAT_ENABLE_TRIM_PATH` | bool | `false` | Trim the recorded URL to `UrlStatTrimPathDepth` leading segments plus `*`. **Off by default: a recorded URI template is aggregated verbatim. Turn it on only if the caller can pass nothing but the raw request URL** — see the note below. |
| `Http.UrlStatTrimPathDepth` | `PINPOINT_CPP_HTTP_URL_STAT_TRIM_PATH_DEPTH` | int | `3` | Number of leading path segments kept during normalisation; a trimmed path gets a `*` suffix (depth `1`: `/api/users` → `/api/*`; depth `2`: `/api/v1/users` → `/api/v1/*`). A path with no more segments than the depth is kept as-is, so depth `3` keeps `/api/users/123` and trims only from the fourth segment (`/api/users/123/comments` → `/api/users/123/*`). Values below `1` are treated as `1`. Requires `UrlStatEnableTrimPath: true`. |
| `Http.UrlStatMethodPrefix` | `PINPOINT_CPP_HTTP_URL_STAT_METHOD_PREFIX` | bool | `false` | Prefix URL stat key with the HTTP method and a space (e.g., `GET /api/users`). |

URL statistics are bucketed into fixed 30-second **ticks** and reported per
`(url, tick)`. **Only completed ticks are sent**: the tick still being collected
stays in the agent until it is closed, so one tick is never split across two
messages — a split would report a separate maximum and average for each half.
A tick is closed either by the first request of a newer tick or, if none
arrives, by the send timer once the tick's 30-second window has elapsed, so an
agent whose traffic stops still reports its last tick. **A completed tick is
sent as soon as it is closed**, not on the next timer expiry. The send timer
itself has no key of its own: it follows `Stat.BatchInterval` (default 5 s), so
under traffic a tick leaves within milliseconds of its boundary and after
traffic stops the last tick is closed within one `Stat.BatchInterval`. **A
send with no completed tick sends no message at all**, so an idle agent puts
nothing on the stats stream. The one exception is agent shutdown, which
flushes the tick in progress rather than dropping it.

A request recorded without a URL is aggregated under the key `/NULL` rather than an empty string.

#### Turn trimming on only when you pass a raw URL

Trimming exists for one case only: instrumentation that can report nothing but
the **raw request URL**, where every path parameter would otherwise become its
own URL stat key and exhaust `Http.UrlStatLimit`. Set
`Http.UrlStatEnableTrimPath: true` (and pick a depth) only then.

If your instrumentation reports a **URL pattern** (a route template such as
`/api/users/{id}`), that normalisation has already happened once and trimming
would apply it again, discarding the route you deliberately passed — at the
default depth `3` a four-segment template `/api/v1/users/{id}` became
`/api/v1/users/*`. That is why trimming is **off by default**: a recorded URI
template is aggregated verbatim.

Rule of thumb: **URL pattern in → leave it `false`; raw URL in → set it `true`.**

> **Breaking change — URL stat aggregation keys.** `Http.UrlStatEnableTrimPath`
> used to default to `true` at depth `3`. A caller that passes raw URLs and
> relied on the default now gets one key per distinct path and will hit
> `Http.UrlStatLimit` sooner; set `Http.UrlStatEnableTrimPath: true` explicitly
> to keep the previous keys. A caller that passes URI templates gets its
> routes back unchanged, and any dashboard pinned to a trimmed key such as
> `/api/v1/users/*` sees that series go flat while the template appears as a
> new one.

### Server-side Tracing

| YAML Key | Environment Variable | Type | Default |
|---|---|---|---|
| `Http.Server.StatusCodeErrors` | `PINPOINT_CPP_HTTP_SERVER_STATUS_CODE_ERRORS` | list&lt;string&gt; | `["5xx"]` |
| `Http.Server.ExcludeUrl` | `PINPOINT_CPP_HTTP_SERVER_EXCLUDE_URL` | list&lt;string&gt; | `[]` |
| `Http.Server.ExcludeMethod` | `PINPOINT_CPP_HTTP_SERVER_EXCLUDE_METHOD` | list&lt;string&gt; | `[]` |
| `Http.Server.RecordRequestHeader` | `PINPOINT_CPP_HTTP_SERVER_RECORD_REQUEST_HEADER` | list&lt;string&gt; | `[]` |
| `Http.Server.RecordRequestCookie` | `PINPOINT_CPP_HTTP_SERVER_RECORD_REQUEST_COOKIE` | list&lt;string&gt; | `[]` |
| `Http.Server.RecordResponseHeader` | `PINPOINT_CPP_HTTP_SERVER_RECORD_RESPONSE_HEADER` | list&lt;string&gt; | `[]` |
| `Http.Server.ProxyUserHeaderNames` | `PINPOINT_CPP_HTTP_SERVER_PROXY_USER_HEADER_NAMES` | list&lt;string&gt; | `[]` |
| `Http.Server.ProxyHeaderEnable` | `PINPOINT_CPP_HTTP_SERVER_PROXY_HEADER_ENABLE` | bool | `true` |
| `Http.Server.RecordRequestParam` | `PINPOINT_CPP_HTTP_SERVER_RECORD_REQUEST_PARAM` | bool | `false` |
| `Http.Server.RealIpHeader` | `PINPOINT_CPP_HTTP_SERVER_REAL_IP_HEADER` | list&lt;string&gt; | `["X-Forwarded-For", "X-Real-Ip"]` |
| `Http.Server.RealIpEmptyValue` | `PINPOINT_CPP_HTTP_SERVER_REAL_IP_EMPTY_VALUE` | string | `""` |

`RealIpHeader` is the ordered list of request headers the client address
(`remoteAddr`) is taken from. The first header present whose value yields a
usable address wins. A header named `Forwarded` (RFC 7239) is parsed for its
`for=` token, with a trailing `:port` removed; every other header contributes
its first comma-separated hop. `RealIpEmptyValue` names a placeholder value: a
candidate equal to it (case-insensitive, typically `unknown`) is skipped. When
no header yields an address the socket address is recorded, port stripped.

**The default trusts `X-Forwarded-For`, then `X-Real-Ip`.** Set
`RealIpHeader: []` to trust none, or list your edge's header first
(`CF-Connecting-IP`, `True-Client-IP`, `Forwarded`). Reloadable.

`RecordRequestParam`: when on, the query string passed to
`helper::TraceHttpServerRequest(..., query_string)` is recorded as annotation
41 (`ANNOTATION_HTTP_PARAM`) — `k=v&k=v`, percent-decoded, each key and value
cut to 64 characters and the whole string to 512, with `...` marking every cut.
**Off by default**, because query strings routinely carry tokens, session ids
and user ids. Reloadable.

`ProxyHeaderEnable: false` stops the agent reading any
proxy header — `Pinpoint-ProxyApache`, `-ProxyNginx`, `-ProxyApp` and the user
names below alike — so no proxy annotation is recorded. Emptying
`ProxyUserHeaderNames` switches off only the user type.

`ProxyUserHeaderNames` names the request headers that carry a *user-defined*
proxy header — a proxy that writes the Pinpoint proxy format under a header
name of its own instead of `Pinpoint-ProxyApache` / `-ProxyNginx` /
`-ProxyApp`. It is empty by default: nothing is read
until a name is listed. Each configured name that is present on a request
records its own proxy annotation under type code 4, labelled with the header
name it was read from.

```yaml
Http:
  Server:
    ProxyUserHeaderNames: ["Pinpoint-ProxyUser", "X-Edge-Proxy"]
```

The value's own shape decides how its `t=` is read — microseconds, plain
milliseconds, or nginx's `seconds.milliseconds` — because the header may have
been written by any of the three proxies. The three fixed header names
(`Pinpoint-ProxyApache`, `Pinpoint-ProxyNginx`, `Pinpoint-ProxyApp`) are always
read and need no configuration.

### Client-side Tracing

| YAML Key | Environment Variable | Type | Default |
|---|---|---|---|
| `Http.Client.RecordRequestHeader` | `PINPOINT_CPP_HTTP_CLIENT_RECORD_REQUEST_HEADER` | list&lt;string&gt; | `[]` |
| `Http.Client.RecordRequestCookie` | `PINPOINT_CPP_HTTP_CLIENT_RECORD_REQUEST_COOKIE` | list&lt;string&gt; | `[]` |
| `Http.Client.RecordResponseHeader` | `PINPOINT_CPP_HTTP_CLIENT_RECORD_RESPONSE_HEADER` | list&lt;string&gt; | `[]` |
| `Http.Client.RecordUrlQuery` | `PINPOINT_CPP_HTTP_CLIENT_RECORD_URL_QUERY` | bool | `false` |

`RecordUrlQuery`: by default
`helper::TraceHttpClientRequest` records the URL annotation cut at its first
`?`, so `https://h/p?token=x` is stored as `https://h/p`. Set `true` to keep
the query. The endpoint and destination are never affected. Reloadable.

Exclusion patterns, `HEADERS-ALL`, and the wildcard rules for `ExcludeUrl` are documented in [Instrumentation Guide §12](instrument.md#12-http-filtering-and-header-recording).

---

## SQL Configuration

| YAML Key | Environment Variable | Type | Default | Notes |
|---|---|---|---|---|
| `Sql.MaxBindArgsSize` | `PINPOINT_CPP_SQL_MAX_BIND_ARGS_SIZE` | int | `1024` | Max bytes of SQL bind arguments to record. Bind values are recorded only when this is greater than `0`; negative values are clamped to `0`. Values are joined with `", "` and an argument that would exceed a positive limit is omitted, the value ending with `...(<number of bind values>)`. It bounds bind values only. The parameters SQL normalization extracts (the literals of the statement) are never cut, because the server splits them on `,` to restore the statement; a parameter list longer than 64 KiB is dropped as a whole instead, and the statement is shown with its placeholders unfilled while keeping its id, its count toward `Sql.ErrorCount` and its bind values. |
| `Sql.EnableSqlStats` | `PINPOINT_CPP_SQL_ENABLE_SQL_STATS` | bool | `false` | Record SQL metadata keyed by UID (`SQL-UID` annotation) instead of ID (`SQL-ID`), for collectors that aggregate SQL statistics by uid. Applies to sampled spans only. |
| `Sql.EnableRawSqlCache` | `PINPOINT_CPP_SQL_ENABLE_RAW_SQL_CACHE` | bool | `true` | Cache normalized SQL and bind parameters by raw SQL text to avoid repeated normalization. |
| `Sql.CacheSize` | `PINPOINT_CPP_SQL_CACHE_SIZE` | int | `1024` | Entries each of the three SQL caches holds: the `SQL-ID` cache, the `SQL-UID` cache and the raw-SQL normalization cache. Once a cache is full, the least recently used statement is evicted; its next use re-registers it under a fresh id (or re-sends its UID metadata) and re-normalizes the raw text, so an application with more distinct statements than this churns metadata traffic and can leave spans referencing ids the collector never resolved. Raise it for high-cardinality SQL; the worst-case memory is roughly entries x `Sql.CacheLengthLimit` for the `SQL-UID` and raw-SQL caches; the `SQL-ID` cache is keyed by the statement's 16-byte UID, not its text, so it costs roughly entries x 16 bytes of key however long the statements are. Valid range `1`–`65536`; a value outside it logs a warning and the default is used. Startup-only (FIXED): the caches are built when the agent starts, and resizing them mid-run would orphan ids referenced by in-flight spans. Applies to the SQL caches only: the API and error caches keep their fixed default of 1024. |
| `Sql.CacheLengthLimit` | `PINPOINT_CPP_SQL_CACHE_LENGTH_LIMIT` | int | `2048` | Statement length at or above which SQL bypasses the SQL-UID cache and the raw-SQL cache, bounding their memory at entries x this limit instead of at the largest statement ever seen. A bypassed statement is still traced correctly, but its UID metadata is re-sent on every use and its raw text is re-normalized every time. Each of those re-sends carries at most 64 KiB of SQL through the metadata queue, not the whole statement, because the transmitted copy is abbreviated up front. The re-send *frequency* is unchanged, so a hot statement just over the limit still adds steady queue pressure and, on a full queue, costs other metadata its slot (the newest item is dropped). Raise the limit past such a statement if that shows up as dropped-metadata warnings. Compared against the raw text for the raw cache and the normalized text for the UID cache. `-1` caches everything (pre-limit behaviour), `0` caches nothing. Startup-only. The `SQL-ID` cache is deliberately exempt: its ids come from a sequence, so bypassing it would burn a new id and a new metadata record on every use. It needs no such bound either: it is keyed by the statement's 16-byte UID, not its text. |
| `Sql.CacheExpireHours` | `PINPOINT_CPP_SQL_CACHE_EXPIRE_HOURS` | int | `168` | Hours after which a cached SQL UID is re-published to the collector. A cache hit suppresses re-publication, so without expiry the collector's `SqlUidMetaData` row for a statement is written exactly once — and that row has a server-side TTL of its own (180 days by default). A process running longer than that TTL would keep reporting UIDs whose SQL text the collector has already dropped, and the web UI would show an empty statement until the process restarts. Expiring on write re-sends the metadata in time to refresh the row. Only the SQL-UID cache expires; the API, error and SQL-ID caches have no TTL. `0` disables expiry, which is only safe for processes shorter-lived than the collector's TTL. Startup-only. |
| `Sql.TraceBindValue` | `PINPOINT_CPP_SQL_TRACE_BIND_VALUE` | bool | `true` | Record SQL bind values in span-event annotations. |
| `Sql.ErrorCount` | `PINPOINT_CPP_SQL_ERROR_COUNT` | int | `100` | SQL statements one transaction may run before the span is marked failed, which is how an N+1 query pattern surfaces in the UI. `0` = never mark; a negative value is warned about and treated as `0`, so it turns counting off too — it does not fall back to the default. Counted **per transaction**: the budget belongs to the trace root, so a trace's async spans all draw on the same one rather than each getting a fresh count. The failure it raises lands on the trace root too, like every other error. Statements the normalizer rejects are not counted, and a transaction already marked failed stops counting. |
| `Sql.RemoveComments` | `PINPOINT_CPP_SQL_REMOVE_COMMENTS` | bool | `true` | Strip SQL comments (`/* */`, `--`, `//`) before normalization, without inserting anything in their place. On by default. Setting it to `false` keeps comments (e.g. Oracle `/*+ INDEX */` hints) in the normalized text, which changes the SQL id and UID the statement resolves to. Startup-only: changing it mid-run would re-key already cached SQL. |

### SQL Length Handling

Not configurable, but wire-visible:

- A statement is normalized **whole**, and the **complete** normalized SQL is the input to the SQL UID hash (MurmurHash3-128, little-endian), which is also the SQL id cache key. The id and UID a statement resolves to are therefore the same however long it is.
- Only the copy transmitted in `PSqlMetaData.sql` / `PSqlUidMetaData.sql` is abbreviated, at **65536 bytes**: the first 65536 bytes — cut back to a whole UTF-8 character — plus a `...(<original length>)` suffix.
- A hard cap of **1 MiB** on the text the normalizer processes protects against a pathological statement. A statement over it is **dropped whole** — no SQL annotation, and it does not count toward `Sql.ErrorCount` — never cut: a cut landing inside a literal would give the statement an id/UID no other agent computes for it. A warning is logged (throttled).

---

## Advanced Configuration

| YAML Key | Environment Variable | Type | Default | Notes |
|---|---|---|---|---|
| `IsContainer` | `PINPOINT_CPP_IS_CONTAINER` | bool | auto-detected | Checks `/.dockerenv` or `KUBERNETES_SERVICE_HOST`. Set explicitly if auto-detection fails. |
| `EnableCallstackTrace` | `PINPOINT_CPP_ENABLE_CALLSTACK_TRACE` | bool | `false` | Capture stack trace when recording errors. |
| `CallstackTraceNewThroughput` | `PINPOINT_CPP_CALLSTACK_TRACE_NEW_THROUGHPUT` | int | `1000` | New exception chains admitted per second, agent-wide. `0` = unlimited; a negative value falls back to the default. Only the **first** call stack of a chain is charged, and the verdict is latched either way: an admitted chain records its remaining links for free, a refused one stays refused for all of them, so a chain is never charged twice nor recorded from its cause down with its head missing. A refused chain is still reported as a plain error (`exceptionInfo` and the failed-transaction mark), it just carries no call stack. |
| `EnableConfigFileWatcher` | `PINPOINT_CPP_ENABLE_CONFIG_FILE_WATCHER` | bool | `false` | Watch the YAML config file and hot-reload changes at runtime. See [Configuration Hot Reload](#configuration-hot-reload). Non-reloadable: evaluated once at agent start. |

---

## Configuration Hot Reload

With `EnableConfigFileWatcher: true` (or `PINPOINT_CPP_ENABLE_CONFIG_FILE_WATCHER=true`;
default `false`) the agent hot-reloads a subset of options from the YAML config
file **without restarting the application**. A background thread compares the
file's last-write timestamp once per second; on a change the file is re-read,
validated and applied. Environment variables are re-read on every load and
re-applied on top of the file, so they keep outranking it (see
[Precedence](#configuration-methods--precedence)).

Requirements: the watcher toggle must be on (it is evaluated once at agent start
and cannot itself be reloaded), and a config file path must be set — via
`AgentOptions::config_file_path` or `PINPOINT_CPP_CONFIG_FILE` — and exist at
startup. Inline YAML strings are not watched; a host that supplies YAML itself
applies a new one with [`ReloadAgentConfig()`](#reloading-from-yaml-reloadagentconfig).

### Reloadable vs. Non-Reloadable Options

Options that define the agent's identity, whether the agent runs at all, its
collector transport (connection targets plus agent-info and span-batch tuning),
the stat pipeline, URL statistics, the span queue size, or the watcher itself
are **non-reloadable** — changing them requires an application restart.

| Category | Options | Reloadable? |
|---|---|---|
| Agent toggle | `Enable` | No — it is read once, when the agent is constructed, so a reload could neither start nor stop tracing. The running value is retained and the attempt is warned about, like any other non-reloadable field. |
| Agent identity | `ApplicationName`, `AgentName`, `UidVersion`, `ServiceName`, `ApiKey`, `ClusterNamespace` | No |
| Transaction id | `TraceIdVersion` | No |
| Collector / gRPC transport | `Collector.Host`, `Collector.AgentPort`, `Collector.SpanPort`, `Collector.StatPort`, `Collector.Grpc.*`, `Collector.AgentInfo.*`, `Collector.SpanBatch.*` | No |
| Stat pipeline | `Stat.Enable`, `Stat.BatchCount`, `Stat.BatchInterval` | No |
| URL statistics | `Http.CollectUrlStat`, `Http.UrlStat*` | No |
| Span queue | `Span.QueueSize` | No |
| SQL caches | `Sql.RemoveComments`, `Sql.CacheSize`, `Sql.CacheLengthLimit`, `Sql.CacheExpireHours` | No |
| Config-file watcher | `EnableConfigFileWatcher` | No |
| Logging | `Log.Level`, `Log.FilePath`, `Log.MaxFileSize`, `Log.MaxBackups` | **Yes** |
| Sampling | `Sampling.*` (Type, CounterRate, PercentRate, NewThroughput, ContinueThroughput) | **Yes** |
| Per-span limits | `Span.MaxEventDepth`, `Span.MaxEventSequence`, `Span.EventChunkSize` | **Yes** (spans created after the reload) |
| Ignored errors | `Span.IgnoreErrors` | **Yes** (spans created after the reload) |
| Error causes | `Span.ErrorMark`, `Span.ErrorMarkExclude` | **Yes** (spans created after the reload) |
| Callstack capture | `EnableCallstackTrace`, `CallstackTraceNewThroughput` | **Yes** |
| HTTP filters | `Http.Server.ExcludeUrl`, `Http.Server.ExcludeMethod` | **Yes** |
| HTTP status errors | `Http.Server.StatusCodeErrors` | **Yes** |
| HTTP header recording | `Http.Server.RecordRequest/ResponseHeader`, `RecordRequestCookie`, `Http.Client.*` | **Yes** |
| Proxy headers | `Http.Server.ProxyHeaderEnable`, `Http.Server.ProxyUserHeaderNames` | **Yes** (requests traced after the reload) |
| Query recording | `Http.Server.RecordRequestParam`, `Http.Client.RecordUrlQuery` | **Yes** (spans created after the reload) |
| Real-IP headers | `Http.Server.RealIpHeader`, `Http.Server.RealIpEmptyValue` | **Yes** (spans created after the reload) |
| SQL tracing | `Sql.MaxBindArgsSize`, `Sql.EnableSqlStats`, `Sql.EnableRawSqlCache`, `Sql.TraceBindValue`, `Sql.ErrorCount` | **Yes** |
| Active profile | `ActiveProfile` | **Yes** — the profile it names is re-applied on every reload |
| Container flag | `IsContainer` | **Yes** — carried by the next periodic AgentInfo re-registration, which reads the current config rather than the boot snapshot. |

The reload is **always applied**: a change to a non-reloadable field is ignored —
the running value is kept — and logged as a warning, while reloadable changes in
the same file still take effect.  A reloadable option whose value came
from an environment variable is kept too, silently: environment variables outrank
the file at every load, not only the first (see
[Precedence](#configuration-methods--precedence)).

### What Is Rebuilt

Stateless config-derived components are rebuilt on **every** reload, whether or
not their backing configuration changed: the URL filter (`ExcludeUrl`), the
method filter (`ExcludeMethod`), the status error codes (`StatusCodeErrors`),
and the header recorders (any server- or client-side header/cookie list). A
reload only fires on an actual file edit, so the cost is one pattern compile
per edit.

The two components that carry accumulated state are **kept** across a reload
that does not change their configuration:

| Component | Rebuilt when | State it would otherwise lose |
|---|---|---|
| Sampler (base + throughput limiters) | any `Sampling.*` value changes | the sampling counter and the throughput token buckets |
| Exception-chain limiter | `CallstackTraceNewThroughput` changes | the new-chain token bucket |

Without this, saving the config file would restart the sampling counter at 0 —
and the counter is tested before it is incremented, so the very next request
after any unrelated edit would be sampled regardless of `CounterRate` — and
would hand the exception-chain limiter a full second of fresh tokens, lifting
the cap exactly when an error storm makes an operator most likely to be
editing the file. When one of these *does* change, the replacement starts
clean: an empty token bucket that refills to its cap over the second that
follows (see [Instrumentation Guide §11](instrument.md#11-sampling-policy) —
the refill runs from the rebuild, whether or not anything is calling the
limiter).

Rebuilt components are published together in a **single atomic swap**, so
in-flight requests can never observe a half-applied reload. Each span snapshots
the configuration once at creation, so per-span options (e.g. `Span.MaxEventDepth`,
`Span.EventChunkSize`, `Sql.EnableSqlStats`, `Sql.TraceBindValue`) take effect for
spans **created after** the reload; an already-open span keeps its values.

Every reload that runs ends with `agent config reloaded` — including the two
failure cases, which log first and then proceed: a file that cannot be parsed
logs a `yaml parsing exception` **error** and the reload continues with the
running values, and a change to a non-reloadable field logs a warning naming
the retained fields while reloadable changes in the same file still take
effect.

### Reloading from YAML (`ReloadAgentConfig()`)

`StartAgent()` is one-shot per process: calling it again leaves the running
agent and its configuration untouched. A host that owns the configuration — a
control plane, or a proxy such as Envoy that receives it over xDS — applies a
new one with `pinpoint::ReloadAgentConfig(yaml)` (C: `pt_reload_agent_config()`):

```cpp
const auto result = pinpoint::ReloadAgentConfig(yaml);
// result.ok(), result.status, result.message,
// result.restart_required  e.g. {"ApplicationName", "Collector.Host"}
```

The YAML is resolved exactly as `StartAgent()` would resolve it from the
running agent's own `AgentOptions` with only `config_yaml` replaced: defaults,
then the YAML (and the `Profile.<name>` its `ActiveProfile` selects), then the
`<env_prefix>_*` environment variables, which still outrank it. The
[reloadable options](#reloadable-vs-non-reloadable-options) are applied
through the same atomic swap as a file reload ([What Is Rebuilt](#what-is-rebuilt)),
so spans already in flight keep the generation they started with. The
non-reloadable options keep their running values; those the YAML would change
are returned in `restart_required` — by YAML path, in the order of this guide's
tables — and logged as a warning, so the host can report that a restart is
needed. A non-reloadable option pinned by an environment variable is never
listed: a restart would not change it either.

It differs from the config-file watcher in three ways:

| | Config-file watcher | `ReloadAgentConfig()` |
|---|---|---|
| A key the new YAML omits | keeps its running value | takes its default (or environment) value, as at startup |
| YAML that does not parse, or a value of the wrong type | logged; the reload continues with the running values | **refused**, nothing changes |
| A config that `StartAgent()` would refuse (no `ApplicationName` or `Collector.Host`; no `ServiceName` under the default `v4` identity; invalid identity) | n/a (identity is retained) | **refused**, nothing changes |

Out-of-range values and unknown keys are handled as at startup — clamped or
ignored, with a warning. The result's `status`:

| Status | Meaning |
|---|---|
| `kApplied` | Reloadable options applied; `restart_required` lists what was not. |
| `kNoAgent` | No running agent in this process: `StartAgent()` was never called or failed, the agent was shut down, its initialization failed, or it was inherited across `fork()`. |
| `kConfigFileActive` | The agent reads a config file (`AgentOptions::config_file_path` or `PINPOINT_CPP_CONFIG_FILE`), which replaces YAML wholesale; edit the file instead. |
| `kInvalidYaml` | A YAML syntax error, or a document that is not a mapping. |
| `kInvalidConfig` | A value of the wrong type, or a config `StartAgent()` would refuse. |
| `kError` | Unexpected internal failure, or a call from the log sink while a reload runs on the same thread. |

Every status but `kApplied` leaves the agent exactly as it was — settings,
logger and config revision — and `message` says why. The call is thread-safe:
it may run while request threads create spans, and it is serialized with
`StartAgent()`, `Shutdown()` and the config-file watcher. It parses YAML and
may reopen the log file, so make it from a control thread, not per request.
An applied reload logs `agent config reloaded (revision N)`.

---

## Configuration Examples

### Development

Full sampling, debug logging, local collector.

```yaml
ApplicationName: "MyApp-Dev"

Log:
  Level: "debug"
  FilePath: ""  # stdout

Collector:
  Host: "localhost"

Sampling:
  Type: "PERCENT"
  PercentRate: 100  # sample all

Http:
  CollectUrlStat: true
  Server:
    RecordRequestHeader: ["HEADERS-ALL"]
    RecordResponseHeader: ["HEADERS-ALL"]

Sql:
  EnableSqlStats: true
  TraceBindValue: true

EnableCallstackTrace: true
```

### Production

Throughput-capped percentage sampling, reduced logging, selective header recording.

```yaml
ApplicationName: "MyApp-Prod"
AgentName: "prod-server-01"

Log:
  Level: "warning"
  FilePath: "/var/log/pinpoint/agent.log"
  MaxFileSize: 50

Collector:
  Host: "pinpoint-collector.prod.example.com"

Sampling:
  Type: "PERCENT"
  PercentRate: 1.0
  NewThroughput: 500        # omit both for unlimited
  ContinueThroughput: 1000

Span:
  QueueSize: 2048
  MaxEventDepth: 32
  MaxEventSequence: 1000

Http:
  CollectUrlStat: true
  UrlStatLimit: 5000
  Server:
    StatusCodeErrors: ["5xx"]
    ExcludeUrl: ["/health", "/metrics"]
    ExcludeMethod: ["OPTIONS", "HEAD"]
    RecordRequestHeader: ["Content-Type", "User-Agent"]
    RecordResponseHeader: ["Content-Type"]

Sql:
  MaxBindArgsSize: 512
  TraceBindValue: false

EnableCallstackTrace: false
```

---

## Best Practices

The two examples above are the starting points for development and production.
Beyond them:

### High-Traffic
- Prefer explicit `NewThroughput` / `ContinueThroughput` TPS caps.
- Increase `Span.QueueSize`; decrease `MaxEventDepth` and `MaxEventSequence`.
- Disable `CollectUrlStat` and `EnableSqlStats` if not needed.

### Container Deployments
- Set `IsContainer: true` explicitly if auto-detection fails.
- Use environment variables for configuration.
- The agent id is auto-generated per process, so containers never collide; set a distinct `AgentName` (e.g., hostname or pod name) for a recognizable label.

### Security
- Never record sensitive headers unless absolutely necessary.
- Disable `Sql.TraceBindValue` when bind values are not required for diagnostics.
- Limit `Sql.MaxBindArgsSize` to avoid capturing large payloads.
- Audit recorded headers and cookies regularly.

---

## Symptom → Key Index

Diagnosis lives in the [Troubleshooting Guide](troubleshooting.md). What
belongs here is the reverse index — which key to reach for once you know the
symptom:

| Symptom | Keys to change |
|---|---|
| Agent never connects | `Collector.Host`, `Collector.*Port` ([Collector](#collector-configuration)) |
| Nothing is traced at all | `Enable` — `false` disables the agent and makes `StartAgent()` return `false` ([Agent](#agent-configuration)) |
| Transactions missing | `Sampling.Type: PERCENT` with `Sampling.PercentRate: 100` to sample all; clear `Http.Server.ExcludeUrl` / `ExcludeMethod` ([Sampling](#sampling-configuration), [HTTP](#http-configuration)) |
| Memory too high | Lower `Span.QueueSize`, `Span.MaxEventSequence`, `Http.UrlStatLimit`, `Sql.CacheSize` ([Span](#span-configuration), [HTTP](#http-configuration), [SQL](#sql-configuration)) |
| SQL metadata re-sent constantly / spans show unresolved SQL ids | Raise `Sql.CacheSize` above the number of distinct statements the application runs ([SQL](#sql-configuration)) |
| CPU / latency overhead | Lower `Sampling.PercentRate` or set `NewThroughput` / `ContinueThroughput`; turn off `Http.CollectUrlStat`, `Sql.EnableSqlStats`, `Stat.Enable` |
| Traces truncated | Raise `Span.MaxEventDepth` / `MaxEventSequence` (`-1` = unlimited) ([Span](#span-configuration)) |
| A setting seems ignored | Set `Log.Level: "debug"` — the agent logs the configuration it **resolved**, after file, env vars and clamping. An env var set only in the environment silently wins over the file ([Precedence](#configuration-methods--precedence)) |

Sizing guidance for each of these is in [Best Practices](#best-practices) above.
